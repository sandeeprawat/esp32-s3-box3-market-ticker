#include "voice.h"
#ifdef CONFIG_VOICE_ENABLED
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "internal.h"
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"
#include "nvs.h"

#define SECOND INT64_C(1000000)
enum { MESSAGE_LIMIT = 256 * 1024, BATCH = 4 };
static char *inbound, *outbound, *http_body;
static uint8_t *decoded;
static esp_websocket_client_handle_t socket_handle;
static atomic_bool online, configured, disconnected, forbidden, mute_reply;
static int64_t last_activity;
static char auth_header[3072];
// The HTTP upgrade also needs room for the request line, host and WebSocket headers.
_Static_assert(CONFIG_WS_BUFFER_SIZE >= sizeof(auth_header) + 512,
               "Set CONFIG_WS_BUFFER_SIZE=4096 in sdkconfig for Google voice sign-in");
static int64_t renew_at;

static const char *field(cJSON *object, const char *name)
{
    return cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(object, name));
}

static int number(cJSON *object, const char *name, int fallback)
{
    cJSON *value = cJSON_GetObjectItemCaseSensitive(object, name);
    return cJSON_IsNumber(value) && value->valueint > 0 ? value->valueint : fallback;
}

static esp_err_t receive_body(esp_http_client_event_t *event)
{
    if (event->event_id == HTTP_EVENT_ON_DATA) {
        size_t *length = event->user_data;
        if (event->data_len < 0 || (size_t)event->data_len >= 8192 - *length) return ESP_FAIL;
        memcpy(http_body + *length, event->data, event->data_len);
        *length += event->data_len;
    }
    return ESP_OK;
}

static int request(const char *route, const char *key, const char *value, cJSON **reply)
{
    *reply = NULL;
    char address[256];
    snprintf(address, sizeof(address), "%s/auth/google/%s", CONFIG_VOICE_RELAY_URL, route);
    size_t length = 0;
    esp_http_client_config_t options = {
        .url = address, .method = HTTP_METHOD_POST, .timeout_ms = 8000,
        .crt_bundle_attach = esp_crt_bundle_attach, .disable_auto_redirect = true,
        .event_handler = receive_body, .user_data = &length,
    };
    esp_http_client_handle_t client = esp_http_client_init(&options);
    if (!client) return 0;
    int code = 0;
    cJSON *data = cJSON_CreateObject();
    if (data && (!key || cJSON_AddStringToObject(data, key, value))) {
        char *body = cJSON_PrintUnformatted(data);
        if (body) {
            esp_http_client_set_header(client, "Content-Type", "application/json");
            esp_http_client_set_post_field(client, body, strlen(body));
            if (esp_http_client_perform(client) == ESP_OK) {
                code = esp_http_client_get_status_code(client);
                *reply = cJSON_ParseWithLength(http_body, length);
            }
            cJSON_free(body);
        }
    }
    cJSON_Delete(data);
    esp_http_client_cleanup(client);
    return code;
}

static bool accept_credentials(cJSON *reply)
{
    const char *identity = field(reply, "idToken");
    if (!identity || !*identity || strpbrk(identity, "\r\n") ||
        strlen(identity) + 32 > sizeof(auth_header)) return false;
    snprintf(auth_header, sizeof(auth_header), "Authorization: Bearer %s\r\n", identity);
    renew_at = esp_timer_get_time() + (number(reply, "expiresIn", 3600) - 60) * SECOND;
    const char *refresh = field(reply, "refreshToken");
    nvs_handle_t store;
    if (refresh && nvs_open("ticker_voice", NVS_READWRITE, &store) == ESP_OK) {
        if (nvs_set_str(store, "renew", refresh) == ESP_OK &&
            nvs_set_str(store, "origin", CONFIG_VOICE_RELAY_URL) == ESP_OK) nvs_commit(store);
        nvs_close(store);
    }
    return true;
}

static bool authorize(void)
{
    if (esp_timer_get_time() < renew_at) return true;
    nvs_handle_t store;
    cJSON *reply;
    if (nvs_open("ticker_voice", NVS_READONLY, &store) == ESP_OK) {
        char origin[192], refresh[1536];
        size_t a = sizeof(origin), b = sizeof(refresh);
        bool saved = nvs_get_str(store, "origin", origin, &a) == ESP_OK &&
                     !strcmp(origin, CONFIG_VOICE_RELAY_URL) &&
                     nvs_get_str(store, "renew", refresh, &b) == ESP_OK;
        nvs_close(store);
        if (saved) {
            int code = request("refresh", "refreshToken", refresh, &reply);
            bool ok = code == 200 && accept_credentials(reply);
            cJSON_Delete(reply);
            if (code != 401 && code != 403) return ok;
        }
    }
    voice_io.paired = false;
    int code = request("device", NULL, NULL, &reply);
    const char *device = field(reply, "deviceCode");
    const char *pin = field(reply, "userCode");
    bool ok = false;
    if (code == 200 && device && *device && pin && *pin && strlen(pin) < VOICE_CODE_SIZE) {
        int delay = number(reply, "interval", 5);
        int64_t until = esp_timer_get_time() + SECOND * number(reply, "expiresIn", 900);
        voice_signin_code(pin, until);
        ESP_LOGI("voice", "Google device sign-in pending");
        while (esp_timer_get_time() < until && delay <= 90) {
            vTaskDelay(pdMS_TO_TICKS(delay * 1000));
            if (esp_timer_get_time() >= until) break;
            cJSON *result;
            code = request("token", "deviceCode", device, &result);
            if (code == 200) ok = accept_credentials(result);
            if (cJSON_IsTrue(cJSON_GetObjectItem(result, "slowDown"))) delay += 5;
            cJSON_Delete(result);
            if (code && code != 202) break;
        }
        voice_link_status(ok ? "Voice connecting..." : "Sign-in retrying...");
    }
    cJSON_Delete(reply);
    return ok;
}

