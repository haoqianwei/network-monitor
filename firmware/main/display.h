#pragma once

#include "esp_err.h"
#include "fleet.h"

typedef enum { DISPLAY_WAIT, DISPLAY_AP, DISPLAY_ADDRESS, DISPLAY_FLEET, DISPLAY_TEST } display_mode_t;

typedef struct {
    display_mode_t mode;
    fleet_snapshot_t fleet;
    fleet_activity_t activity;
    bool stale;
    bool reconnecting;
    uint32_t age_seconds;
    char title[24];
    char detail[40];
    char ssid[16];
    char password[12];
} display_view_t;

esp_err_t display_init(void);
void display_publish(const display_view_t *view);
