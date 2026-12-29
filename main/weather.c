#include "weather.h"
#include "weather_icon.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bsp/esp-bsp.h"
#include "aht30.h"
#include "cJSON.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "location.h"
#include "widgets.h"

static lv_obj_t *page, *place, *temperature, *details, *source, *overlay, *indoor;
static lv_obj_t *symbol, *description;
static weather_icon_t current;
static TaskHandle_t setup_task, weather_task;
static bool closing;
static bool process_city(void);

static bool forecast(const location_t *loc, char *summary, size_t size, char *info, size_t len,
                     weather_icon_t *icon)
{
    char url[256];
    snprintf(url, sizeof(url), "https://api.open-meteo.com/v1/forecast?latitude=%.6f&longitude=%.6f"
             "&current=temperature_2m,relative_humidity_2m,weather_code,wind_speed_10m,is_day",
             loc->lat_e6 / 1e6, loc->lon_e6 / 1e6);
    char *body = widget_fetch(url);
    if (!body) return false;
    cJSON *root = cJSON_ParseWithOpts(body, NULL, true);
    free(body);
    const cJSON *now = cJSON_GetObjectItemCaseSensitive(root, "current");
    double temp = cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(now, "temperature_2m"));
    double rh = cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(now, "relative_humidity_2m"));
    double wind = cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(now, "wind_speed_10m"));
    double code = cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(now, "weather_code"));
    bool ok = temp >= -100 && temp <= 80 && rh >= 0 && rh <= 100 && wind >= 0 && wind <= 600 &&
              code >= 0 && code <= 99 && code == floor(code);
    if (ok) {
        icon->code = (int)code;
        icon->night = cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(now, "is_day")) == 0;
        snprintf(summary, size, "%.1f \xC2\xB0" "C", temp);
        snprintf(info, len, "Humidity %.0f%%    Wind %.0f km/h", rh, wind);
    }
    cJSON_Delete(root);
    return ok;
}

static void update_indoor(void)
{
    // The BSP initializes the dock on the other I2C controller, not the touch bus.
    static aht30_handle_t sensor;
    i2c_master_bus_handle_t dock;
    char text[64] = "Indoor: no sensor dock";
    if (!sensor && i2c_master_get_bus_handle(1 - BSP_I2C_NUM, &dock) == ESP_OK &&
        i2c_master_probe(dock, AHT30_I2C_ADDRESS, 50) == ESP_OK &&
        aht30_create(dock, AHT30_I2C_ADDRESS, &sensor) == ESP_OK) {
        ESP_LOGI("weather", "AHT30 sensor dock detected");
    }
    if (sensor) {
        float temp, humidity;
        if (aht30_get_temperature_humidity_value(sensor, &temp, &humidity) == ESP_OK &&
            temp >= -50 && temp <= 150 && humidity >= 0 && humidity <= 100) {
            snprintf(text, sizeof(text), "Indoor  %.1f \xC2\xB0" "C    RH %.0f%%", temp, humidity);
        } else {
            aht30_delete(sensor);
            sensor = NULL;
            strlcpy(text, "Indoor: sensor unavailable", sizeof(text));
        }
    }
    bsp_display_lock(0);
    if (strcmp(text, lv_label_get_text(indoor))) lv_label_set_text(indoor, text);
    bsp_display_unlock();
}

