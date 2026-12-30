#include "market.h"
#include "widget.h"

/*
 * Widgets on the screen, two per page. To add a ticker, define a market_t with its Yahoo Finance
 * symbol and trading session, then add TICKER(name) to the list below.
 * Session times are in the exchange's local time; use 0 and 24 * 60 for 24-hour markets.
 */

static const market_t nasdaq_100 = {
    .name = "NASDAQ-100", .symbol = "^NDX", .timezone = "EST5EDT,M3.2.0,M11.1.0",
    .open_minute = 9 * 60 + 30, .close_minute = 16 * 60, .interval_minutes = 5,
};

static const market_t nifty_50 = {
    .name = "NIFTY 50", .symbol = "^NSEI", .timezone = "IST-5:30",
    .open_minute = 9 * 60 + 15, .close_minute = 15 * 60 + 30, .interval_minutes = 5,
};

static const market_t bitcoin = {
    .name = "BITCOIN", .symbol = "BTC-USD", .timezone = "UTC0",
    .open_minute = 0, .close_minute = 24 * 60, .interval_minutes = 15,
};

static const market_t usd_inr = {
    .name = "USD/INR", .symbol = "USDINR=X", .timezone = "UTC0",
    .open_minute = 0, .close_minute = 24 * 60, .interval_minutes = 15,
};

widget_t widgets[] = {
    TICKER(nasdaq_100),
    TICKER(nifty_50),
    TICKER(bitcoin),
    TICKER(usd_inr),
};

const int widget_count = sizeof(widgets) / sizeof(widgets[0]);
