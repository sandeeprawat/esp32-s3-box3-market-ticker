#include "voice.h"
#ifdef CONFIG_VOICE_ENABLED
#include <stdlib.h>
#include <string.h>
#include "internal.h"
#include "bsp/esp-box-3.h"
#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_vad.h"
#include "esp_wn_models.h"
#include "model_path.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"

voice_io_t voice_io;
static portMUX_TYPE status_lock = portMUX_INITIALIZER_UNLOCKED;
static voice_status_t link_status;
static int64_t code_expires;
static esp_codec_dev_handle_t input, output;
static const esp_wn_iface_t *wake;
static model_iface_data_t *detector;
static int16_t *window;
static int window_size, used;
static vad_handle_t vad;

void voice_link_status(const char *text)
{
    portENTER_CRITICAL(&status_lock);
    strlcpy(link_status.text, text, sizeof(link_status.text));
    link_status.user_code[0] = 0;
    portEXIT_CRITICAL(&status_lock);
}

void voice_signin_code(const char *code, int64_t expires)
{
    portENTER_CRITICAL(&status_lock);
    strlcpy(link_status.text, "Tap for Google sign-in", sizeof(link_status.text));
    strlcpy(link_status.user_code, code, sizeof(link_status.user_code));
    code_expires = expires;
    portEXIT_CRITICAL(&status_lock);
}

void voice_status(voice_status_t *out)
{
    portENTER_CRITICAL(&status_lock);
    *out = link_status;
    int64_t expires = code_expires;
    portEXIT_CRITICAL(&status_lock);
    if (out->user_code[0] && esp_timer_get_time() >= expires) {
        out->user_code[0] = 0;
        strlcpy(out->text, "Sign-in code expired", sizeof(out->text));
    }
    if (!voice_io.paired) return;
    if (voice_io.active) strlcpy(out->text, voice_io.finished ? "Sending..." : "Listening...", sizeof(out->text));
    else if (voice_io.speaking) strlcpy(out->text, "Speaking", sizeof(out->text));
    else if (voice_io.answering) strlcpy(out->text, "Thinking...", sizeof(out->text));
}

static bool open_audio(void)
{
    // Reuse the display's BSP I2C bus. Never retune the duplex clock for WakeNet.
    i2s_std_config_t bus = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(24000),
        .slot_cfg = I2S_STD_PHILIP_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {.din = BSP_I2S_DSIN, .dout = BSP_I2S_DOUT, .ws = BSP_I2S_LCLK,
                     .bclk = BSP_I2S_SCLK, .mclk = BSP_I2S_MCLK},
    };
    bus.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_512;
    if (bsp_audio_init(&bus) != ESP_OK) return false;
    output = bsp_audio_codec_speaker_init();
    input = bsp_audio_codec_microphone_init();
    esp_codec_dev_sample_info_t spec = {
        .sample_rate = 24000, .channel = 1, .bits_per_sample = 16, .mclk_multiple = 512,
    };
    return output && input && esp_codec_dev_open(output, &spec) == ESP_OK &&
           esp_codec_dev_open(input, &spec) == ESP_OK &&
           esp_codec_dev_set_in_gain(input, 27) == ESP_OK &&
           esp_codec_dev_set_out_vol(output, CONFIG_VOICE_VOLUME) == ESP_OK;
}

static bool open_recognition(void)
{
    srmodel_list_t *models = esp_srmodel_init("model");
    char *name = models ? esp_srmodel_filter(models, ESP_WN_PREFIX, "hiesp") : NULL;
    wake = name ? esp_wn_handle_from_name(name) : NULL;
    detector = wake ? wake->create(name, DET_MODE_95) : NULL;
    if (!detector || wake->get_samp_rate(detector) != 16000 ||
        wake->get_channel_num(detector) != 1) return false;
    window_size = wake->get_samp_chunksize(detector);
    if (window_size <= 0) return false;
    window = heap_caps_aligned_alloc(16, window_size * sizeof(*window), MALLOC_CAP_8BIT);
    // VAD smooths short gaps; the capture loop adds the remaining endpoint delay.
    vad = vad_create_with_param(VAD_MODE_2, 16000, FRAME_MS, 100, 100);
    return window && vad;
}

static bool detect_word(const int16_t *samples)
{
    for (int i = 0; i < 320; ++i) {
        window[used++] = samples[i];
        if (used != window_size) continue;
        used = 0;
        if (wake->detect(detector, window) > 0) return true;
    }
    return false;
}

static void speaker(void *unused)
{
    pcm_frame_t block;
    while (true) {
        size_t bytes = xStreamBufferReceive(voice_io.playback, block, sizeof(block), pdMS_TO_TICKS(60));
        if (!bytes) {
            voice_io.speaking = false;
        } else if (!voice_io.active && !voice_io.interrupt) {
            voice_io.speaking = true;
            esp_codec_dev_write(output, block, bytes);
        }
    }
}

