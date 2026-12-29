#include "location.h"

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "nvs.h"
#include "widgets.h"

static portMUX_TYPE cache_lock = portMUX_INITIALIZER_UNLOCKED;
static location_t cached;
static bool available;
static uint32_t revision;

// Handlers never take this mutex: httpd_stop waits for them to finish.
static pthread_mutex_t lifecycle = PTHREAD_MUTEX_INITIALIZER;
static httpd_handle_t server;
static char path[34];
static int64_t expires;
static atomic_bool active;

static const char page[] =
    "<!doctype html><html lang=en><meta charset=utf-8>"
    "<meta name=viewport content='width=device-width,initial-scale=1'>"
    "<meta name=referrer content=no-referrer><title>Weather location</title>"
    "<script>(()=>{const param=new URLSearchParams(window.location.search).get('scoutTheme');"
    "const theme=param||(window.matchMedia('(prefers-color-scheme: dark)').matches?'dark':'light');"
    "document.documentElement.setAttribute('data-theme',theme)})();</script>"
    "<style>"
    ":root {"
    "  color-scheme: light;"
    "  --cp-bg: #f7f4ef;"
    "  --cp-bg-elevated: #fcfbf8;"
    "  --cp-surface: #ffffff;"
    "  --cp-surface-soft: #f5f5f5;"
    "  --cp-border: #dedede;"
    "  --cp-border-strong: #919191;"
    "  --cp-text: #242424;"
    "  --cp-text-muted: #5c5c5c;"
    "  --cp-text-soft: #6f6f6f;"
    "  --cp-accent: #b11f4b;"
    "  --cp-accent-hover: #9a1a41;"
    "  --cp-accent-soft: rgba(177, 31, 75, 0.08);"
    "  --cp-accent-fg: #ffffff;"
    "  --cp-success: #16a34a;"
    "  --cp-danger: #dc2626;"
    "  --cp-warning: #f59e0b;"
    "  --cp-link: #0078d4;"
    "  --cp-shadow: 0 18px 48px rgba(0, 0, 0, 0.12);"
    "  --cp-overlay: rgba(255, 255, 255, 0.8);"
    "  --cp-panel: rgba(255, 255, 255, 0.86);"
    "  --cp-panel-strong: rgba(255, 255, 255, 0.96);"
    "  --cp-sheen: rgba(255, 255, 255, 0.55);"
    "  --cp-highlight: rgba(177, 31, 75, 0.12);"
    "}"
    "html[data-theme=\"dark\"] {"
    "  color-scheme: dark;"
    "  --cp-bg: #3d3b3a;"
    "  --cp-bg-elevated: #343231;"
    "  --cp-surface: #292929;"
    "  --cp-surface-soft: #2e2e2e;"
    "  --cp-border: #474747;"
    "  --cp-border-strong: #5f5f5f;"
    "  --cp-text: #dedede;"
    "  --cp-text-muted: #919191;"
    "  --cp-text-soft: #b0b0b0;"
    "  --cp-accent: #fd8ea1;"
    "  --cp-accent-hover: #fb7b91;"
    "  --cp-accent-soft: rgba(253, 142, 161, 0.14);"
    "  --cp-accent-fg: #1a1a1a;"
    "  --cp-success: #4ade80;"
    "  --cp-danger: #f87171;"
    "  --cp-warning: #fbbf24;"
    "  --cp-link: #4da6ff;"
    "  --cp-shadow: 0 18px 48px rgba(0, 0, 0, 0.32);"
    "  --cp-overlay: rgba(41, 41, 41, 0.88);"
    "  --cp-panel: rgba(41, 41, 41, 0.72);"
    "  --cp-panel-strong: rgba(41, 41, 41, 0.96);"
    "  --cp-sheen: rgba(255, 255, 255, 0.04);"
    "  --cp-highlight: rgba(253, 142, 161, 0.12);"
    "}"
    "body{font:16px 'Segoe UI',Aptos,Calibri,-apple-system,BlinkMacSystemFont,sans-serif;"
    "background:var(--cp-bg);color:var(--cp-text);margin:24px auto;padding:0 16px;max-width:26rem}"
    "input,button{font:inherit;box-sizing:border-box;width:100%;padding:12px;margin:4px 0 12px;"
    "border:1px solid var(--cp-border);border-radius:.625rem;background:var(--cp-surface);color:inherit}"
    "button{background:var(--cp-accent);color:var(--cp-accent-fg)}"
    "p{color:var(--cp-text-muted)}</style>"
    "<h1>Weather location</h1><p>Search with Open-Meteo or enter coordinates below.</p>"
    "<form id=search><input id=city aria-label=City placeholder=City required maxlength=80>"
    "<button>Find city</button></form><div id=results></div>"
    "<form id=weather><label>Latitude<input id=lat type=number step=any min=-90 max=90 required></label>"
    "<label>Longitude<input id=lon type=number step=any min=-180 max=180 required></label>"
    "<label>Label (optional)<input id=label maxlength=31></label><button id=save>Save on device</button></form>"
    "<p role=status id=msg>Use this link within five minutes.</p>"
    "<script>const el=id=>document.getElementById(id),results=el('results'),msg=el('msg');"
    "el('search').onsubmit=async e=>{e.preventDefault();results.replaceChildren();"
    "results.textContent='Searching...';try{"
    "const r=await fetch('https://geocoding-api.open-meteo.com/v1/search?count=5&name='+"
    "encodeURIComponent(el('city').value.trim()),{referrerPolicy:'no-referrer',credentials:'omit'});"
    "if(!r.ok)throw Error();const places=(await r.json()).results||[];"
    "results.textContent=places.length?'Choose a match':'No matches';"
    "for(const p of places){const b=document.createElement('button');"
    "b.textContent=[p.name,p.admin1,p.country].filter(Boolean).join(', ');"
    "b.onclick=()=>{el('lat').value=p.latitude;el('lon').value=p.longitude;"
    "el('label').value=p.name;results.replaceChildren()};results.append(b)}"
    "}catch{results.textContent='Search unavailable. Enter coordinates instead.'}};"
    "el('weather').onsubmit=async e=>{e.preventDefault();const name=el('label').value.trim();"
    "if(new TextEncoder().encode(name).length>31){msg.textContent='Shorten the label to 31 bytes.';return}"
    "el('save').disabled=true;msg.textContent='Saving...';try{"
    "const body=['lat','lon'].map(id=>Math.round(el(id).valueAsNumber*1e6)).concat(name).join('\\n');"
    "const r=await fetch(location.pathname,{method:'POST',headers:{'Content-Type':'text/plain'},body});"
    "if(!r.ok)throw Error();document.body.textContent='Location saved. You can close this page.'"
    "}catch{el('save').disabled=false;msg.textContent='Check the device. If not saved, retry with a new QR code.'}}"
    "</script></html>";

