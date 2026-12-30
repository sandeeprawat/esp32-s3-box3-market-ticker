#include <math.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_wn_iface.h"
#include "esp_wn_models.h"
#include "freertos/idf_additions.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "model_path.h"
#include "voice.h"

static const char *TAG = "wake";

#define WAKE_RATE 16000
#define TAPS 48               /* Low-pass FIR at the 48 kHz intermediate rate. */
#define HISTORY (TAPS / 2 + 1)
#define STREAM_BYTES (WAKE_RATE * 2) /* 1 s of 16 kHz audio. */

static const esp_wn_iface_t *wakenet;
static model_iface_data_t *model;
static int chunk_samples;
static char phrase[32] = "the wake word";
static StreamBufferHandle_t stream;
static volatile bool reset_requested;

/* 24 kHz -> 16 kHz is upsample by 2, low-pass, downsample by 3. The filter runs as a polyphase sum
 * over the 24 kHz history, so only every third 48 kHz output is computed. */
static float taps[TAPS];
static int16_t history[HISTORY];
static unsigned phase; /* Position of the next 48 kHz output, 0..5, relative to the newest input pair. */

static void design_filter(void)
{
    const float cutoff = 7000.0f / 48000.0f; /* Keep speech, remove what would alias above 8 kHz. */
    float sum = 0;
    for (int i = 0; i < TAPS; ++i) {
        float n = i - (TAPS - 1) / 2.0f;
        float sinc = n == 0 ? 2 * cutoff : sinf(2 * (float)M_PI * cutoff * n) / ((float)M_PI * n);
        float window = 0.54f - 0.46f * cosf(2 * (float)M_PI * i / (TAPS - 1));
        taps[i] = sinc * window;
        sum += taps[i];
    }
    for (int i = 0; i < TAPS; ++i) taps[i] *= 2.0f / sum; /* x2 restores the energy lost to zero stuffing. */
}

void wake_feed(const int16_t *pcm, size_t samples)
{
    if (!model) return;
    int16_t out[samples * 2 / 3 + 2];
    size_t produced = 0;
    for (size_t i = 0; i < samples; ++i) {
        memmove(history + 1, history, (HISTORY - 1) * sizeof(int16_t));
        history[0] = pcm[i];
        /* Each input adds two 48 kHz samples; emit one output for every three of them. */
        for (int step = 0; step < 2; ++step) {
            if (phase++ % 3) continue;
            int offset = step; /* At step 1 the newest 48 kHz sample is a stuffed zero, so odd taps line up. */
            float acc = 0;
            for (int k = offset; k < TAPS; k += 2) acc += taps[k] * history[(k - offset) / 2];
            acc = acc > 32767 ? 32767 : acc < -32768 ? -32768 : acc;
            out[produced++] = (int16_t)acc;
        }
        phase %= 6;
    }
    xStreamBufferSend(stream, out, produced * sizeof(int16_t), 0);
}

void wake_reset(void) { reset_requested = true; }

const char *wake_phrase(void) { return phrase; }

static void wake_task(void *arg)
{
    int16_t *buffer = heap_caps_malloc(chunk_samples * sizeof(int16_t), MALLOC_CAP_INTERNAL);
    size_t need = chunk_samples * sizeof(int16_t);
    for (;;) {
        size_t have = 0;
        while (have < need) {
            have += xStreamBufferReceive(stream, (uint8_t *)buffer + have, need - have, portMAX_DELAY);
        }
        if (reset_requested) {
            reset_requested = false;
            wakenet->clean(model);
            uint8_t scratch[256];
            while (xStreamBufferReceive(stream, scratch, sizeof(scratch), 0) > 0) {
            }
            continue;
        }
        if (wakenet->detect(model, buffer) == WAKENET_DETECTED) {
            ESP_LOGI(TAG, "Heard \"%s\"", phrase);
            voice_wake();
        }
    }
}

bool wake_start(void)
{
    srmodel_list_t *models = esp_srmodel_init("model");
    char *name = models ? esp_srmodel_filter(models, ESP_WN_PREFIX, NULL) : NULL;
    if (!name) {
        ESP_LOGE(TAG, "No wake word model found in the \"model\" partition");
        return false;
    }
    wakenet = esp_wn_handle_from_name(name);
    model = wakenet ? wakenet->create(name, DET_MODE_95) : NULL;
    if (!model) {
        ESP_LOGE(TAG, "Could not load wake word model %s", name);
        return false;
    }
    if (wakenet->get_samp_rate(model) != WAKE_RATE) {
        ESP_LOGE(TAG, "Wake word model expects %d Hz", wakenet->get_samp_rate(model));
        wakenet->destroy(model);
        model = NULL;
        return false;
    }
    char *word = esp_wn_wakeword_from_name(name);
    if (word) {
        strlcpy(phrase, word, sizeof(phrase));
        for (char *c = phrase; *c; ++c) if (*c == ',') *c = ' ';
    }
    chunk_samples = wakenet->get_samp_chunksize(model);
    design_filter();
    stream = xStreamBufferCreateWithCaps(STREAM_BYTES, chunk_samples * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    xTaskCreatePinnedToCore(wake_task, "wake", 8192, NULL, 5, NULL, 1);
    ESP_LOGI(TAG, "Listening for \"%s\" (%s, %d-sample chunks)", phrase, name, chunk_samples);
    return true;
}