static void weather_worker(void *arg)
{
    uint32_t seen = UINT32_MAX;
    int64_t next = 0, next_indoor = 0;
    location_t loc;
    bool saved = false, fresh = false;
    for (;;) {
        bool picking = process_city();
        if (esp_timer_get_time() >= next_indoor) {
            update_indoor();
            next_indoor = esp_timer_get_time() + 10000000;
        }
        uint32_t revision = location_revision();
        if (revision != seen) {
            seen = revision;
            saved = location_read(&loc);
            fresh = false;
            next = 0;
            bsp_display_lock(0);
            lv_label_set_text(place, saved && loc.name[0] ? loc.name : "Local weather");
            lv_label_set_text(temperature, "");
            lv_obj_set_hidden(symbol, true);
            lv_label_set_text(description, "");
            lv_label_set_text(details, saved ? "Waiting for network" : "Search for your city");
            lv_label_set_text(source, "Open-Meteo");
            bsp_display_unlock();
        }
        if (!picking && saved && widget_online() && esp_timer_get_time() >= next) {
            char summary[32], info[96];
            weather_icon_t icon;
            bool ok = forecast(&loc, summary, sizeof(summary), info, sizeof(info), &icon);
            next = esp_timer_get_time() + (ok ? 600 : 60) * INT64_C(1000000);
            if (revision != location_revision()) continue;
            bsp_display_lock(0);
            if (ok) {
                current = icon;
                lv_obj_set_hidden(symbol, false);
                lv_obj_invalidate(symbol);
                lv_label_set_text(description, weather_condition(current.code));
                lv_label_set_text(temperature, summary);
                lv_label_set_text(details, info);
                lv_label_set_text(source, "Open-Meteo");
                fresh = true;
            } else if (fresh) {
                lv_label_set_text(source, "Open-Meteo - stale");
            } else {
                lv_label_set_text(details, "Forecast unavailable - retrying");
            }
            bsp_display_unlock();
        } else if (fresh && !widget_online()) {
            bsp_display_lock(0);
            lv_label_set_text(source, "Open-Meteo - offline");
            bsp_display_unlock();
            next = 0;
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
    }
}

static lv_obj_t *label(lv_obj_t *parent, int y, const char *text, const lv_font_t *font)
{
    lv_obj_t *obj = lv_label_create(parent);
    lv_obj_set_style_text_font(obj, font, 0);
    lv_obj_set_style_text_align(obj, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(obj, text);
    lv_obj_align(obj, LV_ALIGN_TOP_MID, 0, y);
    return obj;
}

static lv_obj_t *button(lv_obj_t *parent, int x, int y, int w, int h, const char *text,
                        lv_event_cb_t cb, void *data)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_pos(btn, x, y);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_t *caption = label(btn, 0, text, &lv_font_montserrat_18);
    lv_obj_set_width(caption, w - 6);
    lv_label_set_long_mode(caption, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_center(caption);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, data);
    return btn;
}

// Only access picker state under the display lock. Never keep UI pointers across HTTPS.
static struct {
    lv_obj_t *input, *keyboard, *status, *find, *edit, *cancel, *list;
    lv_timer_t *timer;
    enum { CITY_CLOSED, CITY_EDITING, CITY_SEARCHING, CITY_RESULTS, CITY_SELECTED, CITY_SAVING } state;
    uint32_t generation;
    char query[CITY_QUERY_BYTES];
    location_t choices[CITY_MATCHES], selected;
} city;

static void close_city(void)
{
    ++city.generation;
    city.state = CITY_CLOSED;
    lv_timer_delete(city.timer);
    lv_keyboard_set_textarea(city.keyboard, NULL);
    lv_obj_delete(overlay);
    overlay = NULL;
}

static void check_page(lv_timer_t *timer)
{
    if (city.state != CITY_SAVING && lv_obj_has_flag(page, LV_OBJ_FLAG_HIDDEN)) close_city();
}

static void cancel_city(lv_event_t *event)
{
    if (city.state != CITY_SAVING) close_city();
}

static void edit_city(lv_event_t *event)
{
    city.state = CITY_EDITING;
    lv_obj_set_hidden(city.list, true);
    lv_obj_set_hidden(city.edit, true);
    lv_obj_set_hidden(city.find, false);
    lv_obj_set_hidden(city.keyboard, false);
    lv_obj_remove_state(city.input, LV_STATE_DISABLED);
    lv_label_set_text(city.status, "Enter a city name");
}

static void find_city(lv_event_t *event)
{
    if (city.state != CITY_EDITING) return;
    const char *text = lv_textarea_get_text(city.input);
    while (*text == ' ') ++text;
    size_t n = strlen(text);
    while (n && text[n - 1] == ' ') --n;
    if (n < 2 || n >= sizeof(city.query)) {
        lv_label_set_text(city.status, n < 2 ? "Enter at least two letters" : "Shorten the city name");
        return;
    }
    if (!widget_online()) {
        lv_label_set_text(city.status, "Waiting for Wi-Fi and clock - retry");
        return;
    }
    memcpy(city.query, text, n);
    city.query[n] = 0;
    city.state = CITY_SEARCHING;
    lv_obj_add_state(city.input, LV_STATE_DISABLED);
    lv_obj_set_hidden(city.keyboard, true);
    lv_obj_set_hidden(city.find, true);
    lv_label_set_text(city.status, "Searching...");
    xTaskNotifyGive(weather_task);
}

static void choose_city(lv_event_t *event)
{
    if (city.state != CITY_RESULTS || lv_obj_has_flag(page, LV_OBJ_FLAG_HIDDEN)) return;
    city.selected = *(const location_t *)lv_event_get_user_data(event);
    city.state = CITY_SELECTED;
    lv_obj_set_hidden(city.list, true);
    lv_obj_set_hidden(city.edit, true);
    lv_obj_set_hidden(city.cancel, true);
    lv_label_set_text(city.status, "Saving...");
    xTaskNotifyGive(weather_task);
}

static void open_city(lv_event_t *event)
{
    if (setup_task || overlay || !weather_task) return;
    overlay = lv_obj_create(page);
    lv_obj_set_size(overlay, 320, 192);
    lv_obj_set_style_pad_all(overlay, 0, 0);
    lv_obj_set_style_border_width(overlay, 0, 0);
    lv_obj_set_style_radius(overlay, 0, 0);
    lv_obj_set_scrollable(overlay, false);
    city.input = lv_textarea_create(overlay);
    lv_textarea_set_one_line(city.input, true);
    lv_textarea_set_max_length(city.input, 40);
    lv_textarea_set_placeholder_text(city.input, "City");
    lv_obj_set_style_pad_all(city.input, 5, 0);
    lv_obj_set_size(city.input, 176, 34);
    lv_obj_set_pos(city.input, 3, 3);
    city.find = button(overlay, 184, 3, 56, 34, "Find", find_city, NULL);
    city.edit = button(overlay, 184, 3, 56, 34, "Edit", edit_city, NULL);
    city.cancel = button(overlay, 245, 3, 72, 34, "Cancel", cancel_city, NULL);
    city.status = label(overlay, 40, "", LV_FONT_DEFAULT);
    lv_obj_set_style_text_color(city.status, lv_color_black(), 0);
    city.keyboard = lv_keyboard_create(overlay);
    lv_obj_set_size(city.keyboard, 320, 132);
    lv_obj_align(city.keyboard, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_keyboard_set_textarea(city.keyboard, city.input);
    lv_obj_add_event_cb(city.input, find_city, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(city.keyboard, cancel_city, LV_EVENT_CANCEL, NULL);
    city.list = lv_obj_create(overlay);
    lv_obj_remove_style_all(city.list);
    lv_obj_set_scrollable(city.list, false);
    lv_obj_set_size(city.list, 320, 132);
    lv_obj_set_pos(city.list, 0, 60);
    city.timer = lv_timer_create(check_page, 50, NULL);
    edit_city(NULL);
}

static void show_matches(const city_match_t *matches, int count)
{
    lv_obj_clean(city.list);
    for (int i = 0; i < count; ++i) {
        const city_match_t *m = &matches[i];
        city.choices[i] = m->location;
        char text[104];
        snprintf(text, sizeof(text), "%s%s%s%s%s", m->location.name,
                 *m->region ? ", " : "", m->region, *m->country ? ", " : "", m->country);
        button(city.list, 5, 2 + 44 * i, 310, 38, text, choose_city, &city.choices[i]);
    }
    city.state = CITY_RESULTS;
    lv_obj_set_hidden(city.list, false);
    lv_obj_set_hidden(city.edit, false);
    lv_label_set_text(city.status, "Tap a city to save");
}

static bool process_city(void)
{
    bsp_display_lock(0);
    if (city.state != CITY_CLOSED && lv_obj_has_flag(page, LV_OBJ_FLAG_HIDDEN)) close_city();
    if (city.state == CITY_SEARCHING) {
        uint32_t generation = city.generation;
        char query[CITY_QUERY_BYTES];
        strlcpy(query, city.query, sizeof(query));
        bsp_display_unlock();
        city_match_t matches[CITY_MATCHES];
        int count = widget_online() ? location_search(query, matches) : -1;
        bsp_display_lock(0);
        if (generation == city.generation) {
            if (lv_obj_has_flag(page, LV_OBJ_FLAG_HIDDEN)) {
                close_city();
            } else if (count > 0) {
                show_matches(matches, count);
            } else {
                edit_city(NULL);
                lv_label_set_text(city.status, !widget_online() ? "Offline - retry when connected" :
                                  count == 0 ? "No matches - edit and retry" : "Search failed - retry");
            }
        }
    } else if (city.state == CITY_SELECTED) {
        location_t selected = city.selected;
        city.state = CITY_SAVING;
        bsp_display_unlock();
        esp_err_t err = location_save(&selected);
        bsp_display_lock(0);
        if (err == ESP_OK || lv_obj_has_flag(page, LV_OBJ_FLAG_HIDDEN)) {
            close_city();
        } else {
            city.state = CITY_RESULTS;
            lv_obj_set_hidden(city.list, false);
            lv_obj_set_hidden(city.edit, false);
            lv_obj_set_hidden(city.cancel, false);
            lv_label_set_text(city.status, "Save failed - tap to retry");
        }
    }
    bool picking = city.state != CITY_CLOSED;
    bsp_display_unlock();
    return picking;
}

static void cancel_setup(lv_event_t *event)
{
    closing = true;
}

static void setup_worker(void *arg)
{
    char url[128];
    uint32_t start = location_revision();
    esp_err_t result = location_setup(url, sizeof(url));
    bool ready = result == ESP_OK;
    bsp_display_lock(0);
    if (ready && !lv_obj_has_flag(page, LV_OBJ_FLAG_HIDDEN)) {
        overlay = lv_obj_create(page);
        lv_obj_set_size(overlay, 320, 192);
        lv_obj_set_style_pad_all(overlay, 0, 0);
        lv_obj_set_style_bg_color(overlay, lv_color_white(), 0);
        lv_obj_set_style_text_color(overlay, lv_color_black(), 0);
        lv_obj_t *qr = lv_qrcode_create(overlay);
        lv_qrcode_set_size(qr, 148);
        lv_qrcode_update(qr, url, strlen(url));
        lv_obj_align(qr, LV_ALIGN_LEFT_MID, 12, 0);
        lv_obj_t *help = label(overlay, 0, "Scan on the\nsame Wi-Fi\n\nTap to close", LV_FONT_DEFAULT);
        lv_obj_align(help, LV_ALIGN_RIGHT_MID, -20, 0);
        lv_obj_remove_flag(qr, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(overlay, cancel_setup, LV_EVENT_CLICKED, NULL);
    } else if (!ready) {
        lv_label_set_text(source, result == ESP_ERR_WIFI_NOT_CONNECT ? "Waiting for a Wi-Fi address" :
                          result == ESP_ERR_NO_MEM || result == ESP_ERR_HTTPD_TASK ?
                          "Not enough memory for setup" : "Cannot start local setup server");
    }
    bsp_display_unlock();
    for (int i = 0; ready && i < 1500; ++i) {
        vTaskDelay(pdMS_TO_TICKS(200));
        bsp_display_lock(0);
        bool stop = !overlay || closing || lv_obj_has_flag(page, LV_OBJ_FLAG_HIDDEN);
        bsp_display_unlock();
        if (stop || location_revision() != start || !widget_has_ip()) break;
    }
    if (ready) location_stop();
    bsp_display_lock(0);
    if (overlay) lv_obj_delete(overlay);
    overlay = NULL;
    setup_task = NULL;
    bsp_display_unlock();
    vTaskDelete(NULL);
}

static void open_setup(lv_event_t *event)
{
    if (setup_task || overlay) return;
    closing = false;
    if (xTaskCreate(setup_worker, "weather_setup", 5120, NULL, 4, &setup_task) != pdPASS)
        lv_label_set_text(source, "Cannot start setup");
}

void weather_create(lv_obj_t *parent)
{
    page = parent;
    place = label(page, 0, "Local weather", &lv_font_montserrat_20);
    lv_obj_set_width(place, 166);
    lv_obj_align(place, LV_ALIGN_TOP_LEFT, 8, 0);
    lv_obj_set_style_text_align(place, LV_TEXT_ALIGN_LEFT, 0);
    lv_label_set_long_mode(place, LV_LABEL_LONG_DOT);
    source = label(page, 0, "Open-Meteo", &lv_font_montserrat_12);
    lv_obj_set_width(source, 134);
    lv_obj_align(source, LV_ALIGN_TOP_RIGHT, -8, 6);
    lv_obj_set_style_text_align(source, LV_TEXT_ALIGN_RIGHT, 0);
    lv_label_set_long_mode(source, LV_LABEL_LONG_SCROLL_CIRCULAR);
    symbol = weather_icon_create(page, &current);
    lv_obj_set_pos(symbol, 26, 25);
    lv_obj_set_hidden(symbol, true);
    temperature = label(page, 0, "", &lv_font_montserrat_36);
    lv_obj_align(temperature, LV_ALIGN_TOP_MID, 44, 23);
    lv_obj_set_style_text_color(temperature, lv_color_hex(0x62DBFF), 0);
    description = label(page, 0, "", &lv_font_montserrat_20);
    lv_obj_align(description, LV_ALIGN_TOP_MID, 44, 66);
    details = label(page, 95, "", &lv_font_montserrat_18);
    indoor = label(page, 121, "Indoor: checking dock", &lv_font_montserrat_20);
    lv_obj_set_style_text_color(indoor, lv_color_hex(0x62DBFF), 0);
    button(page, 8, 154, 182, 34, "Search city", open_city, NULL);
    button(page, 198, 154, 114, 34, "Phone QR", open_setup, NULL);
}

void weather_start(void)
{
    if (xTaskCreate(weather_worker, "weather", 9216, NULL, 4, &weather_task) != pdPASS) {
        bsp_display_lock(0);
        lv_label_set_text(details, "Cannot start weather");
        bsp_display_unlock();
    }
}
