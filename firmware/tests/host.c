#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "esp_random.h"
#include "feed_session.h"
#include "ws_message.h"

static ws_message_t buffer;

static void wire_tests(void)
{
    const char *start = "{\"nodes\":";
    const char *end = "[]}";
    size_t start_len = strlen(start), end_len = strlen(end);
    ws_message_reset(&buffer);
    assert(ws_message_push(&buffer, 1, false, start_len, 0, start, 3) == WS_MORE);
    assert(ws_message_push(&buffer, 1, false, start_len, 3, start + 3, start_len - 3) == WS_MORE);
    assert(ws_message_push(&buffer, 9, true, 1, 0, "x", 1) == WS_MORE);
    assert(ws_message_push(&buffer, 0, true, end_len, 0, end, end_len) == WS_COMPLETE);

    fleet_snapshot_t result;
    assert(fleet_parse(buffer.data, buffer.used, &result));
    assert(result.total == 0 && result.rx_known && result.day_tx_known);
    assert(ws_message_push(&buffer, 0, false, 1, 0, "x", 1) == WS_INVALID);
    assert(ws_message_push(&buffer, 1, true, WS_MESSAGE_LIMIT + 1, 0, "", 0) == WS_INVALID);
    assert(ws_message_push(&buffer, 1, false, 3, 0, "a", 1) == WS_MORE);
    assert(ws_message_push(&buffer, 1, false, 3, 2, "b", 1) == WS_INVALID);

    char frame[2048] = {0};
    for (size_t offset = 0; offset < WS_MESSAGE_LIMIT; offset += sizeof(frame)) {
        ws_result_t status = ws_message_push(&buffer, 1, true, WS_MESSAGE_LIMIT, offset,
                                             frame, sizeof(frame));
        assert(status == (offset + sizeof(frame) == WS_MESSAGE_LIMIT ? WS_COMPLETE : WS_MORE));
    }
    assert(buffer.used == WS_MESSAGE_LIMIT);
}

static void fleet_tests(void)
{
    const char *message =
        "{\"nodes\":["
        "{\"id\":2,\"name\":\"Slow tie\",\"online\":true,\"day_rx\":20,\"day_tx\":10,"
        "\"metrics\":{\"cpu\":96.2,\"net_rx\":7,\"net_tx\":14,\"mem_used\":2,\"mem_total\":0}},"
        "{\"id\":1,\"name\":\"A\\u0042\",\"online\":true,\"day_rx\":30,\"day_tx\":40,"
        "\"metrics\":{\"cpu\":10,\"net_rx\":3,\"net_tx\":14,\"mem_used\":88,\"mem_total\":100,"
        "\"disk_used\":98,\"disk_total\":100}},"
        "{\"id\":3,\"name\":\"Absent\",\"online\":false,\"day_rx\":40,\"day_tx\":20,"
        "\"expires_at\":\"2026-12-01\",\"expires_in\":7,"
        "\"metrics\":{\"cpu\":100,\"net_rx\":100,\"net_tx\":100}}]}";
    fleet_snapshot_t f;
    assert(fleet_parse(message, strlen(message), &f));
    assert(f.total == 3 && f.online == 2 && f.due == 1);
    assert(f.rx == 10 && f.tx == 28 && f.top_tx == 14);
    assert(f.day_rx == 90 && f.day_tx == 70);
    assert(!strcmp(f.top_name, "AB") && !strcmp(f.offline_name, "Absent"));
    assert(!fleet_parse(message, strlen(message) - 1, &f));
    const char *invalid = "{\"nodes\":[{}]}";
    assert(!fleet_parse(invalid, strlen(invalid), &f));

    const char *overflow = "{\"nodes\":[{\"online\":true,\"day_rx\":18446744073709551615},"
                           "{\"online\":false,\"day_rx\":5}]}";
    assert(fleet_parse(overflow, strlen(overflow), &f));
    assert(f.day_rx == UINT64_MAX && f.day_rx_known && !f.day_tx_known && !f.rx_known);
}

