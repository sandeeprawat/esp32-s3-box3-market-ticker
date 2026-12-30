#include <string.h>
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/task.h"
#include "nvs.h"
#include "ui.h"
#include "voice.h"

static const char *TAG = "auth";
static char base[160];
static char id_token[2048];
static int64_t expires_us;

#define NVS_NAMESPACE "voiceai"
#define NVS_REFRESH "refresh"

const char *relay_base(void) { return base; }

void auth_init(void)
{
    strlcpy(base, CONFIG_VOICE_RELAY_URL, sizeof(base));
    size_t len = strlen(base);
    while (len > 0 && base[len - 1] == '/') base[--len] = '\0';
    if (strncmp(base, "https://", 8) != 0) ESP_LOGE(TAG, "Relay URL must start with https://");
}

/* POSTs JSON to the relay. Returns the HTTP status, or -1 if the request failed. */
static int post(const char *path, const char *body, char *out, size_t size)
{
    char url[224];
    snprintf(url, sizeof(url), "%s%s", base, path);
    esp_http_client_config_t config = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 20000,
        .disable_auto_redirect = true,
        .buffer_size = 2048,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) return -1;
    int status = -1;
    size_t length = body ? strlen(body) : 0;
    esp_http_client_set_header(client, "Content-Type", "application/json");
    if (esp_http_client_open(client, length) == ESP_OK &&
        (length == 0 || esp_http_client_write(client, body, length) == (int)length) &&
        esp_http_client_fetch_headers(client) >= 0) {
        status = esp_http_client_get_status_code(client);
        int total = 0, n;
        while (total < (int)size - 1 && (n = esp_http_client_read(client, out + total, size - 1 - total)) > 0) total += n;
        out[total] = '\0';
    }
    esp_http_client_cleanup(client);
    return status;
}

static bool load_refresh(char *out, size_t size)
{
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK) return false;
    bool ok = nvs_get_str(nvs, NVS_REFRESH, out, &size) == ESP_OK;
    nvs_close(nvs);
    return ok;
}

static void save_refresh(const char *value)
{
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs) != ESP_OK) return;
    if (value) nvs_set_str(nvs, NVS_REFRESH, value);
    else nvs_erase_key(nvs, NVS_REFRESH);
    nvs_commit(nvs);
    nvs_close(nvs);
}

/* Stores tokens from a relay sign-in response. */
static bool store(const char *json)
{
    cJSON *root = cJSON_Parse(json);
    const cJSON *token = cJSON_GetObjectItem(root, "idToken");
    bool ok = cJSON_IsString(token) && strlen(token->valuestring) < sizeof(id_token);
    if (ok) {
        strcpy(id_token, token->valuestring);
        const cJSON *expires = cJSON_GetObjectItem(root, "expiresIn");
        expires_us = esp_timer_get_time() + (int64_t)(cJSON_IsNumber(expires) ? expires->valuedouble : 3600) * 1000000;
        const cJSON *refresh = cJSON_GetObjectItem(root, "refreshToken");
        if (cJSON_IsString(refresh)) save_refresh(refresh->valuestring);
        const cJSON *account = cJSON_GetObjectItem(root, "account");
        if (cJSON_IsString(account)) ESP_LOGI(TAG, "Signed in as %s", account->valuestring);
    }
    cJSON_Delete(root);
    return ok;
}

static void error_text(const char *json, char *out, size_t size)
{
    cJSON *root = cJSON_Parse(json);
    const cJSON *error = cJSON_GetObjectItem(root, "error");
    strlcpy(out, cJSON_IsString(error) ? error->valuestring : "unknown error", size);
    cJSON_Delete(root);
}

/* Google code sign-in: the user enters a short code at google.com/device on any phone or computer. */
static bool sign_in(void)
{
    static char response[4096];
    int status = post("/auth/google/device", NULL, response, sizeof(response));
    if (status != 200) {
        ESP_LOGE(TAG, "Could not start sign-in (HTTP %d). Is Google sign-in enabled on the relay?", status);
        return false;
    }
    cJSON *root = cJSON_Parse(response);
    const cJSON *device = cJSON_GetObjectItem(root, "deviceCode");
    const cJSON *code = cJSON_GetObjectItem(root, "userCode");
    const cJSON *url = cJSON_GetObjectItem(root, "verificationUrl");
    const cJSON *interval = cJSON_GetObjectItem(root, "interval");
    const cJSON *expires = cJSON_GetObjectItem(root, "expiresIn");
    if (!cJSON_IsString(device) || !cJSON_IsString(code) || !cJSON_IsString(url)) {
        cJSON_Delete(root);
        return false;
    }
    char body[600];
    snprintf(body, sizeof(body), "{\"deviceCode\":\"%s\"}", device->valuestring);
    char user_code[32], page[96];
    strlcpy(user_code, code->valuestring, sizeof(user_code));
    strlcpy(page, url->valuestring, sizeof(page));
    int wait_ms = (cJSON_IsNumber(interval) ? interval->valueint : 5) * 1000;
    int64_t deadline = esp_timer_get_time() + (int64_t)(cJSON_IsNumber(expires) ? expires->valueint : 1800) * 1000000;
    cJSON_Delete(root);

    ESP_LOGW(TAG, "Sign in: open %s and enter %s", page, user_code);
    ui_show_signin(page, user_code);
    ui_set_status("Voice: sign in at google.com/device");
    audio_tone(660, 120);
    audio_tone(880, 120);
    while (esp_timer_get_time() < deadline) {
        vTaskDelay(pdMS_TO_TICKS(wait_ms));
        status = post("/auth/google/token", body, response, sizeof(response));
        if (status == 202) {
            if (strstr(response, "\"slowDown\":true")) wait_ms += 5000;
            continue;
        }
        if (status == 200 && store(response)) {
            ui_hide_signin();
            return true;
        }
        char reason[160];
        error_text(response, reason, sizeof(reason));
        ESP_LOGE(TAG, "Sign-in failed (HTTP %d): %s", status, reason);
        ui_hide_signin();
        ui_set_status("Voice: sign-in failed - tap to retry");
        return false;
    }
    ESP_LOGE(TAG, "The sign-in code expired.");
    ui_hide_signin();
    ui_set_status("Voice: sign-in expired - tap to retry");
    return false;
}

bool auth_token(char *out, size_t size)
{
    if (id_token[0] && expires_us - esp_timer_get_time() > 120 * 1000000LL) {
        strlcpy(out, id_token, size);
        return true;
    }
    static char refresh[1024];
    static char response[4096];
    if (load_refresh(refresh, sizeof(refresh))) {
        char body[1100];
        snprintf(body, sizeof(body), "{\"refreshToken\":\"%s\"}", refresh);
        int status = post("/auth/google/refresh", body, response, sizeof(response));
        if (status == 200 && store(response)) {
            strlcpy(out, id_token, size);
            return true;
        }
        if (status == 401 || status == 403) {
            char reason[160];
            error_text(response, reason, sizeof(reason));
            ESP_LOGE(TAG, "Sign-in no longer valid: %s", reason);
            auth_forget();
        } else {
            ESP_LOGE(TAG, "Token refresh failed (HTTP %d)", status);
            return false;
        }
    }
    if (!sign_in()) return false;
    strlcpy(out, id_token, size);
    return true;
}

void auth_invalidate(void) { expires_us = 0; }

void auth_forget(void)
{
    save_refresh(NULL);
    id_token[0] = '\0';
    expires_us = 0;
}
