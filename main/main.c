#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bootloader_random.h"
#include "bsp/esp-bsp.h"
#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "market.h"
#include "location.h"
#include "weather.h"
#include "widgets.h"
#include "voice/voice.h"
#include "nvs_flash.h"
#include "protocomm_ble.h"
#include "protocomm_security.h"
#include "wifi_provisioning/manager.h"
#include "wifi_provisioning/scheme_ble.h"

#define MAX_RESPONSE (96 * 1024)
#define NETWORK_READY BIT0
#define PROVISIONING BIT1
#define TIME_READY BIT2

typedef struct {
    lv_obj_t *panel;
    lv_obj_t *price;
    lv_obj_t *change;
    lv_obj_t *caption;
    lv_obj_t *chart;
    lv_chart_series_t *series;
    bool has_data;
} market_panel_t;

typedef struct {
    char *body;
    size_t length;
    bool overflow;
} response_t;

static EventGroupHandle_t network;
static market_panel_t panels[2];
static char setup_code[17];

#define COLOR_UP 0x2ED47A
#define COLOR_DOWN 0xFF5C5C
#define COLOR_FLAT 0xBCCDE8

static void format_price(int32_t cents, char *out, size_t size)
{
    bool negative = cents < 0;
    uint32_t value = negative ? -(int64_t)cents : cents;
    char digits[16];
    snprintf(digits, sizeof(digits), "%lu", (unsigned long)(value / 100));
    char grouped[24];
    size_t len = strlen(digits);
    size_t pos = 0;
    for (size_t i = 0; i < len; ++i) {
        if (i && (len - i) % 3 == 0) grouped[pos++] = ',';
        grouped[pos++] = digits[i];
    }
    grouped[pos] = '\0';
    snprintf(out, size, "%s%s.%02lu", negative ? "-" : "", grouped, (unsigned long)(value % 100));
}

static market_panel_t create_panel(lv_obj_t *parent, int y, const char *name)
{
    lv_obj_t *panel = lv_obj_create(parent);
    lv_obj_set_pos(panel, 6, y);
    lv_obj_set_size(panel, 308, 94);
    lv_obj_remove_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(panel, lv_color_hex(0x162137), 0);
    lv_obj_set_style_border_side(panel, LV_BORDER_SIDE_LEFT, 0);
    lv_obj_set_style_border_width(panel, 4, 0);
    lv_obj_set_style_border_color(panel, lv_color_hex(COLOR_FLAT), 0);
    lv_obj_set_style_pad_all(panel, 0, 0);
    lv_obj_set_style_radius(panel, 8, 0);
    lv_obj_set_style_text_color(panel, lv_color_hex(0xF5F7FF), 0);

    market_panel_t out = {.panel = panel};
    lv_obj_t *title = lv_label_create(panel);
    lv_label_set_text(title, name);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_20, 0);
    lv_obj_set_pos(title, 10, 8);

    out.price = lv_label_create(panel);
    lv_label_set_text(out.price, "--");
    lv_obj_set_style_text_font(out.price, &lv_font_montserrat_28, 0);
    lv_obj_align(out.price, LV_ALIGN_TOP_RIGHT, -10, 3);

    out.change = lv_label_create(panel);
    lv_label_set_text(out.change, "");
    lv_obj_set_style_text_color(out.change, lv_color_hex(COLOR_FLAT), 0);
    lv_obj_align(out.change, LV_ALIGN_TOP_RIGHT, -10, 35);

    out.caption = lv_label_create(panel);
    lv_label_set_text(out.caption, "Waiting for Wi-Fi");
    lv_obj_set_style_text_font(out.caption, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(out.caption, lv_color_hex(0xBCCDE8), 0);
    lv_obj_set_width(out.caption, 290);
    lv_label_set_long_mode(out.caption, LV_LABEL_LONG_DOT);
    lv_obj_set_pos(out.caption, 10, 50);

    out.chart = lv_chart_create(panel);
    lv_obj_set_pos(out.chart, 10, 66);
    lv_obj_set_size(out.chart, 290, 25);
    lv_obj_set_style_bg_color(out.chart, lv_color_hex(0x101727), 0);
    lv_obj_set_style_border_width(out.chart, 0, 0);
    lv_obj_set_style_pad_all(out.chart, 2, 0);
    lv_obj_set_style_size(out.chart, 0, 0, LV_PART_INDICATOR);
    lv_obj_set_style_line_width(out.chart, 2, LV_PART_ITEMS);
    lv_obj_set_style_line_color(out.chart, lv_color_hex(0x293853), LV_PART_MAIN);
    lv_chart_set_div_line_count(out.chart, 2, 0);
    out.series = lv_chart_add_series(out.chart, lv_color_hex(COLOR_FLAT), LV_CHART_AXIS_PRIMARY_Y);
    return out;
}