static void dispatch(size_t length)
{
    cJSON *event = cJSON_ParseWithLength(inbound, length);
    const char *kind = field(event, "type");
    if (!kind) goto done;
    if (!strcmp(kind, "session.updated")) {
        configured = true;
    } else if (!strcmp(kind, "response.done")) {
        voice_io.answering = false;
    } else if (!strcmp(kind, "response.created")) {
        if (!voice_io.active && !mute_reply) voice_io.answering = true;
    } else if (!strcmp(kind, "error")) {
        const char *code = field(cJSON_GetObjectItem(event, "error"), "code");
        if (!code || !strstr(code, "cancel")) disconnected = true;
    } else if (!strcmp(kind, "response.output_audio.delta") || !strcmp(kind, "response.audio.delta")) {
        size_t size = 0;
        const char *encoded = field(event, "delta");
        if (!mute_reply && !voice_io.interrupt && encoded &&
            !mbedtls_base64_decode(decoded, MESSAGE_LIMIT, &size,
                                   (const unsigned char *)encoded, strlen(encoded))) {
            size_t offset = 0;
            size &= ~(size_t)1;
            while (offset < size && !mute_reply && !voice_io.interrupt && !disconnected) {
                offset += xStreamBufferSend(voice_io.playback, decoded + offset, size - offset,
                                            pdMS_TO_TICKS(80));
            }
        }
    }
done:
    cJSON_Delete(event);
}

static void on_socket(void *context, esp_event_base_t base, int32_t id, void *payload)
{
    static size_t message_bytes;
    esp_websocket_event_data_t *part = payload;
    switch (id) {
    case WEBSOCKET_EVENT_CONNECTED:
        message_bytes = 0;
        online = true;
        break;
    case WEBSOCKET_EVENT_DATA:
        // A text message can span continuation frames, each delivered in multiple reads.
        if (part->op_code != 1 && part->op_code != 0) break;
        if (part->op_code == 1 && !part->payload_offset) message_bytes = 0;
        if (part->data_len < 0 || part->payload_len < part->data_len ||
            part->payload_offset < 0 || part->payload_offset > part->payload_len - part->data_len ||
            (size_t)part->data_len > MESSAGE_LIMIT - message_bytes) {
            disconnected = true;
            break;
        }
        if (part->data_len) memcpy(inbound + message_bytes, part->data_ptr, part->data_len);
        message_bytes += part->data_len;
        if (part->fin && part->payload_offset + part->data_len == part->payload_len) {
            dispatch(message_bytes);
            message_bytes = 0;
        }
        break;
    case WEBSOCKET_EVENT_ERROR:
        if (part && (part->error_handle.esp_ws_handshake_status_code == 401 ||
                     part->error_handle.esp_ws_handshake_status_code == 403)) forbidden = true;
        disconnected = true;
        break;
    case WEBSOCKET_EVENT_CLOSED:
    case WEBSOCKET_EVENT_DISCONNECTED:
        disconnected = true;
        break;
    }
}

static bool transmit(const char *json)
{
    int len = strlen(json);
    if (esp_websocket_client_send_text(socket_handle, json, len, pdMS_TO_TICKS(1500)) == len) return true;
    disconnected = true;
    return false;
}

static void close_link(void)
{
    disconnected = true;
    if (socket_handle) esp_websocket_client_destroy(socket_handle);
    socket_handle = NULL;
    if (forbidden) renew_at = 0;
    forbidden = online = configured = disconnected = false;
    voice_io.answering = false;
}

static bool connect_link(void)
{
    voice_link_status("Voice connecting...");
    if (!authorize()) return false;
    voice_io.paired = true;
    voice_link_status("Voice connecting...");
    char endpoint[224];
    const char *base = CONFIG_VOICE_RELAY_URL;
    if (strlen(base) <= 8) return false;
    snprintf(endpoint, sizeof(endpoint), "wss://%s/realtime", base + 8);
    esp_websocket_client_config_t options = {
        .uri = endpoint, .headers = auth_header, .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_reconnect = true, .network_timeout_ms = 8000, .task_stack = 9216,
        .buffer_size = 8192, .ping_interval_sec = 20,
    };
    socket_handle = esp_websocket_client_init(&options);
    return socket_handle &&
           esp_websocket_register_events(socket_handle, WEBSOCKET_EVENT_ANY, on_socket, NULL) == ESP_OK &&
           esp_websocket_client_start(socket_handle) == ESP_OK;
}

