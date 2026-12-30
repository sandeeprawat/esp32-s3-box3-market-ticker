#include "ui.h"

#include <stdio.h>
#include <string.h>

#include "bsp/esp-bsp.h"
#include "widget.h"

#define PER_PAGE 2
#define STATUS_HEIGHT 16
#define HOLD_MS 3000

static lv_obj_t *status_label;
static lv_obj_t *page_label;
static lv_obj_t *signin;
static ui_action_t on_tap, on_hold;
static uint32_t pressed_at;
static bool hold_fired;
static int pages;

static void show_page(lv_obj_t *tileview)
{
    lv_obj_t *tile = lv_tileview_get_tile_active(tileview);
    int32_t page = tile ? lv_obj_get_x(tile) / lv_obj_get_width(tileview) : 0;
    if (pages > 1) lv_label_set_text_fmt(page_label, "%d/%d", (int)page + 1, pages);
    else lv_label_set_text(page_label, "");
}

static void page_changed(lv_event_t *event) { show_page(lv_event_get_target(event)); }

static void status_event(lv_event_t *event)
{
    lv_event_code_t code = lv_event_get_code(event);
    if (code == LV_EVENT_PRESSED) {
        pressed_at = lv_tick_get();
        hold_fired = false;
    } else if (code == LV_EVENT_LONG_PRESSED_REPEAT && !hold_fired && lv_tick_elaps(pressed_at) >= HOLD_MS) {
        hold_fired = true;
        if (on_hold) on_hold();
    } else if (code == LV_EVENT_SHORT_CLICKED) {
        if (on_tap) on_tap();
    }
}

void ui_show_widgets(ui_action_t tap, ui_action_t hold)
{
    on_tap = tap;
    on_hold = hold;
    bsp_display_lock(0);
    lv_obj_t *screen = lv_screen_active();
    lv_obj_clean(screen);
    lv_obj_set_style_bg_color(screen, lv_color_hex(0x0B101D), 0);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *tileview = lv_tileview_create(screen);
    lv_obj_set_size(tileview, 320, 240 - STATUS_HEIGHT);
    lv_obj_set_pos(tileview, 0, 0);
    lv_obj_set_style_bg_opa(tileview, LV_OPA_TRANSP, 0);
    lv_obj_set_scrollbar_mode(tileview, LV_SCROLLBAR_MODE_OFF);
    pages = (widget_count + PER_PAGE - 1) / PER_PAGE;
    for (int page = 0; page < pages; ++page) {
        lv_dir_t dir = (page > 0 ? LV_DIR_LEFT : 0) | (page < pages - 1 ? LV_DIR_RIGHT : 0);
        lv_obj_t *tile = lv_tileview_add_tile(tileview, page, 0, dir);
        lv_obj_set_style_bg_opa(tile, LV_OPA_TRANSP, 0);
        for (int slot = 0; slot < PER_PAGE; ++slot) {
            int index = page * PER_PAGE + slot;
            if (index >= widget_count) break;
            lv_obj_t *panel = lv_obj_create(tile);
            lv_obj_set_pos(panel, 6, 2 + slot * (WIDGET_HEIGHT + 2));
            lv_obj_set_size(panel, WIDGET_WIDTH, WIDGET_HEIGHT);
            lv_obj_remove_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_remove_flag(panel, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_style_bg_color(panel, lv_color_hex(0x162137), 0);
            lv_obj_set_style_border_width(panel, 0, 0);
            lv_obj_set_style_pad_all(panel, 0, 0);
            lv_obj_set_style_radius(panel, 8, 0);
            lv_obj_set_style_text_color(panel, lv_color_hex(0xF5F7FF), 0);
            widgets[index].type->create(&widgets[index], panel);
        }
    }
    lv_obj_add_event_cb(tileview, page_changed, LV_EVENT_VALUE_CHANGED, NULL);

    lv_obj_t *bar = lv_obj_create(screen);
    lv_obj_set_size(bar, 320, STATUS_HEIGHT);
    lv_obj_align(bar, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(bar, lv_color_hex(0x0B101D), 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_set_style_radius(bar, 0, 0);
    lv_obj_set_style_pad_all(bar, 0, 0);
    lv_obj_add_event_cb(bar, status_event, LV_EVENT_ALL, NULL);

    status_label = lv_label_create(bar);
    lv_label_set_text(status_label, "");
    lv_obj_set_style_text_font(status_label, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(status_label, lv_color_hex(0x8FA3C4), 0);
    lv_obj_set_width(status_label, 260);
    lv_label_set_long_mode(status_label, LV_LABEL_LONG_DOT);
    lv_obj_align(status_label, LV_ALIGN_LEFT_MID, 8, 0);

    page_label = lv_label_create(bar);
    lv_obj_set_style_text_color(page_label, lv_color_hex(0x8FA3C4), 0);
    lv_obj_set_style_text_font(page_label, &lv_font_montserrat_12, 0);
    lv_obj_align(page_label, LV_ALIGN_RIGHT_MID, -6, 0);
    show_page(tileview);
    bsp_display_unlock();
}

void ui_set_status(const char *text)
{
    if (!status_label) return;
    bsp_display_lock(0);
    lv_label_set_text(status_label, text);
    bsp_display_unlock();
}

static void hide_clicked(lv_event_t *event) { ui_hide_signin(); }

void ui_show_signin(const char *url, const char *code)
{
    bsp_display_lock(0);
    if (signin) lv_obj_delete_async(signin);
    signin = lv_obj_create(lv_layer_top());
    lv_obj_set_size(signin, 320, 240);
    lv_obj_remove_flag(signin, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(signin, lv_color_white(), 0);
    lv_obj_set_style_radius(signin, 0, 0);
    lv_obj_set_style_border_width(signin, 0, 0);
    lv_obj_set_style_text_color(signin, lv_color_black(), 0);
    lv_obj_add_event_cb(signin, hide_clicked, LV_EVENT_CLICKED, NULL);

    lv_obj_t *title = lv_label_create(signin);
    lv_label_set_text(title, "Sign in to the voice assistant");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, -4);

    lv_obj_t *qr = lv_qrcode_create(signin);
    lv_qrcode_set_size(qr, 104);
    lv_qrcode_update(qr, url, strlen(url));
    lv_obj_align(qr, LV_ALIGN_LEFT_MID, 0, 4);

    lv_obj_t *steps = lv_label_create(signin);
    lv_label_set_text_fmt(steps, "Open\n%s\nand enter:", url);
    lv_obj_set_width(steps, 170);
    lv_label_set_long_mode(steps, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(steps, &lv_font_montserrat_12, 0);
    lv_obj_align(steps, LV_ALIGN_TOP_RIGHT, 0, 30);

    lv_obj_t *code_label = lv_label_create(signin);
    lv_label_set_text(code_label, code);
    lv_obj_set_style_text_font(code_label, &lv_font_montserrat_28, 0);
    lv_obj_align(code_label, LV_ALIGN_RIGHT_MID, 0, 22);

    lv_obj_t *hint = lv_label_create(signin);
    lv_label_set_text(hint, "Tap to hide - tickers keep working");
    lv_obj_set_style_text_font(hint, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(hint, lv_color_hex(0x666666), 0);
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, 4);
    bsp_display_unlock();
}

void ui_hide_signin(void)
{
    bsp_display_lock(0);
    if (signin) {
        lv_obj_delete_async(signin);
        signin = NULL;
    }
    bsp_display_unlock();
}
