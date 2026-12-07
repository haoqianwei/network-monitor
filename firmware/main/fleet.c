#include "fleet.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core_json.h"

typedef struct {
    const char *data;
    size_t len;
    JSONTypes_t type;
} value_t;

static value_t find(value_t object, const char *key)
{
    value_t result = {0};
    if (object.type == JSONObject) {
        JSON_SearchConst(object.data, object.len, key, strlen(key),
                         &result.data, &result.len, &result.type);
    }
    return result;
}

static bool as_unsigned(value_t value, uint64_t *result)
{
    if (value.type != JSONNumber || value.len == 0) return false;
    uint64_t number = 0;
    for (size_t i = 0; i < value.len; ++i) {
        unsigned digit = (unsigned)(value.data[i] - '0');
        if (digit > 9 || number > (UINT64_MAX - digit) / 10) return false;
        number = number * 10 + digit;
    }
    *result = number;
    return true;
}

static void add(uint64_t *total, uint64_t number)
{
    *total = number > UINT64_MAX - *total ? UINT64_MAX : *total + number;
}

static void save_name(value_t node, uint64_t id, char output[FLEET_NAME_BYTES])
{
    value_t name = find(node, "name");
    size_t out = 0;
    if (name.type == JSONString) {
        for (size_t i = 0; i < name.len && out < FLEET_NAME_BYTES - 1; ++i) {
            unsigned c = (unsigned char)name.data[i];
            if (c == '\\' && i + 1 < name.len) {
                c = (unsigned char)name.data[++i];
                if (c == 'u' && i + 4 < name.len) {
                    char digits[5] = {0};
                    memcpy(digits, name.data + i + 1, 4);
                    c = strtoul(digits, NULL, 16);
                    i += 4;
                } else if (c == 'b' || c == 'f' || c == 'n' || c == 'r' || c == 't') {
                    c = ' ';
                }
            } else if (c >= 0x80) {
                while (i + 1 < name.len && ((unsigned char)name.data[i + 1] & 0xc0) == 0x80) ++i;
            }
            output[out++] = c >= 32 && c <= 126 ? (char)c : '?';
        }
    }
    output[out] = '\0';
    if (!out) snprintf(output, FLEET_NAME_BYTES, "Node %llu", (unsigned long long)id);
}

bool fleet_parse(const char *message, size_t len, fleet_snapshot_t *result)
{
    if (JSON_Validate(message, len) != JSONSuccess) return false;
    value_t nodes = find((value_t){message, len, JSONObject}, "nodes");
    if (nodes.type != JSONArray) return false;

    fleet_snapshot_t snapshot = {0};
    uint64_t top_id = UINT64_MAX;
    size_t start = 0, next = 0;
    JSONPair_t pair;
    JSONStatus_t status;
    while ((status = JSON_Iterate(nodes.data, nodes.len, &start, &next, &pair)) == JSONSuccess) {
        if (pair.jsonType != JSONObject) return false;
        value_t node = {pair.value, pair.valueLength, pair.jsonType};
        value_t online = find(node, "online");
        if (online.type != JSONTrue && online.type != JSONFalse) return false;
        ++snapshot.total;

        uint64_t id = snapshot.total;
        as_unsigned(find(node, "id"), &id);
        uint64_t number;
        if (as_unsigned(find(node, "day_rx"), &number)) {
            add(&snapshot.day_rx, number);
            snapshot.day_rx_known = true;
        }
        if (as_unsigned(find(node, "day_tx"), &number)) {
            add(&snapshot.day_tx, number);
            snapshot.day_tx_known = true;
        }
        value_t expiry = find(node, "expires_at");
        if (expiry.type == JSONString && expiry.len &&
            as_unsigned(find(node, "expires_in"), &number) && number <= 7) ++snapshot.due;

        if (online.type == JSONFalse) {
            if (!snapshot.offline_name[0]) save_name(node, id, snapshot.offline_name);
            continue;
        }
        ++snapshot.online;
        value_t metrics = find(node, "metrics");
        if (as_unsigned(find(metrics, "net_rx"), &number)) {
            add(&snapshot.rx, number);
            snapshot.rx_known = true;
        }
        if (as_unsigned(find(metrics, "net_tx"), &number)) {
            add(&snapshot.tx, number);
            snapshot.tx_known = true;
            if (number && (number > snapshot.top_tx || (number == snapshot.top_tx && id < top_id))) {
                top_id = id;
                snapshot.top_tx = number;
                save_name(node, id, snapshot.top_name);
            }
        }
    }
    if (status != JSONNotFound) return false;
    if (!snapshot.online) snapshot.rx_known = snapshot.tx_known = true;
    if (!snapshot.total) snapshot.day_rx_known = snapshot.day_tx_known = true;
    *result = snapshot;
    return true;
}

