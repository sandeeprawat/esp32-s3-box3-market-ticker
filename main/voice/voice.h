#pragma once
#include "sdkconfig.h"

#ifdef CONFIG_VOICE_ENABLED
enum { VOICE_CODE_SIZE = 33 };
typedef struct {
    char text[96];
    char user_code[VOICE_CODE_SIZE];
} voice_status_t;

void voice_start(void);
void voice_status(voice_status_t *out);
#endif
