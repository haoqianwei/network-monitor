#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "bootloader_random.h"
#include "driver/gpio.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#include "display.h"
#include "feed.h"
#include "feed_session.h"
#include "portal.h"

#define US(sec) ((int64_t)(sec) * 1000000)
#define CLOCK_MIN_EPOCH 1735689600 // 2025-01-01 UTC

typedef struct {
    uint32_t version;
    char ssid[33];
    char password[65];
    char url[FEED_URL_MAX + 1];
} settings_t;

typedef struct {
    settings_t saved;
    portal_state_t public;
    esp_netif_t *station;
    bool link, wifi_trial, manual_ap;
    bool sntp_initialized, clock_ready, clock_sync_delayed;
    bool wifi_config_dirty;
    uint32_t station_gateway;
    char ap_ssid[16], ap_password[12];
    char next_wifi_url[FEED_URL_MAX + 1];
    wifi_config_t trial_wifi;
    feed_session_t feed;
    int64_t wifi_retry, wifi_connect_deadline, wifi_recovery, wifi_deadline, ap_until;
    int64_t clock_check_at;
    int64_t pin_until, address_until;
    unsigned wifi_backoff, wifi_attempt_disconnects;
    const char *wifi_problem;
} app_t;

static app_t app;
static TaskHandle_t app_task;
static atomic_bool station_ip;
static atomic_bool station_ip_changed;
static atomic_uint sta_disconnects;
static atomic_uint sta_disconnect_reason;
static const char *TAG = "desk";

static esp_err_t save(const settings_t *next)
{
    nvs_handle_t nvs;
    esp_err_t error = nvs_open("desk", NVS_READWRITE, &nvs);
    if (error != ESP_OK) return error;
    error = nvs_set_blob(nvs, "settings", next, sizeof(*next));
    if (error == ESP_OK) error = nvs_commit(nvs);
    nvs_close(nvs);
    if (error == ESP_OK) app.saved = *next;
    else ESP_LOGE(TAG, "Saving configuration: %s", esp_err_to_name(error));
    return error;
}

static esp_err_t save_url(const char *url)
{
    settings_t next = app.saved;
    strcpy(next.url, url);
    esp_err_t result = save(&next);
    memset(&next, 0, sizeof(next));
    return result;
}

static void load(void)
{
    app.saved.version = 1;
    nvs_handle_t nvs;
    if (nvs_open("desk", NVS_READONLY, &nvs) != ESP_OK) return;
    settings_t value;
    size_t length = sizeof(value);
    if (nvs_get_blob(nvs, "settings", &value, &length) == ESP_OK && length == sizeof(value) &&
        value.version == 1 && memchr(value.ssid, 0, sizeof(value.ssid)) &&
        memchr(value.password, 0, sizeof(value.password)) && memchr(value.url, 0, sizeof(value.url)) &&
        (!value.url[0] || portal_valid_url(value.url))) app.saved = value;
    nvs_close(nvs);
}

static wifi_config_t wifi_settings(const char *ssid, const char *password)
{
    wifi_config_t config = {0};
    memcpy(config.sta.ssid, ssid, strlen(ssid));
    memcpy(config.sta.password, password, strlen(password));
    config.sta.threshold.authmode = *password ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    config.sta.pmf_cfg.capable = true;
    config.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    config.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    config.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    return config;
}

static void net_event(void *argument, esp_event_base_t base, int32_t id, void *data)
{
    (void)argument;
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *event = data;
        if (!event || event->esp_netif != app.station) return;
        atomic_store(&station_ip_changed, true);
        atomic_store(&station_ip, true);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        atomic_store(&station_ip, false);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *event = data;
        unsigned reason = event ? event->reason : 0;
        atomic_store(&sta_disconnect_reason, reason);
        atomic_store(&station_ip, false);
        atomic_fetch_add(&sta_disconnects, 1);
        if (reason != WIFI_REASON_ASSOC_LEAVE) ESP_LOGW(TAG, "Wi-Fi disconnected (reason=%u)", reason);
    } else {
        return;
    }
    xTaskNotifyGive(app_task);
}

