#pragma once

#include "feed.h"

typedef struct {
    char candidate_url[FEED_URL_MAX + 1];
    feed_sample_t last;
    fleet_history_t history;
    fleet_activity_t activity;
    int64_t activity_bucket;
    bool running, connected, connection_has_sample, have_sample, activity_dirty;
    int64_t retry, fast_retry_at, deadline, wss_deadline;
    unsigned backoff;
    const char *problem;
} feed_session_t;

typedef struct {
    const fleet_snapshot_t *snapshot;
    const char *problem;
    int64_t age_seconds;
    bool connected, stale, testing_url;
} feed_session_status_t;

void feed_session_stop(feed_session_t *session);
void feed_session_restart(feed_session_t *session, int64_t now);
void feed_session_begin(feed_session_t *session, const char *saved_url,
                        const char *url, int64_t now, const char **message);
void feed_session_tick(feed_session_t *session, int64_t now, bool link, bool clock_ready,
                       const char *saved_url, esp_err_t (*save_url)(const char *),
                       const char **message);
// The snapshot is borrowed from the session until the next tick.
feed_session_status_t feed_session_status(const feed_session_t *session, int64_t now);
fleet_activity_t feed_session_activity(feed_session_t *session, int64_t now);
