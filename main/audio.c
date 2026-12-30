#include <math.h>
#include <string.h>

#include "bsp/esp-box-3.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "voice.h"

static const char *TAG = "audio";

#define MIC_CHUNK (10 * BYTES_PER_MS)       /* Read the microphone in 10 ms steps. */
#define PLAY_CHUNK (20 * BYTES_PER_MS)      /* Write the speaker in 20 ms steps. */
#define UPLINK_BYTES (15000 * BYTES_PER_MS) /* 15 s: holds speech while (re)connecting. */
#define PLAY_BYTES (60000 * BYTES_PER_MS)   /* 60 s: replies arrive faster than real time. */
#define PREBUFFER (60 * BYTES_PER_MS)       /* Start playing once 60 ms is queued... */
#define PREBUFFER_WAIT_US 120000            /* ...or 120 ms after the first audio, whichever is first. */

static esp_codec_dev_handle_t speaker, mic;
static StreamBufferHandle_t uplink, downlink;
static volatile mic_route_t route = MIC_OFF;
static volatile bool flush_requested, playing;
static volatile size_t captured_bytes;
static volatile uint32_t played_bytes;

static StreamBufferHandle_t psram_stream(size_t size, size_t trigger)
{
    uint8_t *storage = heap_caps_malloc(size + 1, MALLOC_CAP_SPIRAM);
    StaticStreamBuffer_t *state = heap_caps_malloc(sizeof(*state), MALLOC_CAP_INTERNAL);
    assert(storage && state);
    return xStreamBufferCreateStatic(size, trigger, storage, state);
}

static void mic_task(void *arg)
{
    uint8_t *chunk = heap_caps_malloc(MIC_CHUNK, MALLOC_CAP_INTERNAL);
    for (;;) {
        if (esp_codec_dev_read(mic, chunk, MIC_CHUNK) != ESP_CODEC_DEV_OK) continue;
        mic_route_t now = route;
        if (now == MIC_WAKE) {
            wake_feed((const int16_t *)chunk, MIC_CHUNK / 2);
        } else if (now == MIC_UPLINK && xStreamBufferSend(uplink, chunk, MIC_CHUNK, 0) == MIC_CHUNK) {
            captured_bytes += MIC_CHUNK;
        }
    }
}

static void drain(StreamBufferHandle_t buffer, uint8_t *scratch, size_t size)
{
    while (xStreamBufferReceive(buffer, scratch, size, 0) > 0) {
    }
}

static void play_task(void *arg)
{
    uint8_t *chunk = heap_caps_malloc(PLAY_CHUNK, MALLOC_CAP_INTERNAL);
    int64_t first_seen = 0;
    for (;;) {
        if (flush_requested) {
            drain(downlink, chunk, PLAY_CHUNK);
            flush_requested = false;
            playing = false;
            first_seen = 0;
        }
        if (!playing) {
            size_t queued = xStreamBufferBytesAvailable(downlink);
            if (queued == 0) {
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));
                continue;
            }
            int64_t now = esp_timer_get_time();
            if (!first_seen) first_seen = now;
            if (queued < PREBUFFER && now - first_seen < PREBUFFER_WAIT_US) {
                vTaskDelay(pdMS_TO_TICKS(5));
                continue;
            }
            playing = true;
        }
        size_t n = xStreamBufferReceive(downlink, chunk, PLAY_CHUNK, pdMS_TO_TICKS(40));
        if (n == 0) { /* Caught up with the network or the reply ended. */
            playing = false;
            first_seen = 0;
            continue;
        }
        n &= ~(size_t)1;
        if (flush_requested) continue;
        esp_codec_dev_write(speaker, chunk, n);
        played_bytes += n;
    }
}

void audio_start(void)
{
    /* Both codecs share one I2S bus. 24 kHz with MCLK = 512 x fs suits the ES7210 microphone ADC and
     * the ES8311 speaker codec, and matches the Realtime API, so the conversation needs no resampling. */
    i2s_std_config_t i2s = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIP_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = BSP_I2S_MCLK, .bclk = BSP_I2S_SCLK, .ws = BSP_I2S_LCLK,
            .dout = BSP_I2S_DOUT, .din = BSP_I2S_DSIN,
        },
    };
    i2s.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_512;
    ESP_ERROR_CHECK(bsp_i2c_init());
    ESP_ERROR_CHECK(bsp_audio_init(&i2s));
    speaker = bsp_audio_codec_speaker_init();
    mic = bsp_audio_codec_microphone_init();
    assert(speaker && mic);
    esp_codec_dev_sample_info_t format = {
        .bits_per_sample = 16, .channel = 1, .sample_rate = SAMPLE_RATE, .mclk_multiple = 512,
    };
    ESP_ERROR_CHECK(esp_codec_dev_open(speaker, &format));
    ESP_ERROR_CHECK(esp_codec_dev_open(mic, &format));
    esp_codec_dev_set_out_vol(speaker, CONFIG_VOICE_VOLUME);
    esp_codec_dev_set_in_gain(mic, CONFIG_VOICE_MIC_GAIN);

    uplink = psram_stream(UPLINK_BYTES, 40 * BYTES_PER_MS); /* Send in >= 40 ms frames. */
    downlink = psram_stream(PLAY_BYTES, 1);
    /* Audio runs on core 1, networking on core 0. */
    xTaskCreatePinnedToCore(mic_task, "mic", 4096, NULL, 20, NULL, 1);
    xTaskCreatePinnedToCore(play_task, "play", 4096, NULL, 19, NULL, 1);
    ESP_LOGI(TAG, "Audio ready at %d Hz", SAMPLE_RATE);
}

void audio_route(mic_route_t to)
{
    if (to == MIC_WAKE && route != MIC_WAKE) wake_reset();
    route = to;
}

void audio_uplink_drain(void)
{
    uint8_t scratch[256];
    drain(uplink, scratch, sizeof(scratch));
    captured_bytes = 0;
}

size_t audio_captured_ms(void) { return captured_bytes / BYTES_PER_MS; }

size_t audio_uplink_read(uint8_t *dst, size_t max, TickType_t wait)
{
    return xStreamBufferReceive(uplink, dst, max, wait);
}

void audio_play(const uint8_t *pcm, size_t len)
{
    while (len > 0 && !flush_requested) {
        size_t sent = xStreamBufferSend(downlink, pcm, len, pdMS_TO_TICKS(100));
        pcm += sent;
        len -= sent;
    }
}

void audio_flush(void)
{
    flush_requested = true;
    while (flush_requested) vTaskDelay(pdMS_TO_TICKS(2));
}

bool audio_busy(void) { return playing || xStreamBufferBytesAvailable(downlink) > 0; }

uint32_t audio_played_ms(void) { return played_bytes / BYTES_PER_MS; }

void audio_new_reply(void) { played_bytes = 0; }

void audio_tone(int hz, int ms)
{
    static int16_t samples[SAMPLE_RATE / 100]; /* 10 ms */
    const int count = SAMPLE_RATE / 100;
    for (int done = 0; done < ms; done += 10) {
        for (int i = 0; i < count; i++) {
            int n = done * SAMPLE_RATE / 1000 + i;
            float fade = fminf(1.0f, fminf(n, ms * SAMPLE_RATE / 1000 - n) / 240.0f); /* 10 ms ramps */
            samples[i] = (int16_t)(6000.0f * fmaxf(fade, 0.0f) * sinf(2.0f * (float)M_PI * hz * n / SAMPLE_RATE));
        }
        audio_play((const uint8_t *)samples, sizeof(samples));
    }
}
