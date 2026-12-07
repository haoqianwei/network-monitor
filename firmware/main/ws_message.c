#include "ws_message.h"

#include <string.h>

void ws_message_reset(ws_message_t *message)
{
    message->used = 0;
    message->text_active = false;
    message->frame_active = false;
}

static ws_result_t invalid(ws_message_t *message)
{
    ws_message_reset(message);
    return WS_INVALID;
}

ws_result_t ws_message_push(ws_message_t *message, uint8_t opcode, bool fin,
                            size_t frame_size, size_t offset,
                            const char *data, size_t size)
{
    if (opcode >= 8) return WS_MORE;
    if (offset == 0) {
        if (message->frame_active) return invalid(message);
        if (opcode == 1) {
            message->text_active = true;
            message->used = 0;
        } else if (opcode != 0 || !message->text_active) {
            return invalid(message);
        }
        if (frame_size > WS_MESSAGE_LIMIT - message->used) return invalid(message);
        message->frame_active = true;
        message->opcode = opcode;
        message->frame_size = frame_size;
        message->frame_received = 0;
    }

    if (!message->frame_active || opcode != message->opcode ||
        frame_size != message->frame_size || offset != message->frame_received ||
        size > frame_size - offset || (size && !data)) return invalid(message);
    if (size) memcpy(message->data + message->used, data, size);
    message->used += size;
    message->frame_received += size;
    if (message->frame_received < frame_size) return WS_MORE;
    message->frame_active = false;
    if (!fin) return WS_MORE;
    message->text_active = false;
    return WS_COMPLETE;
}
