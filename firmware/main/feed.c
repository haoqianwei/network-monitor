#include "feed.h"

#include <stdatomic.h>
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_tls_errors.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "ws_message.h"

static esp_websocket_client_handle_t client;
static QueueHandle_t stop_requests;
static QueueHandle_t latest;
static TaskHandle_t consumer;
static ws_message_t message;
static atomic_int status;
static atomic_bool stopping;
static bool reported_frame_error, reported_snapshot_error;
static const char *TAG = "feed";

static feed_status_t disconnected_reason(const esp_websocket_event_data_t *event)
{
    bool was_connected = atomic_load(&status) == FEED_CONNECTED;
    feed_status_t fallback = was_connected ? FEED_LOST : FEED_CONNECT_ERROR;
    if (!event) return fallback;
    const esp_websocket_error_codes_t *error = &event->error_handle;
    int http_status = error->esp_ws_handshake_status_code;
    if (error->error_type == WEBSOCKET_ERROR_TYPE_HANDSHAKE ||
        (http_status > 0 && http_status != 101)) return FEED_UPGRADE_ERROR;
    // The component fills TLS fields only for TCP transport errors.
    if (error->error_type != WEBSOCKET_ERROR_TYPE_TCP_TRANSPORT) return fallback;
    if (error->esp_tls_last_esp_err == ESP_ERR_ESP_TLS_CANNOT_RESOLVE_HOSTNAME) return FEED_DNS_ERROR;
    if (error->esp_tls_last_esp_err == ESP_ERR_ESP_TLS_CONNECTION_TIMEOUT) return FEED_CONNECT_TIMEOUT;
    if (error->esp_tls_cert_verify_flags || (!was_connected && error->esp_tls_stack_err)) return FEED_TLS_ERROR;
    return fallback;
}

static void handle(void *arg, esp_event_base_t base, int32_t event, void *data)
{
    (void)arg;
    (void)base;
    esp_websocket_event_data_t *chunk = data;
    if (event == WEBSOCKET_EVENT_CONNECTED) {
        ws_message_reset(&message);
        reported_frame_error = false;
        reported_snapshot_error = false;
        atomic_store(&status, FEED_CONNECTED);
    } else if (event == WEBSOCKET_EVENT_DISCONNECTED) {
        atomic_store(&status, disconnected_reason(chunk));
    } else if (event == WEBSOCKET_EVENT_CLOSED || event == WEBSOCKET_EVENT_FINISH) {
        int previous = atomic_load(&status);
        if (previous == FEED_WAIT) atomic_store(&status, FEED_CONNECT_ERROR);
        if (previous == FEED_CONNECTED) atomic_store(&status, FEED_LOST);
    } else if (event == WEBSOCKET_EVENT_DATA && chunk && chunk->data_len >= 0 &&
               chunk->payload_len >= 0 && chunk->payload_offset >= 0) {
        ws_result_t result = ws_message_push(&message, chunk->op_code, chunk->fin,
                                             chunk->payload_len, chunk->payload_offset,
                                             chunk->data_ptr, chunk->data_len);
        if (result == WS_INVALID && !reported_frame_error) {
            ESP_LOGW(TAG, "Rejected WebSocket frame (opcode=%u, payload=%d bytes, message limit=%u bytes)",
                     (unsigned)chunk->op_code, chunk->payload_len, (unsigned)WS_MESSAGE_LIMIT);
            reported_frame_error = true;
        }
        if (result != WS_COMPLETE) return;
        feed_sample_t sample;
        if (!fleet_parse(message.data, message.used, &sample.snapshot)) {
            if (!reported_snapshot_error) {
                ESP_LOGW(TAG, "Rejected monitoring snapshot (%u bytes)", (unsigned)message.used);
                reported_snapshot_error = true;
            }
            return;
        }
        sample.received_us = esp_timer_get_time();
        xQueueOverwrite(latest, &sample);
    } else {
        return;
    }
    xTaskNotifyGive(consumer);
}

static void stop_task(void *context)
{
    (void)context;
    esp_websocket_client_handle_t old_client;
    for (;;) {
        if (xQueueReceive(stop_requests, &old_client, portMAX_DELAY) != pdTRUE) continue;
        esp_websocket_client_destroy(old_client);
        xQueueReset(latest);
        atomic_store(&status, FEED_WAIT);
        atomic_store(&stopping, false);
        xTaskNotifyGive(consumer);
    }
}

esp_err_t feed_init(void)
{
    consumer = xTaskGetCurrentTaskHandle();
    stop_requests = xQueueCreate(1, sizeof(esp_websocket_client_handle_t));
    if (!stop_requests) return ESP_ERR_NO_MEM;
    latest = xQueueCreate(1, sizeof(feed_sample_t));
    if (latest && xTaskCreate(stop_task, "feed_stop", 3072, NULL, 3, NULL) == pdPASS) return ESP_OK;
    if (latest) vQueueDelete(latest);
    vQueueDelete(stop_requests);
    return ESP_ERR_NO_MEM;
}

esp_err_t feed_start(const char *url)
{
    if (client || feed_stopping()) return ESP_ERR_INVALID_STATE;
    const esp_websocket_client_config_t config = {
        .uri = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_reconnect = true,
        .network_timeout_ms = 15000,
        .buffer_size = 4096,
        .task_stack = 6144,
    };
    client = esp_websocket_client_init(&config);
    if (!client) return ESP_ERR_NO_MEM;
    esp_err_t error = esp_websocket_register_events(client, WEBSOCKET_EVENT_ANY, handle, NULL);
    if (error == ESP_OK) error = esp_websocket_client_start(client);
    if (error != ESP_OK) feed_stop();
    return error;
}

void feed_stop(void)
{
    if (!client) return;
    esp_websocket_client_handle_t old_client = client;
    client = NULL;
    // No replacement can start until the worker has drained the old callbacks.
    atomic_store(&stopping, true);
    xQueueOverwrite(stop_requests, &old_client);
}

bool feed_stopping(void)
{
    return atomic_load(&stopping);
}

feed_status_t feed_status(void)
{
    return feed_stopping() ? FEED_WAIT : atomic_load(&status);
}

bool feed_sample(feed_sample_t *sample)
{
    return xQueueReceive(latest, sample, 0) == pdTRUE;
}
