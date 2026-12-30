#pragma once

typedef void (*ui_action_t)(void);

/* Builds the widget pages and the status bar. `tap` runs on a tap of the status bar, `hold` after holding
 * it for 3 seconds. Both run in the LVGL task and must not block. */
void ui_show_widgets(ui_action_t tap, ui_action_t hold);

/* Thread-safe; may be called from any task. */
void ui_set_status(const char *text);
void ui_show_signin(const char *url, const char *code);
void ui_hide_signin(void);
