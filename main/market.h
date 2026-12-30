#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MAX_POINTS 128

/* One instrument from Yahoo Finance's chart endpoint. */
typedef struct {
    const char *name;         /* Shown on screen, e.g. "NASDAQ-100". */
    const char *symbol;       /* Yahoo symbol, e.g. "^NDX", "BTC-USD", "USDINR=X". */
    const char *timezone;     /* POSIX TZ of the exchange, e.g. "EST5EDT,M3.2.0,M11.1.0". */
    int open_minute;          /* Regular session in exchange-local minutes after midnight. */
    int close_minute;         /* Use 0 and 1440 for markets that trade around the clock. */
    int interval_minutes;     /* Chart bar size: 5 for one session, 15 for 24 hours. */
} market_t;

typedef struct {
    size_t count;
    int32_t points[MAX_POINTS]; /* Prices in hundredths. */
    uint8_t slots[MAX_POINTS];  /* Bar position within the session. */
    size_t total_slots;         /* Bars in a full session, so a partial day fills part of the chart. */
    int32_t prev_close;
    bool has_prev;
    char date[24];
    char window[32];
    bool today;
    bool open_now;
} series_t;

bool parse_market(const market_t *market, const char *body, series_t *out);
