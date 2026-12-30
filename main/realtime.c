#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"
#include "ui.h"
#include "voice.h"

static const char *TAG = "live";

#define RX_BYTES (512 * 1024)          /* Largest message from the relay we will read. */
#define SEND_MAX (200 * BYTES_PER_MS)  /* Up to 200 ms of audio per append when catching up. */
#define FIRST_LISTEN_S 8               /* After the wake word, wait this long for a question. */
#define FOLLOW_UP_S 6                  /* After a reply, wait this long for a follow-up. */
#define CONNECT_GIVE_UP_US (15 * 1000000LL)
#define NO_REPLY_US (20 * 1000000LL)
#define ECHO_TAIL_US 300000            /* Let the speaker go quiet before listening again. */

static const char *INSTRUCTIONS =
    "You are a helpful voice assistant on a small desk display that also shows market tickers. Reply in the "
    "user's language with short, natural, speakable answers and no markdown.";

typedef enum { IDLE, LISTENING, THINKING, SPEAKING } state_t;

static esp_websocket_client_handle_t ws;
static TaskHandle_t voice_task_handle, uplink_task_handle;
static volatile state_t state = IDLE;
static volatile bool connected, ready, responding, discarding, dropped, speech_active, reply_done, announced;
static volatile bool wake_requested, tap_requested;
static volatile int64_t last_use_us, state_since_us, quiet_since_us, listen_deadline_us;
static int64_t connect_started_us, retry_at_us;
static int backoff_s = 1;
static bool wake_available;
static char idle_text[64];
static char *rx;
static uint8_t *pcm;
static char item_id[64];
static volatile uint32_t item_ms; /* Reply audio received for item_id. */

static void set_state(state_t next, const char *status)
{
    state = next;
    state_since_us = esp_timer_get_time();
    if (status) ui_set_status(status);
}

static void send_text(const char *text)
{
    if (ws && connected) esp_websocket_client_send_text(ws, text, strlen(text), pdMS_TO_TICKS(2000));
}

static void send_session(void)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "session.update");
    cJSON *session = cJSON_AddObjectToObject(root, "session");
    cJSON_AddStringToObject(session, "type", "realtime");
    cJSON_AddStringToObject(session, "instructions", INSTRUCTIONS);
    cJSON *modalities = cJSON_AddArrayToObject(session, "output_modalities");
    cJSON_AddItemToArray(modalities, cJSON_CreateString("audio"));
    cJSON *audio = cJSON_AddObjectToObject(session, "audio");
    cJSON *input = cJSON_AddObjectToObject(audio, "input");
    cJSON *in_format = cJSON_AddObjectToObject(input, "format");
    cJSON_AddStringToObject(in_format, "type", "audio/pcm");
    cJSON_AddNumberToObject(in_format, "rate", SAMPLE_RATE);
    /* Hands-free: Azure detects the end of each question. The microphone is muted while the reply plays,
     * so the assistant never hears itself; tap the status bar to interrupt instead. */
    cJSON *vad = cJSON_AddObjectToObject(input, "turn_detection");
    cJSON_AddStringToObject(vad, "type", "server_vad");
    cJSON_AddNumberToObject(vad, "threshold", 0.5);
    cJSON_AddNumberToObject(vad, "prefix_padding_ms", 300);
    cJSON_AddNumberToObject(vad, "silence_duration_ms", 600);
    cJSON_AddBoolToObject(vad, "create_response", true);
    cJSON_AddBoolToObject(vad, "interrupt_response", false);
    cJSON *output = cJSON_AddObjectToObject(audio, "output");
    cJSON *out_format = cJSON_AddObjectToObject(output, "format");
    cJSON_AddStringToObject(out_format, "type", "audio/pcm");
    cJSON_AddNumberToObject(out_format, "rate", SAMPLE_RATE);
    cJSON_AddStringToObject(output, "voice", CONFIG_VOICE_VOICE);
    char *text = cJSON_PrintUnformatted(root);
    send_text(text);
    cJSON_free(text);
    cJSON_Delete(root);
}

static void play_reply_audio(const uint8_t *data, size_t len)
{
    if (state == THINKING) set_state(SPEAKING, "Speaking - tap to stop");
    item_ms += len / BYTES_PER_MS;
    audio_play(data, len);
}