static void create_ap_password(void)
{
    static const char alphabet[] = "23456789ABCDEFGHJKLMNPQRSTUVWXYZ";
    uint8_t random[10];
    bootloader_random_enable();
    esp_fill_random(random, sizeof(random));
    bootloader_random_disable();
    for (unsigned i = 0; i < sizeof(random); ++i) {
        app.ap_password[i] = alphabet[random[i] % (sizeof(alphabet) - 1)];
    }
}

static void configure_ap(void)
{
    uint8_t mac[6];
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP));
    snprintf(app.ap_ssid, sizeof(app.ap_ssid), "Desk-%02X%02X", mac[4], mac[5]);
    wifi_config_t config = {
        .ap = {.channel = 1, .authmode = WIFI_AUTH_WPA2_PSK, .max_connection = 2,
               .pmf_cfg = {.capable = true}}
    };
    config.ap.ssid_len = strlen(app.ap_ssid);
    memcpy(config.ap.ssid, app.ap_ssid, config.ap.ssid_len);
    memcpy(config.ap.password, app.ap_password, strlen(app.ap_password));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &config));
}

static void set_ap(bool enable)
{
    if (enable == app.public.ap) return;
    ESP_ERROR_CHECK(esp_wifi_set_mode(enable ? WIFI_MODE_APSTA : WIFI_MODE_STA));
    app.ap_until = 0;
    app.public.ap = enable;
    if (!enable) app.manual_ap = false;
}

static void start_wifi(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    app.station = esp_netif_create_default_wifi_sta();
    esp_netif_t *access_point = esp_netif_create_default_wifi_ap();
    configASSERT(app.station && access_point);
    esp_netif_dns_info_t dns = {.ip = {.type = ESP_IPADDR_TYPE_V4}};
    dns.ip.u_addr.ip4.addr = inet_addr("192.168.4.1");
    ESP_ERROR_CHECK(esp_netif_set_dns_info(access_point, ESP_NETIF_DNS_MAIN, &dns));
    uint8_t offer_dns = 1;
    ESP_ERROR_CHECK(esp_netif_dhcps_option(access_point, ESP_NETIF_OP_SET,
                                          ESP_NETIF_DOMAIN_NAME_SERVER,
                                          &offer_dns, sizeof(offer_dns)));
    create_ap_password();
    wifi_init_config_t initial = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&initial));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, net_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, net_event, NULL));
    configure_ap();
    app.public.ap = true;
    if (app.saved.ssid[0]) {
        wifi_config_t config = wifi_settings(app.saved.ssid, app.saved.password);
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &config));
        set_ap(false);
    }
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    esp_err_t proto = esp_wifi_set_protocol(WIFI_IF_STA,
                                          WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N);
    if (proto != ESP_OK) ESP_LOGW(TAG, "set_protocol(11bgn) failed: %s", esp_err_to_name(proto));
    esp_err_t bw = esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20);
    if (bw != ESP_OK) ESP_LOGW(TAG, "set_bandwidth(HT20) failed: %s", esp_err_to_name(bw));
    app.wifi_recovery = esp_timer_get_time() + US(90);
    app.public.message = app.public.ap ? "请选择要连接的 Wi-Fi。" : "正在连接路由器";
}

static void disconnect_wifi(void)
{
    esp_wifi_disconnect();
    atomic_store(&station_ip, false);
    app.wifi_connect_deadline = 0;
}

static void restore_wifi(int64_t now, const char *message)
{
    app.wifi_trial = false;
    app.wifi_config_dirty = true;
    app.wifi_backoff = 0;
    app.wifi_problem = NULL;
    app.next_wifi_url[0] = '\0';
    memset(&app.trial_wifi, 0, sizeof(app.trial_wifi));
    disconnect_wifi();
    app.link = false;
    app.public.ip[0] = '\0';
    app.wifi_recovery = now + US(90);
    app.wifi_retry = now + US(1);
    app.public.message = message;
    set_ap(true);
}

