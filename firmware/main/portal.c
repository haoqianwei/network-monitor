#include "portal.h"

#include <ctype.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "esp_http_server.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "http_parser.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"

extern const char config_html_start[] asm("_binary_config_html_start");

#define AP_IP "192.168.4.1"
#define HTTP_BODY_LIMIT 768

static SemaphoreHandle_t lock;
static QueueHandle_t commands;
static portal_state_t state;
static atomic_bool ap_enabled;
static TaskHandle_t dns_worker;
static int64_t next_pin_attempt;

typedef enum { ACCESS_NONE, ACCESS_AP, ACCESS_LAN } portal_access_t;

bool portal_valid_url(const char *url)
{
    size_t length = strlen(url);
    if (length <= 6 || length > FEED_URL_MAX || strncmp(url, "wss://", 6)) return false;
    for (size_t i = 0; i < length; ++i) {
        unsigned c = (unsigned char)url[i];
        if (c <= 32 || c >= 127 || c == '\\') return false;
    }
    struct http_parser_url parts = {0};
    if (http_parser_parse_url(url, length, 0, &parts)) return false;
    return (parts.field_set & (1 << UF_HOST)) && parts.field_data[UF_HOST].len &&
           !(parts.field_set & ((1 << UF_USERINFO) | (1 << UF_FRAGMENT))) &&
           (!(parts.field_set & (1 << UF_PORT)) || parts.port > 0);
}

static uint32_t ipv4_address(const struct sockaddr_storage *address)
{
    if (address->ss_family == AF_INET) {
        return ((const struct sockaddr_in *)address)->sin_addr.s_addr;
    }
#if LWIP_IPV6
    if (address->ss_family == AF_INET6) {
        const struct in6_addr *v6 = &((const struct sockaddr_in6 *)address)->sin6_addr;
        if (IN6_IS_ADDR_V4MAPPED(v6)) {
            uint32_t v4;
            memcpy(&v4, &v6->s6_addr[12], sizeof(v4));
            return v4;
        }
    }
#endif
    return 0;
}

static portal_state_t read_state(void)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    portal_state_t copy = state;
    xSemaphoreGive(lock);
    return copy;
}

static portal_access_t access_from(httpd_req_t *request, const portal_state_t *current)
{
    int fd = httpd_req_to_sockfd(request);
    struct sockaddr_storage local, peer;
    socklen_t local_len = sizeof(local), peer_len = sizeof(peer);
    if (getsockname(fd, (struct sockaddr *)&local, &local_len) != 0 ||
        getpeername(fd, (struct sockaddr *)&peer, &peer_len) != 0) return ACCESS_NONE;

    uint32_t destination = ipv4_address(&local);
    uint32_t source = ipv4_address(&peer);
    if (!destination || !source) return ACCESS_NONE;
    if (current->ap && destination == inet_addr(AP_IP) &&
        (source & inet_addr("255.255.255.0")) == inet_addr("192.168.4.0")) return ACCESS_AP;
    if (current->ip[0] && current->netmask && destination == inet_addr(current->ip) &&
        (source & current->netmask) == (destination & current->netmask)) return ACCESS_LAN;
    return ACCESS_NONE;
}

static bool valid_origin(httpd_req_t *request, const char *ip, bool writing)
{
    char host[24], explicit_port[24];
    snprintf(explicit_port, sizeof(explicit_port), "%s:80", ip);
    if (httpd_req_get_hdr_value_str(request, "Host", host, sizeof(host)) != ESP_OK ||
        (strcmp(ip, host) && strcmp(explicit_port, host))) return false;
    if (!writing || !httpd_req_get_hdr_value_len(request, "Origin")) return true;

    char origin[32], base[32], with_port[32];
    snprintf(base, sizeof(base), "http://%s", ip);
    snprintf(with_port, sizeof(with_port), "http://%s", explicit_port);
    return httpd_req_get_hdr_value_str(request, "Origin", origin, sizeof(origin)) == ESP_OK &&
           (!strcmp(origin, base) || !strcmp(origin, with_port));
}