static void update_panel(market_panel_t *panel, const series_t *series)
{
    int32_t lo = INT32_MAX;
    int32_t hi = INT32_MIN;
    for (size_t i = 0; i < series->count; ++i) {
        int32_t value = series->points[i];
        if (value < lo) lo = value;
        if (value > hi) hi = value;
    }
    int32_t last = series->points[series->count - 1];
    int32_t base = series->has_prev ? series->prev_close : series->points[0];
    int32_t delta = last - base;
    uint32_t color = delta > 0 ? COLOR_UP : delta < 0 ? COLOR_DOWN : COLOR_FLAT;

    char text[96];
    format_price(last, text, sizeof(text));
    lv_label_set_text(panel->price, text);
    lv_obj_set_style_text_color(panel->price, lv_color_hex(color), 0);

    char amount[24];
    format_price(delta < 0 ? -delta : delta, amount, sizeof(amount));
    double percent = base ? delta * 100.0 / base : 0;
    snprintf(text, sizeof(text), "%s %s%s (%+.2f%%)",
             delta > 0 ? LV_SYMBOL_UP : delta < 0 ? LV_SYMBOL_DOWN : LV_SYMBOL_MINUS,
             delta < 0 ? "-" : "+", amount, percent);
    lv_label_set_text(panel->change, text);
    lv_obj_set_style_text_color(panel->change, lv_color_hex(color), 0);
    lv_obj_set_style_border_color(panel->panel, lv_color_hex(color), 0);

    snprintf(text, sizeof(text), "%s  %s  %s", series->open_now ? "LIVE (delayed)" : "CLOSED",
             series->date, series->window);
    lv_label_set_text(panel->caption, text);

    lv_chart_set_series_color(panel->chart, panel->series, lv_color_hex(color));
    int32_t padding = (hi - lo) / 10 + 1;
    size_t total = series->total_slots < 2 ? 2 : series->total_slots;
    lv_chart_set_point_count(panel->chart, total);
    lv_chart_set_range(panel->chart, LV_CHART_AXIS_PRIMARY_Y, lo - padding, hi + padding);
    lv_chart_set_all_value(panel->chart, panel->series, LV_CHART_POINT_NONE);
    size_t next = 0;
    for (size_t i = 0; i < series->count; ++i) {
        size_t slot = series->slots[i];
        if (slot >= total) break;
        // Carry the last value across missing bars so the line stays continuous.
        for (; i && next < slot; ++next) {
            lv_chart_set_value_by_id(panel->chart, panel->series, next, series->points[i - 1]);
        }
        lv_chart_set_value_by_id(panel->chart, panel->series, slot, series->points[i]);
        next = slot + 1;
    }
    lv_chart_refresh(panel->chart);
    panel->has_data = true;
}

static esp_err_t http_event(esp_http_client_event_t *event)
{
    if (event->event_id == HTTP_EVENT_ON_DATA) {
        response_t *out = event->user_data;
        if ((size_t)event->data_len >= MAX_RESPONSE - out->length) {
            out->overflow = true;
            return ESP_FAIL;
        }
        memcpy(out->body + out->length, event->data, event->data_len);
        out->length += event->data_len;
        out->body[out->length] = '\0';
    }
    return ESP_OK;
}

char *widget_fetch(const char *url)
{
    response_t response = {.body = heap_caps_malloc(MAX_RESPONSE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)};
    if (!response.body) return NULL;
    response.body[0] = '\0';
    esp_http_client_config_t config = {
        .url = url,
        .event_handler = http_event,
        .user_data = &response,
        .timeout_ms = 15000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .user_agent = "Box3MarketDemo/1.0",
        .disable_auto_redirect = true,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client) {
        esp_err_t result = esp_http_client_perform(client);
        int status = esp_http_client_get_status_code(client);
        esp_http_client_cleanup(client);
        if (result == ESP_OK && status == 200 && !response.overflow) return response.body;
        ESP_LOGW("widget", "Update unavailable (%s, HTTP %d)", esp_err_to_name(result), status);
    }
    free(response.body);
    return NULL;
}