static void accept_command(const portal_command_t *command, int64_t now)
{
    if (command->kind == PORTAL_RECONFIGURE) {
        app.public.pin[0] = '\0';
        app.manual_ap = true;
        set_ap(true);
        app.ap_until = 0;
        app.public.message = "请扫描屏幕二维码重新配网";
    } else if (command->kind == PORTAL_WSS) {
        feed_session_begin(&app.feed, app.saved.url, command->url, now, &app.public.message);
    } else {
        feed_session_stop(&app.feed);
        app.manual_ap = true;
        set_ap(true);
        app.ap_until = 0;
        app.trial_wifi = wifi_settings(command->ssid, command->password);
        strcpy(app.next_wifi_url, command->url);
        app.wifi_trial = true;
        app.wifi_config_dirty = true;
        app.wifi_backoff = 0;
        app.wifi_problem = NULL;
        app.wifi_deadline = now + US(35);
        app.wifi_retry = now + US(1);
        disconnect_wifi();
        app.link = false;
        app.public.ip[0] = '\0';
        app.public.message = "正在验证 Wi-Fi 密码并获取 IP";
    }
}

static void got_link(int64_t now, unsigned disconnects)
{
    esp_netif_ip_info_t ip;
    if (esp_netif_get_ip_info(app.station, &ip) != ESP_OK || !ip.ip.addr) return;
    char address[sizeof(app.public.ip)];
    snprintf(address, sizeof(address), IPSTR, IP2STR(&ip.ip));
    if (app.link) {
        if (disconnects == app.wifi_attempt_disconnects && !strcmp(address, app.public.ip) &&
            ip.netmask.addr == app.public.netmask && ip.gw.addr == app.station_gateway) return;
        ESP_LOGW(TAG, "Wi-Fi network changed, restarting WSS");
        app.public.pin[0] = '\0';
    }
    strcpy(app.public.ip, address);
    app.public.netmask = ip.netmask.addr;
    app.station_gateway = ip.gw.addr;
    app.wifi_attempt_disconnects = disconnects;
    app.clock_check_at = 0;
    app.clock_sync_delayed = false;
    feed_session_restart(&app.feed, now);
    if (app.link) return;
    app.link = true;
    app.wifi_connect_deadline = 0;
    app.wifi_backoff = 0;
    app.wifi_problem = NULL;
    app.wifi_recovery = now + US(90);
    if (!app.wifi_trial) {
        if (!app.public.ap || !app.manual_ap) {
            if (app.public.ap) app.ap_until = now + US(18);
            app.public.message = "Wi-Fi 已连接";
        }
        return;
    }

    settings_t next = app.saved;
    memcpy(next.ssid, app.trial_wifi.sta.ssid, sizeof(app.trial_wifi.sta.ssid));
    next.ssid[sizeof(next.ssid) - 1] = '\0';
    memcpy(next.password, app.trial_wifi.sta.password, sizeof(app.trial_wifi.sta.password));
    next.password[sizeof(next.password) - 1] = '\0';
    esp_err_t stored = save(&next);
    memset(&next, 0, sizeof(next));
    if (stored != ESP_OK) {
        restore_wifi(now, "无法保存 Wi-Fi 配置，已恢复上次配置");
        return;
    }
    memset(&app.trial_wifi, 0, sizeof(app.trial_wifi));
    app.wifi_trial = false;
    app.manual_ap = false;
    app.ap_until = now + US(18);
    app.address_until = now + US(15);
    app.public.message = "Wi-Fi 已保存。请让手机切回原网络，并访问下方局域网地址。";
    if (app.next_wifi_url[0] && strcmp(app.next_wifi_url, app.saved.url)) {
        feed_session_begin(&app.feed, app.saved.url, app.next_wifi_url, now, &app.public.message);
    }
    memset(app.next_wifi_url, 0, sizeof(app.next_wifi_url));
}

