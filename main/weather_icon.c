#include "weather_icon.h"

typedef enum { CLEAR, MOSTLY_CLEAR, PARTLY_CLOUDY, CLOUDY, FOG, DRIZZLE, RAIN,
               SHOWERS, SNOW, STORM, UNKNOWN } sky_t;

static sky_t sky(int code)
{
    switch (code) {
    case 0: return CLEAR;
    case 1: return MOSTLY_CLEAR;
    case 2: return PARTLY_CLOUDY;
    case 3: return CLOUDY;
    case 45: case 48: return FOG;
    case 51: case 53: case 55: case 56: case 57: return DRIZZLE;
    case 61: case 63: case 65: case 66: case 67: return RAIN;
    case 80: case 81: case 82: return SHOWERS;
    case 71: case 73: case 75: case 77: case 85: case 86: return SNOW;
    case 95: case 96: case 99: return STORM;
    default: return UNKNOWN;
    }
}

const char *weather_condition(int code)
{
    static const char *const names[] = {
        "Clear", "Mostly clear", "Partly cloudy", "Overcast", "Fog", "Drizzle",
        "Rain", "Showers", "Snow", "Thunderstorm", "Current weather"
    };
    return names[sky(code)];
}

typedef struct {
    lv_layer_t *layer;
    lv_area_t bounds;
} drawing_t;

static void stroke(const drawing_t *d, int x, int y, int x2, int y2, int width, uint32_t color)
{
    lv_draw_line_dsc_t line;
    lv_draw_line_dsc_init(&line);
    line.color = lv_color_hex(color);
    line.width = width;
    line.round_start = line.round_end = 1;
    line.p1 = (lv_point_precise_t){d->bounds.x1 + x, d->bounds.y1 + y};
    line.p2 = (lv_point_precise_t){d->bounds.x1 + x2, d->bounds.y1 + y2};
    lv_draw_line(d->layer, &line);
}

static void disc(const drawing_t *d, int x, int y, int radius, uint32_t color)
{
    lv_draw_rect_dsc_t circle;
    lv_draw_rect_dsc_init(&circle);
    circle.bg_color = lv_color_hex(color);
    circle.bg_opa = LV_OPA_COVER;
    circle.radius = LV_RADIUS_CIRCLE;
    x += d->bounds.x1;
    y += d->bounds.y1;
    lv_area_t area = {x - radius, y - radius, x + radius, y + radius};
    lv_draw_rect(d->layer, &circle, &area);
}

static void draw_icon(lv_event_t *event)
{
    const weather_icon_t *state = lv_event_get_user_data(event);
    sky_t kind = sky(state->code);
    drawing_t d = {.layer = lv_event_get_layer(event)};
    lv_obj_get_coords(lv_event_get_target(event), &d.bounds);
    if (kind == UNKNOWN) return;
    if (kind <= PARTLY_CLOUDY) {
        int x = kind == CLEAR ? 36 : 25, y = kind == CLEAR ? 34 : 25;
        if (state->night) {
            disc(&d, x, y, 20, 0xFFF0B8);
            disc(&d, x + 9, y - 7, 17, 0x0B101D);
            disc(&d, x + 13, y - 6, 2, 0xFFF0B8);
        } else {
            disc(&d, x, y, 14, 0xFFCB45);
            for (int i = -1; i <= 1; ++i) {
                for (int j = -1; j <= 1; ++j) {
                    if (!i && !j) continue;
                    int a = i && j ? 13 : 18, b = i && j ? 16 : 23;
                    stroke(&d, x + i*a, y + j*a, x + i*b, y + j*b, 3, 0xFFB02E);
                }
            }
        }
        if (kind == CLEAR) return;
    }

    int y = kind == MOSTLY_CLEAR || kind == PARTLY_CLOUDY ? 46 : kind == CLOUDY ? 39 : 28;
    int x = kind == MOSTLY_CLEAR ? 14 : 0;
    uint32_t cloud = kind == STORM ? 0x9BAFCE : 0xDFEBFF;
    stroke(&d, x + 16, y, 58, y, 21, cloud);
    disc(&d, x + 30, y - 9, 15, cloud);
    disc(&d, 48, y - 6, 12, cloud);
    if (kind == FOG) {
        stroke(&d, 12, 46, 55, 46, 4, 0xABC6DC);
        stroke(&d, 22, 55, 62, 55, 4, 0xABC6DC);
    } else if (kind == STORM) {
        stroke(&d, 39, 34, 29, 47, 6, 0xFFCB45);
        stroke(&d, 29, 47, 42, 47, 6, 0xFFCB45);
        stroke(&d, 42, 47, 31, 61, 6, 0xFFCB45);
    } else if (kind == RAIN || kind == DRIZZLE || kind == SHOWERS || kind == SNOW) {
        for (int i = 0; i < 3; ++i) {
            int dx = 20 + i * 17, dy = i == 1 ? 50 : 45;
            if (kind == SNOW) {
                stroke(&d, dx - 4, dy + 4, dx + 4, dy + 4, 2, 0xB3F4FF);
                stroke(&d, dx, dy, dx, dy + 8, 2, 0xB3F4FF);
            } else {
                int length = kind == DRIZZLE ? 4 : kind == SHOWERS ? 9 : 12;
                stroke(&d, dx, dy, dx - length / 3, dy + length, 4, 0x51BEFF);
            }
        }
    }
}

lv_obj_t *weather_icon_create(lv_obj_t *parent, weather_icon_t *state)
{
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_set_size(obj, 72, 68);
    lv_obj_set_clickable(obj, false);
    lv_obj_set_scrollable(obj, false);
    lv_obj_add_event_cb(obj, draw_icon, LV_EVENT_DRAW_MAIN, state);
    return obj;
}
