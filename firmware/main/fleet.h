#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FLEET_NAME_BYTES 48

typedef struct {
    uint32_t total, online, due;
    uint64_t rx, tx, day_rx, day_tx, top_tx;
    bool rx_known, tx_known, day_rx_known, day_tx_known;
    char top_name[FLEET_NAME_BYTES];
    char offline_name[FLEET_NAME_BYTES];
} fleet_snapshot_t;

typedef struct {
    char number[16];
    const char *unit;
} fleet_quantity_t;

enum { FLEET_HISTORY_CELLS = 24, FLEET_HISTORY_BUCKET_US = 1250000 };

typedef struct {
    struct {
        int64_t bucket;
        uint64_t tx, rx;
        bool tx_known, rx_known;
    } cells[FLEET_HISTORY_CELLS];
} fleet_history_t;

typedef struct {
    uint8_t tx[FLEET_HISTORY_CELLS], rx[FLEET_HISTORY_CELLS];
} fleet_activity_t;

bool fleet_parse(const char *message, size_t len, fleet_snapshot_t *result);
fleet_quantity_t fleet_quantity(uint64_t bytes, bool per_second);
void fleet_history_record(fleet_history_t *history, const fleet_snapshot_t *sample, int64_t received_us);
fleet_activity_t fleet_history_activity(const fleet_history_t *history, int64_t now);