static void schedule_wifi_retry(int64_t now)
{
    app.wifi_connect_deadline = 0;
    unsigned pause = app.wifi_backoff < 4 ? 1u << app.wifi_backoff++ : 15;
    app.wifi_retry = now + US(pause);
}

static const char *wifi_failure(unsigned reason)
{
    switch (reason) {
    case WIFI_REASON_NO_AP_FOUND:
    case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD: return "找不到 Wi-Fi，请检查名称和 2.4 GHz 信号";
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY: return "Wi-Fi 加密模式不兼容";
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT: return "Wi-Fi 认证失败，请检查密码和加密模式";
    default: return "Wi-Fi 连接失败，请检查路由器设置";
    }
}

static void try_wifi(int64_t now)
{
    if (app.wifi_connect_deadline) {
        if (atomic_load(&sta_disconnects) != app.wifi_attempt_disconnects) {
            app.wifi_problem = wifi_failure(atomic_load(&sta_disconnect_reason));
            schedule_wifi_retry(now);
        } else if (now >= app.wifi_connect_deadline) {
            ESP_LOGW(TAG, "Wi-Fi connect/DHCP stalled >20s, resetting STA");
            wifi_ap_record_t record;
            app.wifi_problem = esp_wifi_sta_get_ap_info(&record) == ESP_OK ?
                               "Wi-Fi 已关联，DHCP 分配 IP 超时" : "Wi-Fi 连接超时";
            disconnect_wifi();
            schedule_wifi_retry(now);
        }
        return;
    }
    if (now < app.wifi_retry) return;

    if (app.wifi_config_dirty) {
        wifi_config_t target = app.wifi_trial ? app.trial_wifi :
                               wifi_settings(app.saved.ssid, app.saved.password);
        esp_err_t error = esp_wifi_set_config(WIFI_IF_STA, &target);
        if (error != ESP_OK) {
            ESP_LOGW(TAG, "esp_wifi_set_config failed: %s", esp_err_to_name(error));
            app.wifi_problem = "无法应用 Wi-Fi 配置";
            schedule_wifi_retry(now);
            return;
        }
        app.wifi_config_dirty = false;
    }

    // Only a disconnect reported during this attempt consumes a retry.
    app.wifi_attempt_disconnects = atomic_load(&sta_disconnects);
    esp_err_t error = esp_wifi_connect();
    if (error != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_connect failed: %s", esp_err_to_name(error));
        app.wifi_problem = "无法启动 Wi-Fi 连接";
        schedule_wifi_retry(now);
        return;
    }
    app.wifi_connect_deadline = now + US(20);
}

static void tick_wifi(int64_t now)
{
    if (atomic_load(&station_ip)) {
        bool changed = atomic_exchange(&station_ip_changed, false);
        unsigned disconnects = atomic_load(&sta_disconnects);
        // DHCP can succeed after the application has scheduled a retry.
        if (!app.wifi_config_dirty && (changed || !app.link || disconnects != app.wifi_attempt_disconnects)) {
            got_link(now, disconnects);
        }
    } else if (app.link) {
        ESP_LOGW(TAG, "Wi-Fi link down");
        app.link = false;
        app.public.ip[0] = '\0';
        app.public.pin[0] = '\0';
        app.ap_until = 0;
        app.address_until = 0;
        app.wifi_retry = now;
        app.wifi_recovery = now + US(90);
        app.public.message = "Wi-Fi 已断开，正在重连";
        app.wifi_problem = app.public.message;
        // A lost IP can leave the station associated with its old AP.
        wifi_ap_record_t record;
        if (esp_wifi_sta_get_ap_info(&record) == ESP_OK) {
            disconnect_wifi();
            app.wifi_retry = now + US(1);
        }
        feed_session_stop(&app.feed);
    }
    if (app.wifi_trial && now >= app.wifi_deadline) {
        restore_wifi(now, app.wifi_problem ? app.wifi_problem :
                     "未能连上 Wi-Fi，请检查网络名称、密码和 2.4 GHz 信号");
    }
    if (!app.link && (app.wifi_trial || app.saved.ssid[0])) try_wifi(now);
    if (!app.link && !app.wifi_trial && now >= app.wifi_recovery && !app.public.ap) {
        ESP_LOGW(TAG, "Wi-Fi recovery timeout, enabling setup AP");
        set_ap(true);
        app.public.message = "无法连接已保存的 Wi-Fi，请重新配网";
    }
    if (app.public.ap && app.ap_until && now >= app.ap_until && app.link) set_ap(false);
}

