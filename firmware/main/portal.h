#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "feed.h"

typedef enum { PORTAL_WIFI, PORTAL_WSS, PORTAL_RECONFIGURE } portal_command_kind_t;

typedef struct {
    portal_command_kind_t kind;
    char ssid[33];
    char password[65];
    char url[FEED_URL_MAX + 1];
} portal_command_t;

typedef struct {
    bool ap, busy;
    char ip[16];
    uint32_t netmask;
    char pin[7];
    int32_t sample_age;
    char current_url[FEED_URL_MAX + 1];
    const char *message;
    const char *connection;
} portal_state_t;

esp_err_t portal_start(void);
void portal_publish(const portal_state_t *state);
bool portal_take(portal_command_t *command);
bool portal_valid_url(const char *url);