static bool valid_text(const char *text, size_t size)
{
    const uint8_t *p = (const uint8_t *)text;
    const uint8_t *end = memchr(p, 0, size);
    if (!end) return false;
    while (p < end) {
        uint8_t c = *p++;
        if (c < 32 || c == 127) return false;
        if (c < 128) continue;
        if (c < 0xc2 || c > 0xf4) return false;
        int n = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
        if (end - p < n || (c == 0xe0 && *p < 0xa0) || (c == 0xed && *p >= 0xa0) ||
            (c == 0xf0 && *p < 0x90) || (c == 0xf4 && *p >= 0x90)) return false;
        while (n--) if ((*p++ & 0xc0) != 0x80) return false;
    }
    return true;
}

static bool valid_location(const location_t *loc)
{
    return loc && loc->lat_e6 >= -90000000 && loc->lat_e6 <= 90000000 &&
           loc->lon_e6 >= -180000000 && loc->lon_e6 <= 180000000 &&
           valid_text(loc->name, sizeof(loc->name));
}

static void copy_field(const cJSON *item, const char *key, char *dst, size_t size)
{
    const char *value = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, key));
    if (!value) return;
    size_t n = strnlen(value, size - 1);
    while (n && (value[n] & 0xc0) == 0x80) --n;
    memcpy(dst, value, n);
    dst[n] = 0;
    if (!valid_text(dst, size)) dst[0] = 0;
}

