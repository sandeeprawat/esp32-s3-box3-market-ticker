#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "lvgl.h"

/* Size of one widget slot. The screen shows two slots per page; swipe for more pages. */
#define WIDGET_WIDTH 308
#define WIDGET_HEIGHT 110

typedef struct widget widget_t;

typedef struct {
    /* Builds the widget's objects inside `panel`. Called with the display locked. */
    void (*create)(widget_t *widget, lv_obj_t *panel);
    /* Fetches new data and updates the screen. Called from the data task, without the display lock;
     * take bsp_display_lock() around LVGL calls. `online` is false while Wi-Fi or the clock is not ready. */
    void (*refresh)(widget_t *widget, bool online, const char *offline_reason);
} widget_type_t;

struct widget {
    const widget_type_t *type;
    const void *config;       /* Type-specific settings, e.g. a market_t for tickers. */
    int refresh_seconds;
    void *state;              /* Owned by the widget type. */
    int64_t next_refresh_us;
};

/* Defined in widgets_config.c: the widgets shown, in screen order. */
extern widget_t widgets[];
extern const int widget_count;

/* Ticker widget: a market_t from market.h, refreshed from Yahoo Finance. */
extern const widget_type_t ticker_widget;
#define TICKER(market) {.type = &ticker_widget, .config = &(market), .refresh_seconds = 120}