static bool fetch_market(const market_t *market, series_t *series)
{
    char url[160];
    snprintf(url, sizeof(url), "https://query1.finance.yahoo.com/v8/finance/chart/%s"
             "?interval=5m&range=5d&includePrePost=false", market->encoded_symbol);
    char *body = widget_fetch(url);
    bool ok = body && parse_market(market, body, series);
    free(body);
    return ok;
}

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (!(xEventGroupGetBits(network) & PROVISIONING)) esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(network, NETWORK_READY);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(network, NETWORK_READY);
    }
}

static esp_err_t save_pairing_state(uint8_t paired)
{
    nvs_handle_t handle;
    esp_err_t result = nvs_open("market_demo", NVS_READWRITE, &handle);
    if (result != ESP_OK) return result;
    result = nvs_set_u8(handle, "paired", paired);
    if (result == ESP_OK) result = nvs_commit(handle);
    nvs_close(handle);
    return result;
}

static bool has_pairing_state(void)
{
    nvs_handle_t handle;
    if (nvs_open("market_demo", NVS_READONLY, &handle) != ESP_OK) return false;
    uint8_t paired = 0;
    nvs_get_u8(handle, "paired", &paired);
    nvs_close(handle);
    return paired == 1;
}

static void reset_wifi(lv_event_t *event)
{
    if (save_pairing_state(0) == ESP_OK) esp_restart();
    lv_label_set_text(lv_event_get_target(event), "Could not reset Wi-Fi");
}

static void provisioning_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == PROTOCOMM_TRANSPORT_BLE_EVENT) {
        ESP_LOGI("setup", "BLE %s", id == PROTOCOMM_TRANSPORT_BLE_CONNECTED ? "connected" : "disconnected");
        return;
    }
    if (base == PROTOCOMM_SECURITY_SESSION_EVENT) {
        if (id == PROTOCOMM_SECURITY_SESSION_SETUP_OK) {
            ESP_LOGI("setup", "Secure session established");
        } else if (id == PROTOCOMM_SECURITY_SESSION_CREDENTIALS_MISMATCH) {
            ESP_LOGE("setup", "Setup code mismatch");
        } else {
            ESP_LOGE("setup", "Secure session failed (event %ld)", (long)id);
        }
        return;
    }
    switch (id) {
    case WIFI_PROV_START:
        ESP_LOGI("setup", "Provisioning started");
        break;
    case WIFI_PROV_CRED_RECV:
        ESP_LOGI("setup", "Wi-Fi credentials received");
        break;
    case WIFI_PROV_CRED_SUCCESS:
        ESP_LOGI("setup", "Wi-Fi connected; saving pairing");
        ESP_ERROR_CHECK_WITHOUT_ABORT(save_pairing_state(1));
        break;
    case WIFI_PROV_CRED_FAIL: {
        wifi_prov_sta_fail_reason_t *reason = data;
        ESP_LOGE("setup", "Wi-Fi connection failed: %s",
                 *reason == WIFI_PROV_STA_AUTH_ERROR ? "wrong password" : "network not found");
        ESP_ERROR_CHECK_WITHOUT_ABORT(wifi_prov_mgr_reset_sm_state_on_failure());
        break;
    }
    case WIFI_PROV_END:
        ESP_LOGI("setup", "Provisioning ended");
        break;
    default:
        break;
    }
}

static lv_obj_t *show_pairing_screen(const char *service_name)
{
    bsp_display_lock(0);
    lv_obj_t *screen = lv_obj_create(NULL);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(screen, lv_color_hex(0xFFFFFF), 0);
    lv_obj_t *title = lv_label_create(screen);
    lv_label_set_text(title, "Set up Wi-Fi with ESP BLE Provisioning");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 10);
    lv_obj_t *qr = lv_qrcode_create(screen);
    lv_qrcode_set_size(qr, 150);
    lv_obj_set_style_border_color(qr, lv_color_white(), 0);
    lv_obj_set_style_border_width(qr, 8, 0);
    char payload[128];
    snprintf(payload, sizeof(payload),
             "{\"ver\":\"v1\",\"name\":\"%s\",\"pop\":\"%s\",\"transport\":\"ble\"}",
             service_name, setup_code);
    lv_qrcode_update(qr, payload, strlen(payload));
    lv_obj_align(qr, LV_ALIGN_TOP_MID, 0, 33);
    lv_obj_t *details = lv_label_create(screen);
    lv_label_set_text_fmt(details, "%s\nSetup code: %s", service_name, setup_code);
    lv_obj_set_style_text_align(details, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(details, LV_ALIGN_BOTTOM_MID, 0, -6);
    lv_screen_load(screen);
    bsp_display_unlock();
    return screen;
}