static void clock_synchronized(struct timeval *time_value)
{
    (void)time_value;
    xTaskNotifyGive(app_task);
}

static void tick_clock(int64_t now)
{
    app.clock_ready = time(NULL) >= CLOCK_MIN_EPOCH;
    if (!app.link || now < app.clock_check_at) return;
    if (app.sntp_initialized && app.clock_check_at) {
        // Let lwIP rotate through the servers and retry on this network.
        if (!app.clock_ready && !app.clock_sync_delayed) {
            ESP_LOGW(TAG, "SNTP has not synchronized, retrying");
            app.clock_sync_delayed = true;
        }
        return;
    }

    esp_err_t error;
    if (app.sntp_initialized) {
        error = esp_netif_sntp_start();
    } else {
#if CONFIG_LWIP_SNTP_MAX_SERVERS >= 3
        esp_sntp_config_t sntp = ESP_NETIF_SNTP_DEFAULT_CONFIG_MULTIPLE(
            3, ESP_SNTP_SERVER_LIST("ntp.aliyun.com", "ntp.tencent.com", "pool.ntp.org"));
#else
        esp_sntp_config_t sntp = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
#endif
        sntp.wait_for_sync = false;
        sntp.sync_cb = clock_synchronized;
        error = esp_netif_sntp_init(&sntp);
    }
    app.clock_check_at = now + (error == ESP_OK ? US(60) : US(10));
    if (error != ESP_OK) {
        if (app.sntp_initialized) esp_netif_sntp_deinit();
        ESP_LOGW(TAG, "SNTP start failed: %s", esp_err_to_name(error));
        app.clock_sync_delayed = true;
    }
    app.sntp_initialized = error == ESP_OK;
}

static void tick_button(int64_t now)
{
#if CONFIG_DESK_BUTTON >= 0
    static bool raw, stable, armed, long_press;
    static int64_t raw_since, pressed_at;
    bool pressed = gpio_get_level(CONFIG_DESK_BUTTON) == 0;
    if (pressed != raw) {
        raw = pressed;
        raw_since = now;
    }
    if (now - raw_since < US(1) / 20) return;
    if (!raw && !armed) armed = true;
    if (raw != stable) {
        stable = raw;
        if (stable) {
            pressed_at = now;
            long_press = false;
        } else if (armed && !long_press && app.link) {
            app.address_until = now + US(12);
        }
    }
    if (!armed || !stable || long_press || now - pressed_at < US(2)) return;
    long_press = true;
    if (app.link) {
        snprintf(app.public.pin, sizeof(app.public.pin), "%06" PRIu32, esp_random() % 1000000);
        app.pin_until = now + US(180);
        app.address_until = now + US(24);
        if (app.public.ap && app.ap_until) set_ap(false);
    } else {
        app.manual_ap = true;
        set_ap(true);
    }
#else
    (void)now;
#endif
}

