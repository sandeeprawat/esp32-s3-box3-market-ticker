#pragma once

#include "lvgl.h"

typedef struct {
    int code;
    bool night;
} weather_icon_t;

const char *weather_condition(int code);
lv_obj_t *weather_icon_create(lv_obj_t *parent, weather_icon_t *state);