static void create_markets(lv_obj_t *page)
{
    panels[0] = create_panel(page, 1, "NASDAQ-100");
    panels[1] = create_panel(page, 97, "NIFTY 50");
}

static struct {
    const char *title;
    void (*create)(lv_obj_t *);
    lv_obj_t *page, *tab;
} widgets[] = {
    {.title = "Markets", .create = create_markets},
    {.title = "Weather", .create = weather_create},
};
enum { WIDGET_COUNT = sizeof(widgets) / sizeof(widgets[0]) };

static void select_widget(lv_event_t *event)
{
    for (int i = 0; i < WIDGET_COUNT; ++i) {
        bool active = event == NULL ? i == 0 : lv_event_get_target(event) == widgets[i].tab;
        lv_obj_set_flag(widgets[i].page, LV_OBJ_FLAG_HIDDEN, !active);
        lv_obj_set_style_text_color(widgets[i].tab, lv_color_hex(active ? 0x62DBFF : COLOR_FLAT), 0);
    }
}

#ifdef CONFIG_VOICE_ENABLED
static lv_obj_t *signin;
static bool signin_minimized;

static void toggle_signin(lv_event_t *event)
{
    signin_minimized = lv_event_get_target(event) == signin;
    if (signin) lv_obj_set_hidden(signin, signin_minimized);
}

