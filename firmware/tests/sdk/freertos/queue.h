#pragma once
#include "FreeRTOS.h"
typedef void *QueueHandle_t;
QueueHandle_t xQueueCreate(unsigned length, size_t size);
void xQueueReceive(QueueHandle_t queue, void *value, int ticks);
void vQueueDelete(QueueHandle_t queue);
void xQueueOverwrite(QueueHandle_t queue, const void *value);
