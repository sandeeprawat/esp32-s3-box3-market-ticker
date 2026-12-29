#pragma once

#include <stdbool.h>

bool widget_online(void);
bool widget_has_ip(void);
// Caller owns the response. Only call from a worker, outside the display lock.
char *widget_fetch(const char *url);