static void microphone(void *unused)
{
    pcm_frame_t raw;
    int16_t local[320];
    bool held = false, manual = false, recording = false;
    int frames = 0, quiet = 0, voiced = 0, cooldown = 0;
    int64_t stop_at = 0;
    while (true) {
        if (esp_codec_dev_read(input, raw, sizeof(raw)) != ESP_OK) {
            if (recording) voice_io.finished = true;
            recording = false;
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        bool down = !gpio_get_level(GPIO_NUM_0);
        bool pressed = down && !held;
        held = down;
        if (!recording && (voice_io.active || !voice_io.paired)) continue;

        // 3:2 area resampling for the local detector only. Network PCM stays at 24 kHz.
        for (int i = 0, j = 0; i < PCM_SAMPLES; i += 3) {
            local[j++] = (2 * raw[i] + raw[i + 1]) / 3;
            local[j++] = (raw[i + 1] + 2 * raw[i + 2]) / 3;
        }
        if (!recording) {
            if (voice_io.speaking || voice_io.answering ||
                xStreamBufferBytesAvailable(voice_io.playback)) cooldown = 14;
            if (!pressed && cooldown) {
                --cooldown;
                continue;
            }
            if (!pressed && !detect_word(local)) continue;
            used = 0;
            if (wake->clean) wake->clean(detector);
            vad_reset_trigger(vad);
            manual = pressed;
            recording = true;
            frames = quiet = voiced = 0;
            stop_at = esp_timer_get_time() + 12000000;
            voice_io.count = 0;
            voice_io.finished = false;
            voice_io.interrupt = pressed;
            voice_io.active = true;
            continue; // Never publish the trigger or any earlier microphone samples.
        }

        if (pressed) manual = true;
        if (!manual) {
            if (vad_process(vad, local, 16000, FRAME_MS) == VAD_SPEECH) {
                ++voiced;
                quiet = 0;
            } else {
                ++quiet;
            }
        }
        if (!manual || down) {
            memcpy(voice_io.frames[frames++], raw, sizeof(raw));
            if ((manual && frames >= 7) || voiced >= 5) voice_io.count = frames;
        }
        bool end = manual ? !down : (voiced >= 5 ? quiet >= 25 : frames >= 175);
        if (end || frames >= MAX_FRAMES || esp_timer_get_time() >= stop_at) {
            recording = false;
            cooldown = 10;
            voice_io.finished = true;
        }
    }
}

void voice_start(void)
{
    const char *base = CONFIG_VOICE_RELAY_URL;
    if (strncmp(base, "https://", 8) || !base[8] || strlen(base) > 180 ||
        base[strlen(base) - 1] == '/') {
        voice_link_status("Set HTTPS voice relay");
        return;
    }
    voice_link_status("Starting voice...");
    if (!open_recognition()) {
        voice_link_status("Check Hi ESP model");
        return;
    }
    gpio_config_t key = {.mode = GPIO_MODE_INPUT, .pin_bit_mask = 1ULL << GPIO_NUM_0,
                         .pull_up_en = GPIO_PULLUP_ENABLE};
    if (gpio_config(&key) != ESP_OK || !open_audio()) {
        voice_link_status("Voice hardware error");
        return;
    }
    static StaticStreamBuffer_t control;
    voice_io.frames = heap_caps_malloc(MAX_FRAMES * sizeof(pcm_frame_t), MALLOC_CAP_SPIRAM);
    size_t capacity = 2 * 1024 * 1024;
    uint8_t *storage = NULL;
    while (voice_io.frames && capacity >= 256 * 1024) {
        storage = heap_caps_malloc(capacity + 1, MALLOC_CAP_SPIRAM);
        if (storage) break;
        capacity /= 2;
    }
    if (!storage) {
        free(voice_io.frames);
        voice_io.frames = NULL;
        voice_link_status("Voice: audio buffer unavailable");
        ESP_LOGE("voice", "Largest PSRAM block: %u", (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
        return;
    }
    voice_io.playback = xStreamBufferCreateStatic(capacity + 1, 1, storage, &control);
    // Audio workers never write flash. Keep the relay stack internal for NVS commits.
    TaskHandle_t out_task = NULL, in_task = NULL;
    const uint32_t caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    if (xTaskCreatePinnedToCoreWithCaps(speaker, "voice_out", 4608, NULL, 11, &out_task, 1, caps) != pdPASS ||
        xTaskCreatePinnedToCoreWithCaps(microphone, "voice_in", 10240, NULL, 12, &in_task, 1, caps) != pdPASS ||
        xTaskCreatePinnedToCore(voice_relay, "voice_link", 12288, NULL, 6, NULL, 0) != pdPASS) {
        const char *error = !out_task ? "Speaker task failed" : !in_task ? "Mic task failed" : "Relay task failed";
        voice_link_status(error);
        ESP_LOGE("voice", "%s, largest internal block: %u", error,
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        return;
    }
    ESP_LOGI("voice", "Audio tasks started, playback=%u, internal free=%u", (unsigned)capacity,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
}
#endif
