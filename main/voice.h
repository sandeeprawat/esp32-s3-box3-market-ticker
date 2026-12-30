#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"

/* Public API, used by main.c */
void voice_start(void); /* Call once Wi-Fi is connected and the screen is up. */
void voice_tap(void);   /* Starts or ends a conversation, or interrupts a reply. Never blocks. */

/* Internal to the voice module */

#define SAMPLE_RATE 24000
#define BYTES_PER_MS (SAMPLE_RATE * 2 / 1000) /* 16-bit mono PCM, the Realtime API's audio/pcm format */

/* audio.c: always-on microphone, routed to the wake word detector or the uplink; reply playback */
typedef enum { MIC_OFF, MIC_WAKE, MIC_UPLINK } mic_route_t;
void audio_start(void);
void audio_route(mic_route_t route);
size_t audio_captured_ms(void);                                       /* Since the uplink was last drained. */
size_t audio_uplink_read(uint8_t *dst, size_t max, TickType_t wait);
void audio_uplink_drain(void);
void audio_play(const uint8_t *pcm, size_t len);                      /* Queues reply audio; blocks when full. */
void audio_flush(void);                                               /* Drops queued reply audio. */
bool audio_busy(void);                                                /* Reply audio is queued or playing. */
uint32_t audio_played_ms(void);                                       /* Of the current reply. */
void audio_new_reply(void);
void audio_tone(int hz, int ms);

/* wake.c: ESP-SR WakeNet on 16 kHz audio resampled from the 24 kHz microphone */
bool wake_start(void);                                  /* False if no wake word model is available. */
void wake_feed(const int16_t *pcm, size_t samples);     /* 24 kHz samples from the microphone task. */
void wake_reset(void);
const char *wake_phrase(void);
void voice_wake(void);                                  /* Called by wake.c when the wake word is heard. */

/* auth.c: Google sign-in through the relay (code flow for devices without a browser) */
void auth_init(void);
bool auth_token(char *out, size_t size); /* Signs in if needed; false if no token could be obtained. */
void auth_invalidate(void);
void auth_forget(void);
const char *relay_base(void);
