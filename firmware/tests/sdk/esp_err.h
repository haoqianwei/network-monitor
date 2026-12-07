#pragma once
#include <assert.h>
typedef int esp_err_t;
enum { ESP_OK, ESP_ERR_NO_MEM };
#define ESP_ERROR_CHECK(call) assert((call) == ESP_OK)
