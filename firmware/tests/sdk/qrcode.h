#pragma once
#include <stdbool.h>
#include "esp_err.h"
typedef const void *esp_qrcode_handle_t;
typedef struct {
    void (*display_func)(esp_qrcode_handle_t);
    int max_qrcode_version;
    int qrcode_ecc_level;
} esp_qrcode_config_t;
#define ESP_QRCODE_CONFIG_DEFAULT() {0}
enum { ESP_QRCODE_ECC_MED = 1 };
int esp_qrcode_get_size(esp_qrcode_handle_t code);
bool esp_qrcode_get_module(esp_qrcode_handle_t code, int x, int y);
esp_err_t esp_qrcode_generate(esp_qrcode_config_t *config, const char *payload);