static void publish(int64_t now)
{
    if (app.public.pin[0] && now >= app.pin_until) app.public.pin[0] = '\0';
    feed_session_status_t feed = feed_session_status(&app.feed, now);
    bool feed_configured = app.saved.url[0] || feed.testing_url;
    app.public.sample_age = (int32_t)feed.age_seconds;
    app.public.connection = !app.link ? (app.wifi_problem ? app.wifi_problem : "Wi-Fi 未连接") :
                            !feed_configured ? "等待配置 WSS 地址" :
                            !app.clock_ready ? (app.clock_sync_delayed ? "校时超时，正在重试" : "正在同步系统时间") :
                            feed.snapshot && !feed.stale ? "正在接收实时监控数据" :
                            feed.connected ? "WSS 已连接，等待有效监控数据" :
                            feed.problem ? feed.problem :
                            "正在连接 WSS";
    app.public.busy = app.wifi_trial || feed.testing_url;
    strcpy(app.public.current_url, app.saved.url);
    portal_publish(&app.public);

    display_view_t view = {0};
    if (app.public.ap && !app.ap_until) {
        view.mode = DISPLAY_AP;
        strcpy(view.title, app.wifi_trial ? "JOINING WI-FI" : "SCAN TO SET UP");
        strcpy(view.ssid, app.ap_ssid);
        strcpy(view.password, app.ap_password);
    } else if (app.link && now < app.address_until) {
        view.mode = DISPLAY_ADDRESS;
        strcpy(view.title, app.public.pin[0] ? "LINK CONFIG" : "MANAGE IN BROWSER");
        strcpy(view.detail, app.public.ip);
        strcpy(view.password, app.public.pin);
    } else if (feed.snapshot) {
        view.mode = DISPLAY_FLEET;
        view.stale = feed.stale;
        view.reconnecting = feed.stale && !feed.connected;
        if (view.stale) view.age_seconds = (uint32_t)feed.age_seconds;
        view.fleet = *feed.snapshot;
        view.activity = feed_session_activity(&app.feed, now);
    } else {
        view.mode = DISPLAY_WAIT;
        strcpy(view.title, "DESK MONITOR");
        strcpy(view.detail, !app.link ? (app.wifi_problem ? "RETRYING WI-FI" : "CONNECTING WI-FI") :
                            !feed_configured ? "SET WSS URL" :
                            !app.clock_ready ? (app.clock_sync_delayed ? "RETRYING CLOCK" : "SYNCING CLOCK") :
                            feed.connected ? "WAITING FOR DATA" :
                            feed.problem ? "RETRYING WSS" : "CONNECTING WSS");
    }
    static display_view_t previous;
    static bool drawn;
    if (!drawn || memcmp(&view, &previous, sizeof(view))) {
        display_publish(&view);
        previous = view;
        drawn = true;
    }
}

void app_main(void)
{
    ESP_ERROR_CHECK(display_init());
#ifdef CONFIG_DESK_PANEL_TEST
    const display_view_t test = {.mode = DISPLAY_TEST};
    display_publish(&test);
    return;
#endif
    ESP_ERROR_CHECK(nvs_flash_init());
    load();
    app_task = xTaskGetCurrentTaskHandle();
    ESP_ERROR_CHECK(feed_init());
#if CONFIG_DESK_BUTTON >= 0
    const gpio_config_t key = {
        .pin_bit_mask = UINT64_C(1) << CONFIG_DESK_BUTTON, .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&key));
#endif
    start_wifi();
    tick_wifi(esp_timer_get_time());
    ESP_ERROR_CHECK(portal_start());
    for (;;) {
        int64_t now = esp_timer_get_time();
        portal_command_t command;
        if (portal_take(&command)) {
            accept_command(&command, now);
            memset(&command, 0, sizeof(command));
        }
        tick_button(now);
        tick_wifi(now);
        tick_clock(now);
        feed_session_tick(&app.feed, now, app.link, app.clock_ready, app.saved.url, save_url, &app.public.message);
        publish(esp_timer_get_time());
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
    }
}
