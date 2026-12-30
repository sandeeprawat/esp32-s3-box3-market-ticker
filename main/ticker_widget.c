#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bsp/esp-bsp.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "market.h"
#include "widget.h"

#define MAX_RESPONSE (96 * 1024)
#define COLOR_UP 0x2ED47A
#define COLOR_DOWN 0xFF5C5C
#define COLOR_FLAT 0xBCCDE8

typedef struct {
    lv_obj_t *panel;
    lv_obj_t *price;
    lv_obj_t *change;
    lv_obj_t *caption;
    lv_obj_t *chart;
    lv_chart_series_t *series;
    bool has_data;
} ticker_t;

typedef struct {
    char *body;
    size_t length;
    bool overflow;
} response_t;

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

static void ticker_create(widget_t *widget, lv_obj_t *panel)
{
    const market_t *market = widget->config;
    ticker_t *t = calloc(1, sizeof(*t));
    widget->state = t;
    t->panel = panel;
    lv_obj_set_style_border_side(panel, LV_BORDER_SIDE_LEFT, 0);
    lv_obj_set_style_border_width(panel, 4, 0);
    lv_obj_set_style_border_color(panel, lv_color_hex(COLOR_FLAT), 0);

    lv_obj_t *title = lv_label_create(panel);
    lv_label_set_text(title, market->name);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_20, 0);
    lv_obj_set_pos(title, 10, 8);

    t->price = lv_label_create(panel);
    lv_label_set_text(t->price, "--");
    lv_obj_set_style_text_font(t->price, &lv_font_montserrat_28, 0);
    lv_obj_align(t->price, LV_ALIGN_TOP_RIGHT, -10, 3);

    t->change = lv_label_create(panel);
    lv_label_set_text(t->change, "");
    lv_obj_set_style_text_color(t->change, lv_color_hex(COLOR_FLAT), 0);
    lv_obj_align(t->change, LV_ALIGN_TOP_RIGHT, -10, 35);

    t->caption = lv_label_create(panel);
    lv_label_set_text(t->caption, "Waiting for Wi-Fi");
    lv_obj_set_style_text_font(t->caption, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(t->caption, lv_color_hex(0xBCCDE8), 0);
    lv_obj_set_width(t->caption, 290);
    lv_label_set_long_mode(t->caption, LV_LABEL_LONG_DOT);
    lv_obj_set_pos(t->caption, 10, 54);

    t->chart = lv_chart_create(panel);
    lv_obj_set_pos(t->chart, 10, 72);
    lv_obj_set_size(t->chart, 290, 32);
    lv_obj_remove_flag(t->chart, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(t->chart, lv_color_hex(0x101727), 0);
    lv_obj_set_style_border_width(t->chart, 0, 0);
    lv_obj_set_style_pad_all(t->chart, 2, 0);
    lv_obj_set_style_size(t->chart, 0, 0, LV_PART_INDICATOR);
    lv_obj_set_style_line_width(t->chart, 2, LV_PART_ITEMS);
    lv_obj_set_style_line_color(t->chart, lv_color_hex(0x293853), LV_PART_MAIN);
    lv_chart_set_div_line_count(t->chart, 2, 0);
    t->series = lv_chart_add_series(t->chart, lv_color_hex(COLOR_FLAT), LV_CHART_AXIS_PRIMARY_Y);
}

static void show(ticker_t *t, const series_t *series)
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
    lv_label_set_text(t->price, text);
    lv_obj_set_style_text_color(t->price, lv_color_hex(color), 0);

    char amount[24];
    format_price(delta < 0 ? -delta : delta, amount, sizeof(amount));
    double percent = base ? delta * 100.0 / base : 0;
    snprintf(text, sizeof(text), "%s %s%s (%+.2f%%)",
             delta > 0 ? LV_SYMBOL_UP : delta < 0 ? LV_SYMBOL_DOWN : LV_SYMBOL_MINUS,
             delta < 0 ? "-" : "+", amount, percent);
    lv_label_set_text(t->change, text);
    lv_obj_set_style_text_color(t->change, lv_color_hex(color), 0);
    lv_obj_set_style_border_color(t->panel, lv_color_hex(color), 0);

    snprintf(text, sizeof(text), "%s  %s  %s", series->open_now ? "LIVE (delayed)" : "CLOSED",
             series->date, series->window);
    lv_label_set_text(t->caption, text);

    lv_chart_set_series_color(t->chart, t->series, lv_color_hex(color));
    int32_t padding = (hi - lo) / 10 + 1;
    size_t total = series->total_slots < 2 ? 2 : series->total_slots;
    lv_chart_set_point_count(t->chart, total);
    lv_chart_set_range(t->chart, LV_CHART_AXIS_PRIMARY_Y, lo - padding, hi + padding);
    lv_chart_set_all_value(t->chart, t->series, LV_CHART_POINT_NONE);
    size_t next = 0;
    for (size_t i = 0; i < series->count; ++i) {
        size_t slot = series->slots[i];
        if (slot >= total) break;
        // Carry the last value across missing bars so the line stays continuous.
        for (; i && next < slot; ++next) {
            lv_chart_set_value_by_id(t->chart, t->series, next, series->points[i - 1]);
        }
        lv_chart_set_value_by_id(t->chart, t->series, slot, series->points[i]);
        next = slot + 1;
    }
    lv_chart_refresh(t->chart);
    t->has_data = true;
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

static void url_encode(const char *in, char *out, size_t size)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t pos = 0;
    for (; *in && pos + 4 < size; ++in) {
        unsigned char c = *in;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '.' || c == '_') {
            out[pos++] = c;
        } else {
            out[pos++] = '%';
            out[pos++] = hex[c >> 4];
            out[pos++] = hex[c & 15];
        }
    }
    out[pos] = '\0';
}

static bool fetch(const market_t *market, series_t *series)
{
    response_t response = {.body = heap_caps_malloc(MAX_RESPONSE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)};
    if (!response.body) return false;
    response.body[0] = '\0';
    char symbol[48];
    url_encode(market->symbol, symbol, sizeof(symbol));
    char url[192];
    snprintf(url, sizeof(url), "https://query1.finance.yahoo.com/v8/finance/chart/%s"
             "?interval=%dm&range=5d&includePrePost=false", symbol, market->interval_minutes);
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
    bool ok = false;
    if (client) {
        esp_err_t result = esp_http_client_perform(client);
        int status = esp_http_client_get_status_code(client);
        esp_http_client_cleanup(client);
        ok = result == ESP_OK && status == 200 && !response.overflow &&
             parse_market(market, response.body, series);
        if (!ok) {
            ESP_LOGW("ticker", "%s unavailable (%s, HTTP %d)", market->symbol, esp_err_to_name(result), status);
        }
    }
    free(response.body);
    return ok;
}

static void ticker_refresh(widget_t *widget, bool online, const char *offline_reason)
{
    ticker_t *t = widget->state;
    series_t *series = online ? malloc(sizeof(*series)) : NULL;
    bool ok = series && fetch(widget->config, series);
    bsp_display_lock(0);
    if (ok) {
        show(t, series);
    } else {
        lv_label_set_text(t->caption, t->has_data ? "Stale - update unavailable"
                                                  : online ? "Market data unavailable" : offline_reason);
    }
    bsp_display_unlock();
    free(series);
}

const widget_type_t ticker_widget = {
    .create = ticker_create,
    .refresh = ticker_refresh,
};