fleet_quantity_t fleet_quantity(uint64_t bytes, bool per_second)
{
    static const char *const sizes[] = {"B", "KiB", "MiB", "GiB", "TiB", "PiB", "EiB"};
    static const char *const rates[] = {"B/s", "KiB/s", "MiB/s", "GiB/s", "TiB/s", "PiB/s", "EiB/s"};
    double value = (double)bytes;
    unsigned unit = 0;
    while (value >= 1024 && unit < 6) {
        value /= 1024;
        ++unit;
    }
    fleet_quantity_t result = {0};
    int decimals = unit == 0 || value >= 100 ? 0 : value >= 10 ? 1 : 2;
    for (;;) {
        snprintf(result.number, sizeof(result.number), "%.*f", decimals, value);
        if (decimals) {
            char *end = result.number + strlen(result.number) - 1;
            while (*end == '0') *end-- = '\0';
            if (*end == '.') *end = '\0';
        }
        if (strlen(result.number) <= 4 || decimals == 0) break;
        --decimals;
    }
    if (strtod(result.number, NULL) >= 1024 && unit < 6) {
        strcpy(result.number, "1");
        ++unit;
    }
    result.unit = per_second ? rates[unit] : sizes[unit];
    return result;
}

void fleet_history_record(fleet_history_t *history, const fleet_snapshot_t *sample, int64_t received_us)
{
    int64_t bucket = received_us / FLEET_HISTORY_BUCKET_US;
    size_t index = bucket % FLEET_HISTORY_CELLS;
    if (history->cells[index].bucket != bucket) {
        memset(&history->cells[index], 0, sizeof(history->cells[index]));
        history->cells[index].bucket = bucket;
    }
    if (sample->tx_known && (!history->cells[index].tx_known || sample->tx > history->cells[index].tx)) {
        history->cells[index].tx = sample->tx;
        history->cells[index].tx_known = true;
    }
    if (sample->rx_known && (!history->cells[index].rx_known || sample->rx > history->cells[index].rx)) {
        history->cells[index].rx = sample->rx;
        history->cells[index].rx_known = true;
    }
}

static uint8_t activity_level(uint64_t value, uint64_t step)
{
    return 1 + value / step + (value % step != 0);
}

fleet_activity_t fleet_history_activity(const fleet_history_t *history, int64_t now)
{
    fleet_activity_t activity = {0};
    int64_t newest = now / FLEET_HISTORY_BUCKET_US;
    int64_t first = newest - FLEET_HISTORY_CELLS + 1;
    uint64_t peak = 0;
    for (int64_t bucket = first < 0 ? 0 : first; bucket <= newest; ++bucket) {
        size_t index = bucket % FLEET_HISTORY_CELLS;
        if (history->cells[index].bucket != bucket) continue;
        if (history->cells[index].tx_known && history->cells[index].tx > peak) peak = history->cells[index].tx;
        if (history->cells[index].rx_known && history->cells[index].rx > peak) peak = history->cells[index].rx;
    }
    uint64_t step = peak ? peak / 4 + (peak % 4 != 0) : 1;
    for (int64_t bucket = first < 0 ? 0 : first; bucket <= newest; ++bucket) {
        size_t index = bucket % FLEET_HISTORY_CELLS;
        if (history->cells[index].bucket != bucket) continue;
        size_t column = bucket - first;
        if (history->cells[index].tx_known) activity.tx[column] = activity_level(history->cells[index].tx, step);
        if (history->cells[index].rx_known) activity.rx[column] = activity_level(history->cells[index].rx, step);
    }
    return activity;
}