static void quantity_tests(void)
{
    fleet_quantity_t q = fleet_quantity(210 * UINT64_C(1024) * 1024, true);
    assert(!strcmp(q.number, "210") && !strcmp(q.unit, "MiB/s"));
    q = fleet_quantity(1024 * UINT64_C(1024) - 1, false);
    assert(!strcmp(q.number, "1") && !strcmp(q.unit, "MiB"));
    q = fleet_quantity(0, true);
    assert(!strcmp(q.number, "0") && !strcmp(q.unit, "B/s"));
    q = fleet_quantity(UINT64_MAX, false);
    assert(!strcmp(q.number, "16") && !strcmp(q.unit, "EiB"));
}

static void expiry_tests(void)
{
    const char *message = "{\"nodes\":["
        "{\"online\":true,\"expires_at\":\"2040-02-29\",\"expires_in\":0},"
        "{\"online\":false,\"expires_at\":\"2040-03-01\",\"expires_in\":7},"
        "{\"online\":true,\"expires_at\":\"2040-03-02\",\"expires_in\":8},"
        "{\"online\":true,\"expires_at\":\"2040-02-28\",\"expires_in\":-1},"
        "{\"online\":true,\"expires_at\":\"\",\"expires_in\":0},"
        "{\"online\":true,\"expires_in\":0}]}";
    fleet_snapshot_t f;
    assert(fleet_parse(message, strlen(message), &f));
    assert(f.due == 2 && f.online == 5 && f.total == 6);
    assert(!fleet_parse(message, strlen(message) - 2, &f));
    assert(f.due == 2 && f.online == 5 && f.total == 6);
}

static void history_tests(void)
{
    assert(FLEET_HISTORY_CELLS * (int64_t)FLEET_HISTORY_BUCKET_US == 30000000);
    const int newest = FLEET_HISTORY_CELLS - 1;
    const int64_t bucket = FLEET_HISTORY_BUCKET_US;
    fleet_history_t history = {0};
    fleet_snapshot_t sample = {.tx_known = true, .rx_known = true, .tx = 20, .rx = 40};
    fleet_history_record(&history, &sample, 0);
    sample.tx = 80;
    sample.rx = 0;
    fleet_history_record(&history, &sample, bucket / 2);

    fleet_activity_t activity = fleet_history_activity(&history, 2 * bucket);
    assert(activity.tx[newest - 2] == 5 && activity.rx[newest - 2] == 3);
    assert(activity.tx[newest - 1] == 0 && activity.rx[newest] == 0);

    sample.tx = 0;
    sample.rx_known = false;
    fleet_history_record(&history, &sample, 2 * bucket);
    activity = fleet_history_activity(&history, 2 * bucket);
    assert(activity.tx[newest] == 1 && activity.rx[newest] == 0);

    sample.tx = UINT64_MAX;
    fleet_history_record(&history, &sample, FLEET_HISTORY_CELLS * bucket);
    activity = fleet_history_activity(&history, FLEET_HISTORY_CELLS * bucket);
    assert(activity.tx[0] == 0 && activity.rx[newest] == 0);
    assert(activity.tx[newest] == 5 && activity.tx[1] == 1);

    activity = fleet_history_activity(&history, 2 * FLEET_HISTORY_CELLS * bucket);
    for (int i = 0; i < FLEET_HISTORY_CELLS; ++i) {
        assert(activity.tx[i] == 0 && activity.rx[i] == 0);
    }
}

static const char original_url[] = "wss://original.example/feed";
static const char candidate_url[] = "wss://candidate.example/feed";
static struct {
    feed_status_t status;
    bool sample_ready, stopping;
    unsigned starts, saves;
    uint32_t random;
    char started_url[FEED_URL_MAX + 1], saved_url[FEED_URL_MAX + 1];
    const char *message;
    int64_t now;
} feed_io;

uint32_t esp_random(void)
{
    return feed_io.random;
}

esp_err_t feed_start(const char *url)
{
    assert(!feed_io.stopping);
    strcpy(feed_io.started_url, url);
    ++feed_io.starts;
    feed_io.status = FEED_WAIT;
    return ESP_OK;
}

void feed_stop(void)
{
    feed_io.stopping = true;
}

bool feed_stopping(void)
{
    return feed_io.stopping;
}