int location_search(const char *query, city_match_t matches[CITY_MATCHES])
{
    if (!query || !*query || strlen(query) >= CITY_QUERY_BYTES) return -1;
    static const char prefix[] = "https://geocoding-api.open-meteo.com/v1/search?count=3&language=en&name=";
    char url[sizeof(prefix) + 3 * CITY_QUERY_BYTES];
    memcpy(url, prefix, sizeof(prefix));
    char *out = url + sizeof(prefix) - 1;
    static const char hex[] = "0123456789ABCDEF";
    for (const unsigned char *p = (const unsigned char *)query; *p; ++p) {
        *out++ = '%';
        *out++ = hex[*p >> 4];
        *out++ = hex[*p & 15];
    }
    *out = 0;
    char *body = widget_fetch(url);
    if (!body) return -1;
    cJSON *root = cJSON_ParseWithOpts(body, NULL, true);
    free(body);
    const cJSON *results = cJSON_GetObjectItemCaseSensitive(root, "results");
    int count = -1;
    if (cJSON_IsObject(root) && !cJSON_GetObjectItemCaseSensitive(root, "error") &&
        (!results || cJSON_IsArray(results))) {
        count = 0;
        for (const cJSON *item = results ? results->child : NULL; item; item = item->next) {
            double lat = cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(item, "latitude"));
            double lon = cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(item, "longitude"));
            if (!(lat >= -90 && lat <= 90 && lon >= -180 && lon <= 180)) continue;
            city_match_t match = {.location = {.lat_e6 = lround(lat * 1e6), .lon_e6 = lround(lon * 1e6)}};
            copy_field(item, "name", match.location.name, sizeof(match.location.name));
            if (!match.location.name[0]) continue;
            copy_field(item, "admin1", match.region, sizeof(match.region));
            copy_field(item, "country_code", match.country, sizeof(match.country));
            if (!match.country[0]) copy_field(item, "country", match.country, sizeof(match.country));
            matches[count++] = match;
            if (count == CITY_MATCHES) break;
        }
        if (!count && cJSON_GetArraySize(results)) count = -1;
    }
    cJSON_Delete(root);
    return count;
}

void location_load(void)
{
    pthread_mutex_lock(&lifecycle);
    nvs_handle_t handle;
    if (!server && nvs_open("weather", NVS_READONLY, &handle) == ESP_OK) {
        location_t loc;
        size_t size = sizeof(loc);
        if (nvs_get_blob(handle, "location", &loc, &size) == ESP_OK &&
            size == sizeof(loc) && valid_location(&loc)) {
            portENTER_CRITICAL(&cache_lock);
            cached = loc;
            available = true;
            portEXIT_CRITICAL(&cache_lock);
        }
        nvs_close(handle);
    }
    pthread_mutex_unlock(&lifecycle);
}

bool location_read(location_t *out)
{
    if (!out) return false;
    portENTER_CRITICAL(&cache_lock);
    *out = cached;
    bool ok = available;
    portEXIT_CRITICAL(&cache_lock);
    return ok;
}

uint32_t location_revision(void)
{
    portENTER_CRITICAL(&cache_lock);
    uint32_t value = revision;
    portEXIT_CRITICAL(&cache_lock);
    return value;
}

static bool coordinate(char **input, int32_t *value)
{
    char *start = *input;
    if (*start == '-') start++;
    if (*start < '0' || *start > '9') return false;
    char *end;
    long v = strtol(*input, &end, 10);
    if (*end != '\n' || v < -180000000 || v > 180000000) return false;
    *value = (int32_t)v;
    *input = end + 1;
    return true;
}

// Wire format: signed decimal microdegrees, one per line, then the UTF-8 label.
static bool receive_location(httpd_req_t *req, location_t *loc)
{
    char body[64], type[32];
    if (!req->content_len || req->content_len >= sizeof(body) ||
        httpd_req_get_hdr_value_str(req, "Content-Type", type, sizeof(type)) != ESP_OK ||
        strcmp(type, "text/plain")) return false;
    size_t used = 0;
    while (used < req->content_len) {
        int n = httpd_req_recv(req, body + used, req->content_len - used);
        if (n <= 0 || !atomic_load(&active) || esp_timer_get_time() >= expires) return false;
        used += n;
    }
    if (memchr(body, 0, used)) return false;
    body[used] = 0;
    char *p = body;
    if (!coordinate(&p, &loc->lat_e6) || !coordinate(&p, &loc->lon_e6) ||
        strlen(p) >= sizeof(loc->name)) return false;
    strcpy(loc->name, p);
    return valid_location(loc);
}

