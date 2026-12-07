#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WS_MESSAGE_LIMIT (32 * 1024)

typedef enum { WS_MORE, WS_COMPLETE, WS_INVALID } ws_result_t;

typedef struct {
    size_t used, frame_size, frame_received;
    uint8_t opcode;
    bool text_active, frame_active;
    char data[WS_MESSAGE_LIMIT];
} ws_message_t;

void ws_message_reset(ws_message_t *message);
ws_result_t ws_message_push(ws_message_t *message, uint8_t opcode, bool fin,
                            size_t frame_size, size_t offset,
                            const char *data, size_t size);
