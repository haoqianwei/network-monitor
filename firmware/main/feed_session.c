#include "feed_session.h"

#include <string.h>
#include "esp_log.h"
#include "esp_random.h"

#define US(sec) ((int64_t)(sec) * 1000000)
#define FEED_STALE_US US(10)
#define FEED_TIMEOUT_US US(30)
#define FEED_FAST_RETRY_INTERVAL_US US(30)

void feed_session_stop(feed_session_t *session)
{
    if (session->running) feed_stop();
    session->running = false;
    session->connected = false;
    session->connection_has_sample = false;
}

void feed_session_restart(feed_session_t *session, int64_t now)
{
    feed_session_stop(session);
    session->problem = NULL;
    session->backoff = 0;
    session->retry = now;
}

void feed_session_begin(feed_session_t *session, const char *saved_url,
                        const char *url, int64_t now, const char **message)
{
    if (!strcmp(url, saved_url)) {
        *message = "WSS 地址未变";
        return;
    }
    feed_session_restart(session, now);
    strcpy(session->candidate_url, url);
    session->wss_deadline = now + US(45);
    *message = "正在验证新的 WSS 地址";
}

static void reject_url(feed_session_t *session, int64_t now,
                       const char **message, const char *reason)
{
    feed_session_stop(session);
    memset(session->candidate_url, 0, sizeof(session->candidate_url));
    *message = reason;
    session->problem = NULL;
    session->retry = now;
}

static const char *feed_failure(feed_status_t status)
{
    if (status == FEED_DNS_ERROR) return "无法解析 WSS 服务器域名";
    if (status == FEED_CONNECT_ERROR) return "无法连接 WSS 服务器";
    if (status == FEED_CONNECT_TIMEOUT) return "连接服务器超时";
    if (status == FEED_TLS_ERROR) return "TLS 校验或握手失败";
    if (status == FEED_UPGRADE_ERROR) return "WebSocket 握手失败";
    if (status == FEED_LOST) return "WebSocket 连接中断";
    return "等待有效监控数据超时";
}

static void set_feed_problem(feed_session_t *session, const char *problem)
{
    if (!session->problem || strcmp(session->problem, problem)) ESP_LOGW("desk", "WSS %s", problem);
    session->problem = problem;
}

static void schedule_feed_retry(feed_session_t *session, int64_t now)
{
    unsigned seconds = session->backoff < 5 ? 1u << session->backoff++ : 30;
    session->retry = now + US(seconds) + esp_random() % 500000;
}

void feed_session_tick(feed_session_t *session, int64_t now, bool link, bool clock_ready,
                       const char *saved_url, esp_err_t (*save_url)(const char *),
                       const char **message)
{
    bool testing = session->candidate_url[0] != '\0';
    if (testing && now >= session->wss_deadline) {
        reject_url(session, now, message, !link ? "Wi-Fi 断开，未更改 WSS 地址" :
                        !clock_ready ? "设备校时失败，已保留原 WSS 地址" :
                        "新地址未返回有效监控数据，未更改 WSS 地址");
        testing = false;
    }
    if (!link || !clock_ready || (!testing && !saved_url[0])) {
        feed_session_stop(session);
        return;
    }
    if (session->running) {
        feed_sample_t sample;
        if (feed_sample(&sample)) {
            if (testing) {
                bool source_changed = strcmp(saved_url, session->candidate_url) != 0;
                esp_err_t result = save_url(session->candidate_url);
                if (result != ESP_OK) {
                    reject_url(session, now, message, "无法保存新 WSS 地址");
                    return;
                }
                if (source_changed) memset(&session->history, 0, sizeof(session->history));
                memset(session->candidate_url, 0, sizeof(session->candidate_url));
                *message = "新 WSS 地址已验证并保存";
            } else if (!session->have_sample) {
                *message = "已收到监控数据";
            }
            session->last = sample;
            fleet_history_record(&session->history, &sample.snapshot, sample.received_us);
            session->activity_dirty = true;
            session->deadline = sample.received_us + FEED_TIMEOUT_US;
            session->connection_has_sample = true;
            session->have_sample = true;
            session->backoff = 0;
            session->problem = NULL;
        }
        feed_status_t state = feed_status();
        if (state == FEED_CONNECTED && !session->connected) {
            session->connected = true;
            if (!session->connection_has_sample) session->deadline = now + FEED_TIMEOUT_US;
            session->problem = NULL;
        }
        if ((state == FEED_WAIT || state == FEED_CONNECTED) && now < session->deadline) return;
        if (state == FEED_WAIT) state = FEED_CONNECT_TIMEOUT;
        set_feed_problem(session, feed_failure(state));
        if (testing && session->candidate_url[0]) {
            reject_url(session, now, message, state == FEED_DNS_ERROR ? "新地址域名解析失败" :
                            state == FEED_CONNECT_ERROR ? "无法连接新地址" :
                            state == FEED_CONNECT_TIMEOUT ? "新地址连接超时" :
                            state == FEED_TLS_ERROR ? "新地址 TLS 校验失败" :
                            state == FEED_UPGRADE_ERROR ? "新地址 WebSocket 握手失败" :
                            state == FEED_LOST ? "新地址连接中断" :
                            "新地址未返回有效监控数据");
            return;
        }
        if (session->connection_has_sample && now >= session->fast_retry_at) {
            session->fast_retry_at = now + FEED_FAST_RETRY_INTERVAL_US;
            session->retry = now;
        } else {
            schedule_feed_retry(session, now);
        }
        feed_session_stop(session);
    }
    if (now >= session->retry && !feed_stopping()) {
        const char *url = session->candidate_url[0] ? session->candidate_url : saved_url;
        esp_err_t start_err = feed_start(url);
        if (start_err == ESP_OK) {
            session->running = true;
            session->deadline = now + FEED_TIMEOUT_US;
        } else {
            ESP_LOGW("desk", "WebSocket client start failed: %s", esp_err_to_name(start_err));
            set_feed_problem(session, "无法启动 WebSocket 客户端");
            if (session->candidate_url[0]) {
                reject_url(session, now, message, "无法启动新 WSS 连接");
            } else {
                schedule_feed_retry(session, now);
            }
        }
    }
}

feed_session_status_t feed_session_status(const feed_session_t *session, int64_t now)
{
    feed_session_status_t status = {
        .problem = session->problem,
        .age_seconds = -1,
        .connected = feed_status() == FEED_CONNECTED,
        .testing_url = session->candidate_url[0] != '\0',
    };
    if (session->have_sample) {
        int64_t age = now - session->last.received_us;
        status.snapshot = &session->last.snapshot;
        status.age_seconds = age / US(1);
        status.stale = !session->connection_has_sample || !status.connected || age >= FEED_STALE_US;
    }
    return status;
}

fleet_activity_t feed_session_activity(feed_session_t *session, int64_t now)
{
    int64_t bucket = now / FLEET_HISTORY_BUCKET_US;
    if (session->activity_dirty || bucket != session->activity_bucket) {
        session->activity = fleet_history_activity(&session->history, now);
        session->activity_bucket = bucket;
        session->activity_dirty = false;
    }
    return session->activity;
}
