#pragma once
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/stream_buffer.h"

enum { FRAME_MS = 20, PCM_SAMPLES = 480, MAX_FRAMES = 12000 / FRAME_MS };
typedef int16_t pcm_frame_t[PCM_SAMPLES];

// Microphone publishes immutable frames until the relay returns ownership.
typedef struct {
    pcm_frame_t *frames;
    atomic_bool active, finished, interrupt, answering, speaking, paired;
    atomic_int count;
    StreamBufferHandle_t playback;
} voice_io_t;

extern voice_io_t voice_io;
void voice_link_status(const char *text);
void voice_signin_code(const char *code, int64_t expires);
void voice_relay(void *unused);
