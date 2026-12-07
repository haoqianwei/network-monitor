#pragma once

#include <stdint.h>
#include "esp_err.h"

#define PANEL_WIDTH 128
#define PANEL_HEIGHT 160
#define PANEL_STRIP 16

esp_err_t panel_init(void);
void panel_send(int y, int rows, const uint16_t *pixels);
void panel_wait(void);
