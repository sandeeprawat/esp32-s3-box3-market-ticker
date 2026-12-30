#include "market.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cJSON.h"

bool parse_market(const market_t *market, const char *body, series_t *out)
{
    cJSON *root = cJSON_ParseWithOpts(body, NULL, true);
    const cJSON *chart = cJSON_GetObjectItemCaseSensitive(root, "chart");
    const cJSON *result = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(chart, "result"), 0);
    const cJSON *meta = cJSON_GetObjectItemCaseSensitive(result, "meta");
    const cJSON *symbol = cJSON_GetObjectItemCaseSensitive(meta, "symbol");
    const cJSON *indicators = cJSON_GetObjectItemCaseSensitive(result, "indicators");
    const cJSON *quote = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(indicators, "quote"), 0);
    const cJSON *closes = cJSON_GetObjectItemCaseSensitive(quote, "close");
    const cJSON *stamps = cJSON_GetObjectItemCaseSensitive(result, "timestamp");
    memset(out, 0, sizeof(*out));
    if (!cJSON_IsString(symbol) || strcmp(symbol->valuestring, market->symbol) ||
        !cJSON_IsArray(stamps) || !cJSON_IsArray(closes)) {
        cJSON_Delete(root);
        return false;
    }

    setenv("TZ", market->timezone, 1);
    tzset();
    int day = -1;
    int32_t day_last = 0;
    time_t previous = 0;
    struct tm first = {0};
    struct tm last = {0};
    const cJSON *close = closes->child;
    for (const cJSON *stamp = stamps->child; stamp && close; stamp = stamp->next, close = close->next) {
        if (!cJSON_IsNumber(stamp) || !isfinite(stamp->valuedouble) ||
            stamp->valuedouble < 1 || stamp->valuedouble > 4102444800.0 ||
            !cJSON_IsNumber(close) || !isfinite(close->valuedouble) ||
            close->valuedouble <= 0 || close->valuedouble > 1000000) continue;
        time_t epoch = (time_t)stamp->valuedouble;
        if (epoch <= previous) continue;
        struct tm local;
        if (!localtime_r(&epoch, &local)) continue;
        int minute = local.tm_hour * 60 + local.tm_min;
        if (minute < market->open_minute || minute > market->close_minute) continue;
        int key = local.tm_year * 366 + local.tm_yday;
        int32_t value = lround(close->valuedouble * 100);
        if (key != day) {
            if (day != -1) {
                out->prev_close = day_last;
                out->has_prev = true;
            }
            day = key;
            first = local;
            out->count = 0;
        }
        previous = epoch;
        day_last = value;
        int slot = (minute - market->open_minute) / market->interval_minutes;
        if (out->count >= MAX_POINTS || slot >= MAX_POINTS) continue;
        last = local;
        out->slots[out->count] = slot;
        out->points[out->count++] = value;
    }
    out->total_slots = (market->close_minute - market->open_minute) / market->interval_minutes + 1;
    if (out->total_slots > MAX_POINTS) out->total_slots = MAX_POINTS;

    if (out->count) {
        const cJSON *official = cJSON_GetObjectItemCaseSensitive(meta, "previousClose");
        if (cJSON_IsNumber(official) && isfinite(official->valuedouble) &&
            official->valuedouble > 0 && official->valuedouble < 1000000) {
            out->prev_close = lround(official->valuedouble * 100);
            out->has_prev = true;
        }
        time_t now = time(NULL);
        struct tm local_now;
        out->today = localtime_r(&now, &local_now) &&
            local_now.tm_year == last.tm_year && local_now.tm_yday == last.tm_yday;
        int now_minute = local_now.tm_hour * 60 + local_now.tm_min;
        out->open_now = out->today && now_minute >= market->open_minute &&
            now_minute < market->close_minute;
        strftime(out->date, sizeof(out->date), "%a %d %b", &last);
        char start[8];
        char finish[16];
        strftime(start, sizeof(start), "%H:%M", &first);
        strftime(finish, sizeof(finish), "%H:%M %Z", &last);
        snprintf(out->window, sizeof(out->window), "%s-%s", start, finish);
    }
    setenv("TZ", "UTC0", 1);
    tzset();
    cJSON_Delete(root);
    return out->count != 0;
}