feed_status_t feed_status(void)
{
    return feed_io.stopping ? FEED_WAIT : feed_io.status;
}

bool feed_sample(feed_sample_t *sample)
{
    if (!feed_io.sample_ready) return false;
    *sample = (feed_sample_t){
        .snapshot = {.tx = 80, .tx_known = true},
        .received_us = feed_io.now,
    };
    feed_io.sample_ready = false;
    return true;
}

static esp_err_t save_test_url(const char *url)
{
    ++feed_io.saves;
    strcpy(feed_io.saved_url, url);
    return ESP_OK;
}

static void tick_test_feed(feed_session_t *session, int64_t now)
{
    feed_io.now = now;
    feed_session_tick(session, now, true, true, feed_io.saved_url, save_test_url, &feed_io.message);
}

static void feed_retry_test(void)
{
    memset(&feed_io, 0, sizeof(feed_io));
    strcpy(feed_io.saved_url, original_url);
    feed_session_t session = {0};
    tick_test_feed(&session, 0);
    const int newest = FLEET_HISTORY_CELLS - 1;
    assert(feed_session_activity(&session, 2000000).tx[newest] == 0);
    feed_io.status = FEED_CONNECTED;
    feed_io.sample_ready = true;
    tick_test_feed(&session, 2000000);
    assert(feed_session_activity(&session, 2000000).tx[newest] == 5);
    fleet_activity_t activity = feed_session_activity(&session, 2500000);
    assert(activity.tx[newest - 1] == 5 && activity.tx[newest] == 0);
    feed_session_status_t status = feed_session_status(&session, 11999999);
    assert(status.snapshot && status.connected && !status.stale && status.age_seconds == 9);
    status = feed_session_status(&session, 12000000);
    assert(status.stale && status.age_seconds == 10);
    assert(feed_io.starts == 1);

    // Allow the fast retry after a live connection, then back off if it fails.
    feed_io.status = FEED_LOST;
    status = feed_session_status(&session, 3000000);
    assert(status.snapshot && !status.connected && status.stale);
    tick_test_feed(&session, 3000000);
    assert(feed_io.stopping);
    tick_test_feed(&session, 3000000);
    assert(feed_io.starts == 1);
    feed_io.stopping = false;
    tick_test_feed(&session, 3000000);
    assert(feed_io.starts == 2);
    feed_io.status = FEED_CONNECTED;
    tick_test_feed(&session, 3500000);
    status = feed_session_status(&session, 3500000);
    assert(status.snapshot && status.connected && status.stale);
    feed_io.status = FEED_CONNECT_ERROR;
    tick_test_feed(&session, 4000000);
    feed_io.stopping = false;
    tick_test_feed(&session, 4999999);
    assert(feed_io.starts == 2);
    tick_test_feed(&session, 5000000);
    assert(feed_io.starts == 3);
}

static void feed_backoff_test(void)
{
    memset(&feed_io, 0, sizeof(feed_io));
    strcpy(feed_io.saved_url, original_url);
    feed_io.random = 999999;
    feed_session_t session = {0};
    int64_t now = 0;
    tick_test_feed(&session, now);
    const unsigned seconds[] = {1, 2, 4, 8, 16, 30, 30};
    for (size_t i = 0; i < sizeof(seconds) / sizeof(seconds[0]); ++i) {
        feed_io.status = FEED_CONNECT_ERROR;
        tick_test_feed(&session, now);
        assert(feed_io.stopping && feed_session_status(&session, now).problem);
        feed_io.stopping = false;
        now += INT64_C(1000000) * seconds[i] + 499999;
        tick_test_feed(&session, now - 1);
        assert(feed_io.starts == i + 1);
        tick_test_feed(&session, now);
        assert(feed_io.starts == i + 2);
    }

    unsigned starts = feed_io.starts;
    feed_session_restart(&session, now);
    assert(feed_io.stopping && !feed_session_status(&session, now).problem);
    feed_io.stopping = false;
    tick_test_feed(&session, now);
    assert(feed_io.starts == starts + 1);
    feed_io.status = FEED_CONNECT_ERROR;
    tick_test_feed(&session, now);
    feed_io.stopping = false;
    tick_test_feed(&session, now + 1499998);
    assert(feed_io.starts == starts + 1);
    tick_test_feed(&session, now + 1499999);
    assert(feed_io.starts == starts + 2);
}