/* Reply audio is most of the traffic, so decode it straight from the message without a JSON parser. */
static bool fast_audio(const char *msg, size_t len)
{
    size_t head = len < 200 ? len : 200;
    if (!memmem(msg, head, "\"response.output_audio.delta\"", 29) && !memmem(msg, head, "\"response.audio.delta\"", 22)) {
        return false;
    }
    if (discarding) return true;
    const char *delta = strstr(msg, "\"delta\":\"");
    if (!delta) return true;
    delta += 9;
    const char *end = memchr(delta, '"', len - (delta - msg));
    size_t out = 0;
    if (!end || mbedtls_base64_decode(pcm, RX_BYTES, &out, (const unsigned char *)delta, end - delta) != 0) {
        return false; /* Unusual encoding: fall back to the JSON parser. */
    }
    const char *item = strstr(msg, "\"item_id\":\"");
    if (item) {
        item += 11;
        const char *stop = strchr(item, '"');
        size_t n = stop ? (size_t)(stop - item) : 0;
        if (n > 0 && n < sizeof(item_id) && strncmp(item_id, item, n) != 0) {
            memcpy(item_id, item, n);
            item_id[n] = '\0';
            item_ms = 0;
        }
    }
    play_reply_audio(pcm, out);
    return true;
}

static void handle_message(const char *msg, size_t len)
{
    if (fast_audio(msg, len)) return;
    cJSON *event = cJSON_ParseWithLength(msg, len);
    const cJSON *type_item = cJSON_GetObjectItem(event, "type");
    const char *type = cJSON_IsString(type_item) ? type_item->valuestring : "";
    if (!strcmp(type, "session.updated")) {
        ready = true;
        backoff_s = 1;
        ESP_LOGI(TAG, "Session ready");
        if (state == IDLE) ui_set_status(idle_text);
        if (!announced) {
            announced = true;
            audio_tone(880, 70);
            audio_tone(1320, 90);
        }
    } else if (!strcmp(type, "input_audio_buffer.speech_started")) {
        speech_active = true;
    } else if (!strcmp(type, "input_audio_buffer.speech_stopped")) {
        speech_active = false;
        if (state == LISTENING) {
            audio_route(MIC_OFF);
            reply_done = false;
            set_state(THINKING, "Thinking...");
        }
    } else if (!strcmp(type, "response.created")) {
        responding = true;
        discarding = false;
        reply_done = false;
        item_id[0] = '\0';
        item_ms = 0;
        audio_new_reply();
        if (state == LISTENING) {
            audio_route(MIC_OFF);
            set_state(THINKING, "Thinking...");
        }
    } else if (!strcmp(type, "response.done")) {
        responding = false;
        reply_done = true;
        quiet_since_us = 0;
        const cJSON *response = cJSON_GetObjectItem(event, "response");
        const cJSON *status = cJSON_GetObjectItem(response, "status");
        if (cJSON_IsString(status) && !strcmp(status->valuestring, "failed")) {
            ESP_LOGE(TAG, "Reply failed");
            audio_tone(220, 200);
        }
    } else if (!strcmp(type, "response.output_audio.delta") || !strcmp(type, "response.audio.delta")) {
        const cJSON *delta = cJSON_GetObjectItem(event, "delta");
        size_t out = 0;
        if (!discarding && cJSON_IsString(delta) &&
            mbedtls_base64_decode(pcm, RX_BYTES, &out, (const unsigned char *)delta->valuestring,
                                  strlen(delta->valuestring)) == 0) {
            play_reply_audio(pcm, out);
        }
    } else if (!strcmp(type, "response.output_audio_transcript.done")) {
        const cJSON *text = cJSON_GetObjectItem(event, "transcript");
        if (cJSON_IsString(text)) ESP_LOGI(TAG, "Assistant: %s", text->valuestring);
    } else if (!strcmp(type, "relay.search.started")) {
        ui_set_status("Searching the web...");
    } else if (!strcmp(type, "error")) {
        const cJSON *error = cJSON_GetObjectItem(event, "error");
        const cJSON *code = cJSON_GetObjectItem(error, "code");
        const cJSON *message = cJSON_GetObjectItem(error, "message");
        /* Cancelling a reply that already finished is harmless. */
        if (!(cJSON_IsString(code) && strstr(code->valuestring, "cancel"))) {
            ESP_LOGE(TAG, "Azure error: %s", cJSON_IsString(message) ? message->valuestring : "unknown");
        }
    }
    cJSON_Delete(event);
}