static esp_err_t save_location(const location_t *loc)
{
    if (!valid_location(loc)) return ESP_ERR_INVALID_ARG;
    nvs_handle_t handle;
    esp_err_t err = nvs_open("weather", NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    err = nvs_set_blob(handle, "location", loc, sizeof(*loc));
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    if (err != ESP_OK) return err;

    portENTER_CRITICAL(&cache_lock);
    cached = *loc;
    available = true;
    revision++;
    portEXIT_CRITICAL(&cache_lock);
    return ESP_OK;
}

esp_err_t location_save(const location_t *loc)
{
    pthread_mutex_lock(&lifecycle);
    esp_err_t err = server ? ESP_ERR_INVALID_STATE : save_location(loc);
    pthread_mutex_unlock(&lifecycle);
    return err;
}

static esp_err_t handle_request(httpd_req_t *req)
{
    if (!atomic_load(&active) || esp_timer_get_time() >= expires || strcmp(req->uri, path)) {
        return httpd_resp_send_404(req);
    }
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Referrer-Policy", "no-referrer");
    httpd_resp_set_hdr(req, "X-Frame-Options", "DENY");
    if (req->method == HTTP_GET) {
        httpd_resp_set_type(req, "text/html; charset=utf-8");
        return httpd_resp_send(req, page, sizeof(page) - 1);
    }

    location_t loc = {0};
    if (!receive_location(req, &loc)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid location");
    }
    if (esp_timer_get_time() >= expires || !atomic_load(&active)) return httpd_resp_send_404(req);
    if (save_location(&loc) != ESP_OK) return httpd_resp_send_500(req);

    // esp_http_server dispatches these synchronous handlers serially.
    atomic_store(&active, false);
    return httpd_resp_sendstr(req, "Saved");
}

static bool stop_locked(void)
{
    atomic_store(&active, false);
    if (server && httpd_stop(server) != ESP_OK) return false;
    server = NULL;
    return true;
}

void location_stop(void)
{
    pthread_mutex_lock(&lifecycle);
    stop_locked();
    pthread_mutex_unlock(&lifecycle);
}

esp_err_t location_setup(char *url, size_t size)
{
    if (!url || !size) return ESP_ERR_INVALID_ARG;
    pthread_mutex_lock(&lifecycle);
    esp_err_t err = ESP_FAIL;
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip;
    if (!stop_locked()) goto done;
    err = ESP_ERR_WIFI_NOT_CONNECT;
    if (!sta || !esp_netif_is_netif_up(sta) ||
        esp_netif_get_ip_info(sta, &ip) != ESP_OK || !ip.ip.addr) goto done;

    uint8_t token[16];
    esp_fill_random(token, sizeof(token));
    path[0] = '/';
    for (size_t i = 0; i < sizeof(token); i++) {
        snprintf(path + 1 + 2 * i, 3, "%02x", token[i]);
    }
    int len = snprintf(url, size, "http://" IPSTR "%s", IP2STR(&ip.ip), path);
    err = ESP_ERR_INVALID_SIZE;
    if (len < 0 || (size_t)len >= size) goto done;

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 6144;
    config.max_open_sockets = 3;
    config.lru_purge_enable = true;
    config.recv_wait_timeout = 3;
    config.send_wait_timeout = 3;
    err = httpd_start(&server, &config);
    if (err != ESP_OK) {
        server = NULL;
        goto done;
    }
    httpd_uri_t route = {.uri = path, .method = HTTP_GET, .handler = handle_request};
    err = httpd_register_uri_handler(server, &route);
    if (err == ESP_OK) {
        route.method = HTTP_POST;
        err = httpd_register_uri_handler(server, &route);
    }
    if (err == ESP_OK) {
        expires = esp_timer_get_time() + 300000000LL;
        atomic_store(&active, true);
        ESP_LOGI("weather", "Location setup ready");
    } else {
        stop_locked();
    }
done:
    if (err != ESP_OK) {
        url[0] = 0;
        ESP_LOGW("weather", "Setup failed: %s, largest internal block: %u", esp_err_to_name(err),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    }
    pthread_mutex_unlock(&lifecycle);
    return err;
}