static void feed_trial_test(void)
{
    memset(&feed_io, 0, sizeof(feed_io));
    strcpy(feed_io.saved_url, original_url);
    feed_session_t session = {0};
    feed_session_begin(&session, feed_io.saved_url, candidate_url, 0, &feed_io.message);
    tick_test_feed(&session, 0);
    assert(!strcmp(feed_io.started_url, candidate_url));
    feed_session_status_t status = feed_session_status(&session, 0);
    assert(status.testing_url && !status.snapshot && status.age_seconds == -1 && !status.stale);
    feed_io.status = FEED_CONNECTED;
    tick_test_feed(&session, 1000000);
    assert(feed_io.saves == 0 && !strcmp(feed_io.saved_url, original_url));

    tick_test_feed(&session, 31000000);
    assert(feed_io.stopping && !feed_session_status(&session, 31000000).testing_url && feed_io.saves == 0);
    feed_io.stopping = false;
    tick_test_feed(&session, 31000000);
    assert(!strcmp(feed_io.started_url, original_url));

    feed_session_begin(&session, feed_io.saved_url, candidate_url, 32000000, &feed_io.message);
    feed_io.stopping = false;
    tick_test_feed(&session, 32000000);
    assert(!strcmp(feed_io.started_url, candidate_url));
    feed_io.status = FEED_CONNECTED;
    feed_io.sample_ready = true;
    tick_test_feed(&session, 33000000);
    assert(feed_io.saves == 1 && !strcmp(feed_io.saved_url, candidate_url));
    status = feed_session_status(&session, 33000000);
    assert(status.connected && status.snapshot && !status.stale && !status.testing_url);
}

static void first_feed_setup_test(void)
{
    memset(&feed_io, 0, sizeof(feed_io));
    feed_session_t session = {0};
    tick_test_feed(&session, 0);
    assert(feed_io.starts == 0);

    feed_session_begin(&session, feed_io.saved_url, candidate_url, 0, &feed_io.message);
    tick_test_feed(&session, 0);
    assert(feed_io.starts == 1 && !strcmp(feed_io.started_url, candidate_url));
    feed_io.status = FEED_TLS_ERROR;
    tick_test_feed(&session, 1000000);
    feed_io.stopping = false;
    tick_test_feed(&session, 2000000);
    assert(feed_io.starts == 1 && feed_io.saves == 0);

    feed_session_begin(&session, feed_io.saved_url, candidate_url, 3000000, &feed_io.message);
    tick_test_feed(&session, 3000000);
    feed_io.status = FEED_CONNECTED;
    feed_io.sample_ready = true;
    tick_test_feed(&session, 4000000);
    assert(feed_io.starts == 2 && feed_io.saves == 1);
    assert(!strcmp(feed_io.saved_url, candidate_url));
}

static int report_sample(const char *path)
{
    FILE *input = fopen(path, "rb");
    if (!input) return 1;
    size_t length = fread(buffer.data, 1, sizeof(buffer.data), input);
    bool too_long = fgetc(input) != EOF;
    fclose(input);
    fleet_snapshot_t f;
    if (too_long || !fleet_parse(buffer.data, length, &f)) return 2;
    printf("%" PRIu32 "\n%" PRIu32 "\n%" PRIu64 "\n%" PRIu64 "\n%" PRIu64 "\n%" PRIu64
           "\n%" PRIu64 "\n%s\n", f.total, f.online, f.rx, f.tx, f.day_rx, f.day_tx, f.top_tx, f.top_name);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 2) return report_sample(argv[1]);
    wire_tests();
    fleet_tests();
    quantity_tests();
    expiry_tests();
    history_tests();
    feed_backoff_test();
    feed_retry_test();
    feed_trial_test();
    first_feed_setup_test();
    puts("WebSocket framing, aggregation, activity history, reconnect and URL trial tests passed.");
    return 0;
}