static void show_signin(lv_obj_t *screen, const char *code)
{
    // Encode only the public verification page, never the relay's device code.
    static const char url[] = "https://www.google.com/device";
    signin = lv_obj_create(screen);
    lv_obj_remove_style_all(signin);
    lv_obj_set_size(signin, 320, 240);
    lv_obj_set_style_bg_opa(signin, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(signin, lv_color_white(), 0);
    lv_obj_set_style_text_color(signin, lv_color_black(), 0);
    lv_obj_set_scrollable(signin, false);
    lv_obj_add_event_cb(signin, toggle_signin, LV_EVENT_CLICKED, NULL);

    lv_obj_t *title = lv_label_create(signin);
    lv_label_set_text(title, "Sign in to Voice AI");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_20, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 10);
    lv_obj_t *qr = lv_qrcode_create(signin);
    lv_qrcode_set_size(qr, 125);
    lv_obj_set_clickable(qr, false);
    lv_obj_align(qr, LV_ALIGN_LEFT_MID, 20, 0);
    bool rendered = lv_qrcode_update(qr, url, sizeof(url) - 1) == LV_RESULT_OK;
    lv_obj_set_hidden(qr, !rendered);

    lv_obj_t *help = lv_label_create(signin);
    lv_label_set_text(help, rendered ? "Scan or open\ngoogle.com/device\nthen enter:" :
                                       "Open\ngoogle.com/device\nthen enter:");
    lv_obj_set_style_text_align(help, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(help, LV_ALIGN_CENTER, rendered ? 79 : 0, -27);
    lv_obj_t *pin = lv_label_create(signin);
    lv_obj_set_width(pin, 148);
    lv_obj_set_style_text_align(pin, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(pin, &lv_font_montserrat_20, 0);
    lv_label_set_text(pin, code);
    lv_obj_align(pin, LV_ALIGN_CENTER, rendered ? 79 : 0, 32);
    lv_obj_t *hint = lv_label_create(signin);
    lv_label_set_text(hint, "Tap to return to widgets");
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -12);
    lv_obj_set_hidden(signin, signin_minimized);
}

static void refresh_voice(lv_timer_t *timer)
{
    static char last_code[VOICE_CODE_SIZE];
    lv_obj_t *label = lv_timer_get_user_data(timer);
    voice_status_t status;
    voice_status(&status);
    if (status.text[0] && strcmp(status.text, lv_label_get_text(label)))
        lv_label_set_text(label, status.text);
    if (!strcmp(last_code, status.user_code)) return;
    if (signin) lv_obj_delete(signin);
    signin = NULL;
    strlcpy(last_code, status.user_code, sizeof(last_code));
    lv_obj_set_clickable(label, last_code[0] != 0);
    if (last_code[0]) show_signin(lv_obj_get_parent(label), last_code);
}
#endif

static void show_widgets(void)
{
    bsp_display_lock(0);
    lv_obj_t *screen = lv_screen_active();
    lv_obj_set_style_bg_color(screen, lv_color_hex(0x0B101D), 0);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_text_color(screen, lv_color_hex(COLOR_FLAT), 0);
    int width = 212 / WIDGET_COUNT;
    for (int i = 0; i < WIDGET_COUNT; ++i) {
        lv_obj_t *page = widgets[i].page = lv_obj_create(screen);
        lv_obj_remove_style_all(page);
        lv_obj_remove_flag(page, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(page, 320, 192);
        widgets[i].create(page);
        lv_obj_t *tab = widgets[i].tab = lv_label_create(screen);
        lv_label_set_text(tab, widgets[i].title);
        lv_obj_set_width(tab, width);
        lv_obj_set_style_text_align(tab, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_pad_ver(tab, 7, 0);
        lv_obj_align(tab, LV_ALIGN_BOTTOM_LEFT, width * i, 0);
        lv_obj_add_flag(tab, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(tab, select_widget, LV_EVENT_CLICKED, NULL);
    }
    select_widget(NULL);
    lv_obj_t *status = lv_label_create(screen);
    lv_obj_set_style_text_font(status, &lv_font_montserrat_12, 0);
    lv_obj_align(status, LV_ALIGN_TOP_MID, 0, 194);
#ifdef CONFIG_VOICE_ENABLED
    lv_label_set_text(status, "Voice: waiting for network");
    lv_obj_set_ext_click_area(status, 3);
    lv_obj_add_event_cb(status, toggle_signin, LV_EVENT_CLICKED, NULL);
    lv_timer_create(refresh_voice, 150, status);
#else
    lv_label_set_text(status, "Tap a widget below");
#endif
    lv_obj_t *setup = lv_label_create(screen);
    lv_label_set_text(setup, "Hold: Wi-Fi");
    lv_obj_set_style_text_font(setup, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(setup, lv_color_hex(0x6F7F9C), 0);
    lv_obj_set_style_pad_hor(setup, 12, 0);
    lv_obj_set_style_pad_ver(setup, 8, 0);
    lv_obj_align(setup, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
    lv_obj_add_flag(setup, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(setup, reset_wifi, LV_EVENT_LONG_PRESSED, NULL);
    bsp_display_unlock();
}

bool widget_has_ip(void)
{
    return network && (xEventGroupGetBits(network) & NETWORK_READY);
}

bool widget_online(void)
{
    return network && (xEventGroupGetBits(network) & (NETWORK_READY | TIME_READY)) ==
                      (NETWORK_READY | TIME_READY);
}

static void market_task(void *arg)
{
    bool clock_started = false;
    bool clock_valid = false;
    for (;;) {
        bool online = (xEventGroupWaitBits(network, NETWORK_READY, pdFALSE, pdTRUE,
                                          pdMS_TO_TICKS(7000)) & NETWORK_READY) != 0;
        if (online && !clock_started) {
            clock_started = esp_netif_sntp_start() == ESP_OK;
        }
        if (online && clock_started && !clock_valid) {
            clock_valid = esp_netif_sntp_sync_wait(pdMS_TO_TICKS(7000)) == ESP_OK;
            if (clock_valid) {
                xEventGroupSetBits(network, TIME_READY);
#ifdef CONFIG_VOICE_ENABLED
                esp_wifi_set_ps(WIFI_PS_NONE);
                voice_start();
#endif
            }
        }
        for (int i = 0; i < 2; ++i) {
            series_t series;
            bool ok = online && clock_valid && fetch_market(&markets[i], &series);
            bsp_display_lock(0);
            if (ok) {
                update_panel(&panels[i], &series);
            } else {
                lv_label_set_text(panels[i].caption, panels[i].has_data ? "Stale - update unavailable"
                    : !online ? "Waiting for Wi-Fi" : !clock_valid ? "Waiting for network time" : "Market data unavailable");
            }
            bsp_display_unlock();
        }
        if (!online) esp_wifi_connect();
        for (int i = 0; i < (online && clock_valid ? 60 : 1); ++i) {
            vTaskDelay(pdMS_TO_TICKS(2000));
            if (!widget_online()) break;
        }
    }
}

void app_main(void)
{
    uint32_t secret[2];
    bootloader_random_enable();
    esp_fill_random(secret, sizeof(secret));
    bootloader_random_disable();
    snprintf(setup_code, sizeof(setup_code), "%08lx%08lx",
             (unsigned long)secret[0], (unsigned long)secret[1]);

    // A 100-row DMA buffer consumes 64 KB of internal RAM needed by network tasks.
    const bsp_display_cfg_t display = {
        .lvgl_port_cfg = ESP_LVGL_PORT_INIT_CONFIG(),
        .buffer_size = BSP_LCD_H_RES * 20,
        .flags.buff_dma = true,
    };
    if (bsp_display_start_with_config(&display) == NULL) return;
    bsp_display_backlight_on();

    esp_err_t nvs = nvs_flash_init();
    if (nvs != ESP_OK) {
        show_widgets();
        bsp_display_lock(0);
        for (int i = 0; i < 2; ++i) lv_label_set_text(panels[i].caption, "Cannot initialize Wi-Fi storage");
        bsp_display_unlock();
        return;
    }
    location_load();
    network = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_FLASH));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    wifi_prov_mgr_config_t provisioning = {
        .scheme = wifi_prov_scheme_ble,
        .scheme_event_handler = WIFI_PROV_SCHEME_BLE_EVENT_HANDLER_FREE_BTDM,
        .wifi_prov_conn_cfg = {.wifi_conn_attempts = 3},
    };
    ESP_ERROR_CHECK(wifi_prov_mgr_init(provisioning));
    bool provisioned = false;
    ESP_ERROR_CHECK(wifi_prov_mgr_is_provisioned(&provisioned));
    if (!provisioned || !has_pairing_state()) {
        xEventGroupSetBits(network, PROVISIONING);
        if (provisioned) ESP_ERROR_CHECK(wifi_prov_mgr_reset_provisioning());
        ESP_ERROR_CHECK(esp_event_handler_register(WIFI_PROV_EVENT, ESP_EVENT_ANY_ID, provisioning_event, NULL));
        ESP_ERROR_CHECK(esp_event_handler_register(PROTOCOMM_TRANSPORT_BLE_EVENT, ESP_EVENT_ANY_ID, provisioning_event, NULL));
        ESP_ERROR_CHECK(esp_event_handler_register(PROTOCOMM_SECURITY_SESSION_EVENT, ESP_EVENT_ANY_ID, provisioning_event, NULL));
        uint8_t mac[6];
        ESP_ERROR_CHECK(esp_wifi_get_mac(WIFI_IF_STA, mac));
        char service_name[12];
        snprintf(service_name, sizeof(service_name), "PROV_%02X%02X%02X", mac[3], mac[4], mac[5]);
        ESP_ERROR_CHECK(wifi_prov_mgr_start_provisioning(WIFI_PROV_SECURITY_1, setup_code, service_name, NULL));
        lv_obj_t *prior = lv_screen_active();
        lv_obj_t *pairing_screen = show_pairing_screen(service_name);
        wifi_prov_mgr_wait();
        wifi_prov_mgr_deinit();
        xEventGroupClearBits(network, PROVISIONING);
        bsp_display_lock(0);
        lv_screen_load(prior);
        lv_obj_delete(pairing_screen);
        bsp_display_unlock();
    } else {
        wifi_prov_mgr_deinit();
        ESP_ERROR_CHECK(esp_wifi_start());
    }
    memset(setup_code, 0, sizeof(setup_code));
    show_widgets();
    weather_start();

    esp_sntp_config_t time_config = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    time_config.start = false;
    ESP_ERROR_CHECK(esp_netif_sntp_init(&time_config));
    if (xTaskCreate(market_task, "market", 12288, NULL, 5, NULL) != pdPASS) {
        bsp_display_lock(0);
        for (int i = 0; i < 2; ++i) {
            lv_label_set_text(panels[i].caption, "Cannot start data task");
        }
        bsp_display_unlock();
    }
}
