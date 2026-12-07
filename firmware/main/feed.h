#pragma once

#include "esp_err.h"
#include "fleet.h"

#define FEED_URL_MAX 255

typedef enum {
    FEED_WAIT, FEED_CONNECTED, FEED_DNS_ERROR, FEED_CONNECT_ERROR, FEED_CONNECT_TIMEOUT,
    FEED_TLS_ERROR, FEED_UPGRADE_ERROR, FEED_LOST
} feed_status_t;

typedef struct {
    fleet_snapshot_t snapshot;
    int64_t received_us;
} feed_sample_t;

esp_err_t feed_init(void);
esp_err_t feed_start(const char *url);
void feed_stop(void);
bool feed_stopping(void);
feed_status_t feed_status(void);
bool feed_sample(feed_sample_t *sample);