static esp_err_t reply(httpd_req_t *request, const char *status, const char *message)
{
    httpd_resp_set_status(request, status);
    httpd_resp_set_type(request, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_sendstr(request, message);
}

static esp_err_t page(httpd_req_t *request)
{
    portal_state_t copy = read_state();
    portal_access_t access = access_from(request, &copy);
    if (access == ACCESS_AP &&
        (strcmp(request->uri, "/") || !valid_origin(request, AP_IP, false))) {
        httpd_resp_set_status(request, "302 Found");
        httpd_resp_set_hdr(request, "Location", "http://" AP_IP "/");
        return httpd_resp_send(request, NULL, 0);
    }
    if (access == ACCESS_NONE || (access == ACCESS_LAN && !valid_origin(request, copy.ip, false))) {
        return reply(request, "403 Forbidden", "请在同一局域网使用设备 IP 访问");
    }
    if (strcmp(request->uri, "/")) return reply(request, "404 Not Found", "页面不存在");
    httpd_resp_set_type(request, "text/html; charset=utf-8");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_sendstr(request, config_html_start);
}

static esp_err_t get_status(httpd_req_t *request)
{
    portal_state_t copy = read_state();
    portal_access_t access = access_from(request, &copy);
    bool ap = access == ACCESS_AP;
    if (access == ACCESS_NONE || !valid_origin(request, ap ? AP_IP : copy.ip, false)) {
        return reply(request, "403 Forbidden", "请在同一局域网使用设备 IP 访问");
    }

    cJSON *json = cJSON_CreateObject();
    if (!json) return reply(request, "503 Service Unavailable", "内存不足");
    const char *query = strchr(copy.current_url, '?');
    if (query) copy.current_url[query - copy.current_url] = '\0';
    wifi_ap_record_t record;
    int rssi = copy.ip[0] && esp_wifi_sta_get_ap_info(&record) == ESP_OK ? record.rssi : 0;
    bool ok = cJSON_AddBoolToObject(json, "setup", ap) &&
              cJSON_AddBoolToObject(json, "ready", ap || copy.pin[0]) &&
              cJSON_AddBoolToObject(json, "busy", copy.busy) &&
              cJSON_AddStringToObject(json, "ip", copy.ip) &&
              cJSON_AddStringToObject(json, "url", copy.current_url) &&
              cJSON_AddStringToObject(json, "message", copy.message ? copy.message : "") &&
              cJSON_AddStringToObject(json, "connection", copy.connection ? copy.connection : "") &&
              cJSON_AddNumberToObject(json, "rssi", rssi) &&
              cJSON_AddNumberToObject(json, "sampleAge", copy.sample_age);
    char *encoded = ok ? cJSON_PrintUnformatted(json) : NULL;
    cJSON_Delete(json);
    if (!encoded) return reply(request, "503 Service Unavailable", "内存不足");
    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    esp_err_t result = httpd_resp_sendstr(request, encoded);
    cJSON_free(encoded);
    return result;
}

static const char *field(cJSON *json, const char *key)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(json, key);
    return cJSON_IsString(item) ? item->valuestring : "";
}

static bool valid_wifi(const char *ssid, const char *password)
{
    size_t ssid_len = strlen(ssid), pass_len = strlen(password);
    if (ssid_len < 1 || ssid_len > 32 || pass_len > 64 || (pass_len && pass_len < 8)) return false;
    if (pass_len == 64) {
        for (size_t i = 0; i < pass_len; ++i) {
            if (!isxdigit((unsigned char)password[i])) return false;
        }
    }
    return true;
}

static esp_err_t submit(httpd_req_t *request)
{
    portal_state_t copy = read_state();
    portal_access_t access = access_from(request, &copy);
    bool ap = access == ACCESS_AP;
    if (access == ACCESS_NONE || !valid_origin(request, ap ? AP_IP : copy.ip, true)) {
        return reply(request, "403 Forbidden", "请在同一局域网使用设备 IP 修改配置");
    }
    char body[HTTP_BODY_LIMIT + 1];
    char content_type[32];
    if (httpd_req_get_hdr_value_str(request, "Content-Type", content_type, sizeof(content_type)) != ESP_OK ||
        strcmp(content_type, "application/json")) {
        return reply(request, "415 Unsupported Media Type", "需要 JSON 配置");
    }
    if (!request->content_len || request->content_len > HTTP_BODY_LIMIT) {
        return reply(request, "400 Bad Request", "配置大小无效");
    }
    size_t received = 0;
    while (received < request->content_len) {
        int length = httpd_req_recv(request, body + received, request->content_len - received);
        if (length <= 0) return ESP_FAIL;
        received += length;
    }
    body[received] = '\0';
    cJSON *json = cJSON_ParseWithLengthOpts(body, received + 1, NULL, true);
    memset(body, 0, sizeof(body));
    if (!cJSON_IsObject(json)) {
        cJSON_Delete(json);
        return reply(request, "400 Bad Request", "配置格式无效");
    }
    const char *action = field(json, "action"), *url = field(json, "url");
    const char *ssid = field(json, "ssid"), *password = field(json, "password");
    const char *pin = field(json, "pin");
    portal_command_t command = {0};
    bool valid = false;
    if (!strcmp(action, "wifi") && ap) {
        command.kind = PORTAL_WIFI;
        valid = valid_wifi(ssid, password) && (!url[0] || portal_valid_url(url));
        if (valid) {
            strcpy(command.ssid, ssid);
            strcpy(command.password, password);
            strcpy(command.url, url);
        }
    } else if (!strcmp(action, "wss") && !ap) {
        command.kind = PORTAL_WSS;
        valid = portal_valid_url(url);
        if (valid) strcpy(command.url, url);
    } else if (!strcmp(action, "reconfigure") && !ap) {
        command.kind = PORTAL_RECONFIGURE;
        valid = true;
    }

    const char *status = "400 Bad Request", *message = "请检查 Wi-Fi 和 WSS 地址";
    if (valid) {
        xSemaphoreTake(lock, portMAX_DELAY);
        int64_t now = esp_timer_get_time();
        if (!ap && (!state.pin[0] || now < next_pin_attempt || strcmp(pin, state.pin))) {
            if (state.pin[0] && now >= next_pin_attempt) next_pin_attempt = now + 1000000;
            status = "403 Forbidden";
            message = "请长按设备按键，输入屏上配对码";
        } else if (state.busy || (ap && !state.ap) ||
            (!ap && (strcmp(copy.ip, state.ip) || copy.netmask != state.netmask)) ||
            xQueueSend(commands, &command, 0) != pdTRUE) {
            status = "409 Conflict";
            message = "设备正在应用配置，请稍后再试";
        } else {
            state.busy = true;
            state.message = "正在应用配置";
            status = "202 Accepted";
            message = "已收到，正在应用配置";
        }
        xSemaphoreGive(lock);
    }
    if (password[0]) memset((void *)password, 0, strlen(password));
    memset(&command, 0, sizeof(command));
    cJSON_Delete(json);
    return reply(request, status, message);
}