static void on_ws_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    esp_websocket_event_data_t *event = data;
    switch (id) {
    case WEBSOCKET_EVENT_CONNECTED:
        connected = true;
        ESP_LOGI(TAG, "Connected to relay");
        send_session();
        break;
    case WEBSOCKET_EVENT_DATA:
        if (event->op_code != 0x1 || event->payload_len >= RX_BYTES) break; /* Text frames only. */
        memcpy(rx + event->payload_offset, event->data_ptr, event->data_len);
        if (event->payload_offset + event->data_len >= event->payload_len) {
            rx[event->payload_len] = '\0';
            handle_message(rx, event->payload_len);
        }
        break;
    case WEBSOCKET_EVENT_ERROR:
        if (event->error_handle.esp_ws_handshake_status_code) {
            int status = event->error_handle.esp_ws_handshake_status_code;
            ESP_LOGE(TAG, "Relay refused the connection (HTTP %d)", status);
            if (status == 401) auth_invalidate();
            if (status == 403) {
                backoff_s = 300; /* Not on the allow list; don't hammer the relay. */
                ui_set_status("Voice: this account is not allowed");
            }
        }
        /* fall through */
    case WEBSOCKET_EVENT_DISCONNECTED:
    case WEBSOCKET_EVENT_CLOSED:
        if (connected || ready) ESP_LOGW(TAG, "Disconnected from relay");
        connected = ready = responding = false;
        dropped = true;
        xTaskNotifyGive(voice_task_handle);
        break;
    default:
        break;
    }
}

static void ws_close(void)
{
    if (!ws) return;
    if (connected) esp_websocket_client_close(ws, pdMS_TO_TICKS(1000));
    esp_websocket_client_destroy(ws);
    ws = NULL;
    connected = ready = responding = dropped = false;
}

static void schedule_retry(void)
{
    retry_at_us = esp_timer_get_time() + backoff_s * 1000000LL;
    if (backoff_s < 30) backoff_s = backoff_s * 2 > 30 ? 30 : backoff_s * 2;
}

static void ws_open(void)
{
    static char token[2048];
    static char headers[2100];
    if (!auth_token(token, sizeof(token))) {
        schedule_retry();
        return;
    }
    char uri[200];
    snprintf(uri, sizeof(uri), "wss://%s/realtime", relay_base() + strlen("https://"));
    snprintf(headers, sizeof(headers), "Authorization: Bearer %s\r\n", token);
    esp_websocket_client_config_t config = {
        .uri = uri,
        .headers = headers,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 16 * 1024,
        .task_stack = 8192,
        .task_prio = 18,
        .network_timeout_ms = 10000,
        .reconnect_timeout_ms = 10000,
        .disable_auto_reconnect = true,
        .ping_interval_sec = 15,
        .pingpong_timeout_sec = 45,
        .keep_alive_enable = true,
    };
    ws = esp_websocket_client_init(&config);
    esp_websocket_register_events(ws, WEBSOCKET_EVENT_ANY, on_ws_event, NULL);
    ESP_LOGI(TAG, "Connecting to %s", uri);
    connect_started_us = esp_timer_get_time();
    if (esp_websocket_client_start(ws) != ESP_OK) {
        ws_close();
        schedule_retry();
    }
}

static void start_listening(int seconds)
{
    audio_uplink_drain();
    speech_active = false;
    listen_deadline_us = esp_timer_get_time() + seconds * 1000000LL;
    set_state(LISTENING, "Listening...");
    audio_route(MIC_UPLINK);
    xTaskNotifyGive(uplink_task_handle);
}

static void end_conversation(const char *why)
{
    audio_route(wake_available ? MIC_WAKE : MIC_OFF);
    if (ready) send_text("{\"type\":\"input_audio_buffer.clear\"}");
    last_use_us = esp_timer_get_time();
    set_state(IDLE, why ? why : idle_text);
}

static void begin_conversation(void)
{
    audio_route(MIC_OFF);
    last_use_us = esp_timer_get_time();
    if (!ws) retry_at_us = 0; /* Connect now; speech is buffered meanwhile. */
    audio_tone(1046, 80);
    vTaskDelay(pdMS_TO_TICKS(200)); /* Don't send the chime. */
    start_listening(FIRST_LISTEN_S);
}

/* Stops the reply and tells Azure how much of it was actually heard. */
static void interrupt_reply(void)
{
    discarding = true;
    if (responding) send_text("{\"type\":\"response.cancel\"}");
    uint32_t heard = audio_played_ms();
    if (item_id[0] && heard + 50 < item_ms) {
        char truncate[200];
        snprintf(truncate, sizeof(truncate),
                 "{\"type\":\"conversation.item.truncate\",\"item_id\":\"%s\",\"content_index\":0,\"audio_end_ms\":%u}",
                 item_id, (unsigned)heard);
        send_text(truncate);
    }
    audio_flush();
    responding = false;
    reply_done = true;
}