static bool append(int start, int frames)
{
    const char prefix[] = "{\"audio\":\"";
    memcpy(outbound, prefix, sizeof(prefix) - 1);
    size_t written;
    if (mbedtls_base64_encode((unsigned char *)outbound + sizeof(prefix) - 1, 6000, &written,
                              (uint8_t *)&voice_io.frames[start], frames * sizeof(pcm_frame_t))) {
        disconnected = true;
        return false;
    }
    strcpy(outbound + sizeof(prefix) - 1 + written, "\",\"type\":\"input_audio_buffer.append\"}");
    return transmit(outbound);
}

// Only this task sends or destroys a socket. On reconnect, replay the published prefix.
void voice_relay(void *unused)
{
    inbound = heap_caps_malloc(MESSAGE_LIMIT, MALLOC_CAP_SPIRAM);
    decoded = heap_caps_malloc(MESSAGE_LIMIT, MALLOC_CAP_SPIRAM);
    outbound = heap_caps_malloc(6144, MALLOC_CAP_SPIRAM);
    http_body = heap_caps_malloc(8192, MALLOC_CAP_SPIRAM);
    if (!inbound || !decoded || !outbound || !http_body) {
        voice_link_status("Voice: relay buffers unavailable");
        ESP_LOGE("voice", "Relay allocation failed, largest PSRAM block: %u",
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
        free(inbound);
        free(decoded);
        free(outbound);
        free(http_body);
        vTaskDelete(NULL);
        return;
    }
    int sent = 0, retry = 1;
    int64_t retry_at = 0, deadline = 0, session_until = 0;
    bool setup = false, cleared = false, announced = false;
    last_activity = esp_timer_get_time();
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(20));
        int64_t now = esp_timer_get_time();
        if (voice_io.active && !deadline) {
            deadline = now + 24 * SECOND;
            retry_at = 0;
        }
        if (voice_io.active || voice_io.speaking) last_activity = now;
        if (deadline && now >= deadline && voice_io.finished) {
            voice_io.interrupt = voice_io.active = false;
            deadline = 0;
            disconnected = true;
        }
        if (voice_io.answering && now - last_activity > 60 * SECOND) disconnected = true;
        if (disconnected || (socket_handle && !configured && now >= session_until)) {
            close_link();
            setup = cleared = announced = false;
            sent = 0;
            retry_at = now + retry * SECOND;
            if (retry < 32) retry *= 2;
            voice_link_status("Voice reconnecting");
        }
        if (CONFIG_VOICE_IDLE_MINUTES && voice_io.paired && !voice_io.active && !voice_io.answering &&
            now - last_activity > CONFIG_VOICE_IDLE_MINUTES * 60 * SECOND) {
            if (socket_handle) {
                close_link();
                setup = announced = false;
                voice_link_status("Hi ESP / hold BOOT");
            }
            continue;
        }
        if (!socket_handle) {
            if (now >= retry_at) {
                if (!connect_link()) disconnected = true;
                session_until = esp_timer_get_time() + 18 * SECOND;
            }
            continue;
        }
        if (online && !setup) {
            setup = transmit("{\"type\":\"session.update\",\"session\":{\"type\":\"realtime\","
                             "\"output_modalities\":[\"audio\"],\"audio\":{\"input\":{"
                             "\"turn_detection\":null,\"format\":{\"type\":\"audio/pcm\",\"rate\":24000}},"
                             "\"output\":{\"format\":{\"type\":\"audio/pcm\",\"rate\":24000}}}}}");
        }
        if (!setup || !configured) continue;
        if (!announced) {
            retry = 1;
            announced = true;
            ESP_LOGI("voice", "Realtime session ready");
            voice_link_status("Hi ESP / hold BOOT");
        }
        if (!voice_io.active) continue;
        if (voice_io.interrupt) {
            mute_reply = true;
            if (voice_io.answering && !transmit("{\"type\":\"response.cancel\"}")) continue;
            voice_io.answering = false;
            voice_io.interrupt = false;
        }
        bool final = voice_io.finished;
        int available = voice_io.count;
        if (available && !cleared) {
            cleared = transmit("{\"type\":\"input_audio_buffer.clear\"}");
            if (!cleared) continue;
        }
        int remaining = available - sent;
        if (remaining > 0 && (final || remaining >= 2)) {
            int n = remaining > BATCH ? BATCH : remaining;
            if (append(sent, n)) sent += n;
        }
        if (!final || sent != available) continue;
        if (sent) {
            if (!transmit("{\"type\":\"input_audio_buffer.commit\"}")) continue;
            mute_reply = false;
            voice_io.answering = true;
            if (!transmit("{\"type\":\"response.create\"}")) voice_io.answering = false;
        }
        cleared = false;
        sent = 0;
        deadline = 0;
        voice_io.active = false;
    }
}
#endif