static int dns_response(uint8_t *packet, int length, size_t capacity)
{
    if (length < 17 || (packet[2] & 0x80) || packet[4] != 0 || packet[5] != 1) return 0;
    int pos = 12;
    while (pos < length && packet[pos]) {
        unsigned label = packet[pos++];
        if (label > 63 || label > length - pos) return 0;
        pos += label;
    }
    if (pos + 5 > length) return 0;
    const uint8_t *question = packet + pos + 1;
    bool address = question[0] == 0 && (question[1] == 1 || question[1] == 255) &&
                   question[2] == 0 && question[3] == 1;
    int end = pos + 5;
    static const uint8_t answer[] = {0xc0, 0x0c, 0, 1, 0, 1, 0, 0, 0, 0, 0, 4, 192, 168, 4, 1};
    if (address && (size_t)end + sizeof(answer) > capacity) return 0;
    packet[2] = 0x84 | (packet[2] & 1);
    packet[3] = 0;
    memset(packet + 6, 0, 6);
    if (address) {
        packet[7] = 1;
        memcpy(packet + end, answer, sizeof(answer));
        end += sizeof(answer);
    }
    return end;
}

static void dns_task(void *context)
{
    (void)context;
    int fd = -1;
    uint8_t packet[512];
    for (;;) {
        if (!atomic_load(&ap_enabled)) {
            if (fd >= 0) close(fd);
            fd = -1;
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        if (fd < 0) {
            fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            struct sockaddr_in local = {.sin_family = AF_INET, .sin_port = htons(53),
                                        .sin_addr.s_addr = inet_addr(AP_IP)};
            struct timeval timeout = {.tv_sec = 0, .tv_usec = 250000};
            if (fd < 0 || bind(fd, (struct sockaddr *)&local, sizeof(local)) < 0 ||
                setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0) {
                if (fd >= 0) close(fd);
                fd = -1;
                vTaskDelay(pdMS_TO_TICKS(250));
                continue;
            }
        }
        struct sockaddr_in peer;
        socklen_t peer_len = sizeof(peer);
        int length = recvfrom(fd, packet, sizeof(packet), 0, (struct sockaddr *)&peer, &peer_len);
        if (length <= 0) continue;
        int answer_len = dns_response(packet, length, sizeof(packet));
        if (answer_len) sendto(fd, packet, answer_len, 0, (struct sockaddr *)&peer, peer_len);
    }
}

esp_err_t portal_start(void)
{
    commands = xQueueCreate(1, sizeof(portal_command_t));
    lock = xSemaphoreCreateMutex();
    if (!commands || !lock) return ESP_ERR_NO_MEM;
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.uri_match_fn = httpd_uri_match_wildcard;
    config.lru_purge_enable = true;
    config.recv_wait_timeout = 3;
    config.send_wait_timeout = 3;
    config.stack_size = 6144;
    httpd_handle_t server = NULL;
    ESP_ERROR_CHECK(httpd_start(&server, &config));
    const httpd_uri_t handlers[] = {
        {.uri = "/api/status", .method = HTTP_GET, .handler = get_status},
        {.uri = "/api/config", .method = HTTP_POST, .handler = submit},
        {.uri = "/*", .method = HTTP_GET, .handler = page},
    };
    for (unsigned i = 0; i < sizeof(handlers) / sizeof(handlers[0]); ++i) {
        ESP_ERROR_CHECK(httpd_register_uri_handler(server, &handlers[i]));
    }
    return xTaskCreate(dns_task, "portal_dns", 3072, NULL, 3, &dns_worker) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

void portal_publish(const portal_state_t *value)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    if (strcmp(value->pin, state.pin)) next_pin_attempt = 0;
    state = *value;
    if (uxQueueMessagesWaiting(commands)) {
        state.busy = true;
        state.message = "正在应用配置";
    }
    bool was_enabled = atomic_exchange(&ap_enabled, value->ap);
    if (value->ap && !was_enabled) xTaskNotifyGive(dns_worker);
    xSemaphoreGive(lock);
}

bool portal_take(portal_command_t *command)
{
    return xQueueReceive(commands, command, 0) == pdTRUE;
}
