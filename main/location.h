#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_wifi.h"

typedef struct {
    int32_t lat_e6;
    int32_t lon_e6;
    char name[32];
} location_t;

// Call once after nvs_flash_init, before starting the UI.
void location_load(void);

// RAM-only snapshots, safe to poll from the UI.
bool location_read(location_t *out);
uint32_t location_revision(void);

typedef struct {
    location_t location;
    char region[32];
    char country[32];
} city_match_t;

enum { CITY_MATCHES = 3, CITY_QUERY_BYTES = 64 };

// Worker only. Search returns a match count, or -1 on failure.
int location_search(const char *query, city_match_t matches[CITY_MATCHES]);
esp_err_t location_save(const location_t *loc);

// Worker only. Each setup issues a new single-use URL valid for five minutes.
// Stop on page close, timeout or save to release the server.
esp_err_t location_setup(char *url, size_t size);
void location_stop(void);