/* Runs the conversation and keeps a session open while the device is in use. */
static void voice_task(void *arg)
{
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(50));
        int64_t now = esp_timer_get_time();

        if (wake_requested) {
            wake_requested = false;
            if (state == IDLE) begin_conversation();
        }
        if (tap_requested) {
            tap_requested = false;
            if (state == IDLE) {
                begin_conversation();
            } else if (state == LISTENING) {
                end_conversation(NULL);
            } else {
                interrupt_reply();
                start_listening(FOLLOW_UP_S);
            }
        }

        now = esp_timer_get_time();
        if (state == LISTENING) {
            if (!ready && now - state_since_us > CONNECT_GIVE_UP_US) {
                ESP_LOGE(TAG, "Could not reach the relay");
                audio_tone(220, 250);
                end_conversation("Voice unavailable - tap to retry");
            } else if (ready && !speech_active && now > listen_deadline_us) {
                end_conversation(NULL);
            }
        } else if (state == THINKING || state == SPEAKING) {
            if (dropped) {
                audio_flush();
                audio_tone(220, 250);
                end_conversation("Connection lost - tap to retry");
            } else if (reply_done && !audio_busy()) {
                if (!quiet_since_us) quiet_since_us = now;
                if (now - quiet_since_us > ECHO_TAIL_US) start_listening(FOLLOW_UP_S);
            } else if (state == THINKING && !responding && !reply_done && now - state_since_us > NO_REPLY_US) {
                start_listening(FOLLOW_UP_S);
            }
        }

        bool idle = CONFIG_VOICE_IDLE_MINUTES > 0 && state == IDLE && !audio_busy() &&
                    now - last_use_us > CONFIG_VOICE_IDLE_MINUTES * 60 * 1000000LL;
        if (ws && (dropped || (!ready && now - connect_started_us > 20 * 1000000LL))) {
            ws_close();
            schedule_retry();
        }
        if (ws && connected && idle) {
            ESP_LOGI(TAG, "Idle, closing the connection");
            ws_close();
        } else if (!ws && !idle && now >= retry_at_us) {
            ws_open();
        }
    }
}

/* Streams microphone audio while listening. Azure's voice detection decides when each question ends. */
static void uplink_task(void *arg)
{
    uint8_t *chunk = heap_caps_malloc(SEND_MAX, MALLOC_CAP_INTERNAL);
    static char message[SEND_MAX * 4 / 3 + 128];
    bool cleared = false;
    for (;;) {
        if (state != LISTENING) {
            cleared = false;
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
            continue;
        }
        if (!ready) { /* Keep recording into the buffer until the session is ready. */
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        if (!cleared) {
            send_text("{\"type\":\"input_audio_buffer.clear\"}");
            cleared = true;
        }
        size_t n = audio_uplink_read(chunk, SEND_MAX, pdMS_TO_TICKS(60));
        if (n > 0 && state == LISTENING) {
            size_t len = 0;
            int head = snprintf(message, sizeof(message), "{\"type\":\"input_audio_buffer.append\",\"audio\":\"");
            mbedtls_base64_encode((unsigned char *)message + head, sizeof(message) - head - 3, &len, chunk, n);
            strcpy(message + head + len, "\"}");
            send_text(message);
        }
    }
}

void voice_wake(void)
{
    wake_requested = true;
    if (voice_task_handle) xTaskNotifyGive(voice_task_handle);
}

void voice_tap(void)
{
    tap_requested = true;
    if (voice_task_handle) xTaskNotifyGive(voice_task_handle);
}

void voice_start(void)
{
    if (strstr(CONFIG_VOICE_RELAY_URL, "REGION") || strncmp(CONFIG_VOICE_RELAY_URL, "https://", 8) != 0) {
        ESP_LOGW(TAG, "Voice assistant disabled: set the relay URL with idf.py menuconfig");
        ui_set_status("Voice off: no relay URL configured");
        return;
    }
    rx = heap_caps_malloc(RX_BYTES + 1, MALLOC_CAP_SPIRAM);
    pcm = heap_caps_malloc(RX_BYTES, MALLOC_CAP_SPIRAM);
    assert(rx && pcm);
    audio_start();
    auth_init();
    wake_available = wake_start();
    if (wake_available) {
        snprintf(idle_text, sizeof(idle_text), "Say \"%s\" or tap here to talk", wake_phrase());
    } else {
        strlcpy(idle_text, "Tap here to talk", sizeof(idle_text));
    }
    ui_set_status("Voice: connecting...");
    audio_route(wake_available ? MIC_WAKE : MIC_OFF);
    last_use_us = esp_timer_get_time(); /* Connect right away so the first question is fast too. */
    xTaskCreatePinnedToCore(uplink_task, "uplink", 6144, NULL, 17, &uplink_task_handle, 0);
    xTaskCreatePinnedToCore(voice_task, "voice", 8192, NULL, 10, &voice_task_handle, 0);
}
