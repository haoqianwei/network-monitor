#include "display.h"

#include <stdio.h>
#include <string.h>
#include "esp_attr.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "qrcode.h"

#include "font5x7.h"
#include "font_readable.h"
#include "panel.h"

#define RGB(r, g, b) (uint16_t)((((r) & 0xf8) << 8) | (((g) & 0xfc) << 3) | ((b) >> 3))

static const uint16_t bg = RGB(11, 17, 20), divider = RGB(48, 59, 66), white = RGB(246, 244, 234);
static const uint16_t muted = RGB(160, 174, 177), inactive = RGB(131, 144, 151);
static const uint16_t rx = RGB(165, 197, 255), tx = RGB(213, 250, 147);
static const uint16_t good = RGB(167, 234, 174), warning = RGB(255, 208, 138);
static const uint16_t danger = RGB(255, 145, 125);

static DMA_ATTR uint16_t pixels[2][PANEL_WIDTH * PANEL_STRIP];
_Static_assert(sizeof(pixels) <= 8 * 1024, "Display DMA buffers exceed 8 KiB");

static QueueHandle_t views;
static unsigned buffer;
static int clip_start, clip_end;
static int qr_size;
static uint64_t qr_rows[33];

typedef enum { FONT_COMPACT, FONT_LABEL, FONT_LARGE, FONT_VALUE } face_t;

typedef struct {
    const uint16_t *glyphs;
    uint8_t height;
} bitmap_font_t;

static const bitmap_font_t fonts[] = {
    [FONT_COMPACT] = {&font5x7[0][0], 8},
    [FONT_LABEL] = {&font6x10[0][0], 10},
    [FONT_LARGE] = {&font10x20[0][0], 20},
    [FONT_VALUE] = {&font7x13b[0][0], 13},
};

enum {
    LEFT = 8,
    RIGHT = 120,
    MAIN_TOP = 22,
    DETAIL_TOP = 88,
    ACTIVITY_TOP = 104,
    TODAY_TOP = 132,
};

typedef struct {
    fleet_quantity_t tx, rx, top, day_tx, day_rx, day_total;
    uint32_t age;
    const char *age_unit;
} fleet_text_t;

static int min(int a, int b) { return a < b ? a : b; }
static int max(int a, int b) { return a > b ? a : b; }

static void box(int x, int y, int width, int height, uint16_t color)
{
    int left = max(0, x), right = min(PANEL_WIDTH, x + width);
    int first = max(clip_start, y), end = min(clip_end, y + height);
    uint16_t wire_color = __builtin_bswap16(color);
    for (int row = first; row < end; ++row) {
        uint16_t *line = pixels[buffer] + (row - clip_start) * PANEL_WIDTH;
        for (int column = left; column < right; ++column) line[column] = wire_color;
    }
}

static const uint16_t *glyph(char ch, const bitmap_font_t *font)
{
    unsigned c = (unsigned char)ch;
    return font->glyphs + ((c >= 32 && c <= 126 ? c : '?') - 32) * font->height;
}

static void glyph_bounds(const uint16_t *bits, int height, int *left, int *right)
{
    unsigned columns = 0;
    for (int i = 0; i < height; ++i) columns |= bits[i];
    *left = 0;
    *right = 2;
    if (columns) {
        *left = __builtin_ctz(columns);
        *right = 31 - __builtin_clz(columns);
    }
}

static int char_width(char ch, face_t face)
{
    const bitmap_font_t *font = &fonts[face];
    int left, right;
    glyph_bounds(glyph(ch, font), font->height, &left, &right);
    return right - left + 2;
}

static int text_width(const char *value, face_t face)
{
    int width = 0;
    for (; *value; ++value) width += char_width(*value, face);
    return width ? width - 1 : 0;
}

static void scaled_text(int x, int y, const char *value, face_t face, int scale, uint16_t color)
{
    const bitmap_font_t *font = &fonts[face];
    int first = max(y, clip_start), end = min(y + font->height * scale, clip_end);
    if (first >= end) return;
    uint16_t wire_color = __builtin_bswap16(color);
    for (; *value; ++value) {
        const uint16_t *bits = glyph(*value, font);
        int left, right;
        glyph_bounds(bits, font->height, &left, &right);
        for (int row = first; row < end; ++row) {
            uint16_t *line = pixels[buffer] + (row - clip_start) * PANEL_WIDTH;
            unsigned ink = bits[(row - y) / scale] >> left;
            for (; ink; ink &= ink - 1) {
                int column = x + __builtin_ctz(ink) * scale;
                int stop = min(PANEL_WIDTH, column + scale);
                for (int pixel = max(0, column); pixel < stop; ++pixel) line[pixel] = wire_color;
            }
        }
        x += (right - left + 2) * scale;
    }
}

static void text(int x, int y, const char *value, face_t face, uint16_t color)
{
    scaled_text(x, y, value, face, 1, color);
}

static void right_text(int right, int y, const char *value, uint16_t color)
{
    text(right - text_width(value, FONT_LABEL), y, value, FONT_LABEL, color);
}

static void center_text(int center, int y, const char *value, uint16_t color)
{
    text(center - text_width(value, FONT_LABEL) / 2, y, value, FONT_LABEL, color);
}

static void name_text(int x, int y, const char *name, int width, face_t face, int scale, uint16_t color)
{
    width /= scale;
    if (text_width(name, face) <= width) {
        scaled_text(x, y, name, face, scale, color);
        return;
    }
    char abbreviated[FLEET_NAME_BYTES + 2];
    size_t len = 0;
    int dots = text_width("..", face);
    int room = width - dots;
    while (name[len] && len < sizeof(abbreviated) - 3 && char_width(name[len], face) <= room) {
        room -= char_width(name[len], face);
        abbreviated[len] = name[len];
        ++len;
    }
    if (width < dots) return;
    memcpy(abbreviated + len, "..", 3);
    scaled_text(x, y, abbreviated, face, scale, color);
}

static fleet_quantity_t quantity(uint64_t value, bool per_second, bool known)
{
    return known ? fleet_quantity(value, per_second) : (fleet_quantity_t){.number = "--", .unit = ""};
}

static void quantity_text(char *out, size_t capacity, fleet_quantity_t value)
{
    snprintf(out, capacity, "%s%s%s", value.number, value.unit[0] ? " " : "", value.unit);
}

static fleet_text_t format_fleet(const display_view_t *view)
{
    const fleet_snapshot_t *f = &view->fleet;
    uint64_t total = f->day_tx > UINT64_MAX - f->day_rx ? UINT64_MAX : f->day_tx + f->day_rx;
    fleet_text_t values = {
        .tx = quantity(f->tx, true, f->tx_known),
        .rx = quantity(f->rx, true, f->rx_known),
        .top = quantity(f->top_tx, true, f->top_tx > 0),
        .day_tx = quantity(f->day_tx, false, f->day_tx_known),
        .day_rx = quantity(f->day_rx, false, f->day_rx_known),
        .day_total = quantity(total, false, f->day_tx_known && f->day_rx_known),
        .age = view->age_seconds,
        .age_unit = "SEC AGO",
    };
    if (values.age >= 86400) {
        values.age /= 86400;
        values.age_unit = "DAYS AGO";
    } else if (values.age >= 3600) {
        values.age /= 3600;
        values.age_unit = "HR AGO";
    } else if (values.age >= 60) {
        values.age /= 60;
        values.age_unit = "MIN AGO";
    }
    return values;
}

static void header(const display_view_t *view)
{
    const fleet_snapshot_t *f = &view->fleet;
    const char *status = view->stale ? "STALE" : "LIVE";
    uint16_t status_color = view->stale ? warning : good;
    uint16_t count_color = view->stale ? inactive : f->online < f->total ? danger : white;
    int status_dot = RIGHT - text_width(status, FONT_LABEL) - 7;
    char count[24];
    snprintf(count, sizeof(count), "%lu/%lu", (unsigned long)f->online, (unsigned long)f->total);
    face_t face = text_width(count, FONT_VALUE) < status_dot - LEFT ? FONT_VALUE : FONT_COMPACT;
    int label_x = LEFT + text_width(count, face) + 6;
    const char *label = label_x + text_width("ONLINE", FONT_LABEL) + 4 <= status_dot ? "ONLINE" : "ON";
    if (label_x - 6 < status_dot) {
        text(LEFT, face == FONT_VALUE ? 5 : 8, count, face, count_color);
        if (label_x + text_width(label, FONT_LABEL) + 4 <= status_dot) text(label_x, 7, label, FONT_LABEL, muted);
    }
    box(status_dot, 11, 4, 4, status_color);
    right_text(RIGHT, 7, status, status_color);
    box(LEFT, MAIN_TOP - 1, RIGHT - LEFT, 1, divider);
}

static void main_readout(const display_view_t *view, const fleet_text_t *values)
{
    const fleet_snapshot_t *f = &view->fleet;
    if (view->stale) {
        char age[12];
        snprintf(age, sizeof(age), "%lu", (unsigned long)values->age);
        int unit_width = text_width(values->age_unit, FONT_LABEL);
        int scale = 2 * text_width(age, FONT_LARGE) + unit_width + 4 <= RIGHT - LEFT ? 2 : 1;
        text(LEFT, 27, "LAST SAMPLE", FONT_LABEL, warning);
        scaled_text(LEFT, scale == 2 ? 34 : 44, age, FONT_LARGE, scale, warning);
        right_text(RIGHT, 57, values->age_unit, warning);
        text(LEFT, 75, view->reconnecting ? "RECONNECTING" : "WAITING FOR DATA", FONT_LABEL, muted);
        return;
    }

    if (f->online < f->total) {
        const char *name = f->offline_name[0] ? f->offline_name : "--";
        int scale = 2 * text_width(name, FONT_VALUE) <= RIGHT - LEFT ? 2 : 1;
        text(LEFT, 27, "NODE OFFLINE", FONT_LABEL, danger);
        name_text(LEFT, scale == 2 ? 44 : 51, name, RIGHT - LEFT, FONT_VALUE, scale, danger);
        uint32_t more = f->total - f->online - 1;
        if (more) {
            char additional[24];
            snprintf(additional, sizeof(additional), "+%lu OFFLINE", (unsigned long)more);
            text(LEFT, 75, additional, FONT_LABEL, muted);
        }
        return;
    }

    text(LEFT, 27, "TX NOW", FONT_LABEL, tx);
    scaled_text(LEFT, 34, values->tx.number, FONT_LARGE, 2, white);
    right_text(RIGHT, 57, values->tx.unit, tx);
    text(LEFT, 76, "TOP", FONT_COMPACT, tx);
    if (f->top_tx) {
        char rate[26];
        quantity_text(rate, sizeof(rate), values->top);
        int rate_start = RIGHT - text_width(rate, FONT_COMPACT);
        name_text(27, 76, f->top_name, rate_start - 3 - 27, FONT_COMPACT, 1, muted);
        text(rate_start, 76, rate, FONT_COMPACT, muted);
    } else {
        text(27, 76, f->online && f->tx_known ? "IDLE" : "--", FONT_COMPACT, muted);
    }
}

static void detail(const display_view_t *view, const fleet_text_t *values)
{
    box(LEFT, DETAIL_TOP, RIGHT - LEFT, 1, divider);
    if (!view->stale && view->fleet.online == view->fleet.total) {
        char rate[26];
        quantity_text(rate, sizeof(rate), values->rx);
        text(LEFT, 93, "RX NOW", FONT_LABEL, rx);
        text(RIGHT - text_width(rate, FONT_VALUE), 90, rate, FONT_VALUE, white);
        return;
    }

    uint16_t ink = view->stale ? inactive : white;
    bool shared_unit = !strcmp(values->tx.unit, values->rx.unit);
    int row = shared_unit ? 94 : 89;
    text(LEFT, row, "TX", FONT_COMPACT, view->stale ? inactive : tx);
    text(22, row, values->tx.number, FONT_COMPACT, ink);
    text(53, row, "RX", FONT_COMPACT, view->stale ? inactive : rx);
    text(67, row, values->rx.number, FONT_COMPACT, ink);
    if (shared_unit) {
        text(RIGHT - text_width(values->tx.unit, FONT_COMPACT), row, values->tx.unit, FONT_COMPACT, muted);
    } else {
        text(22, 96, values->tx.unit, FONT_COMPACT, muted);
        text(67, 96, values->rx.unit, FONT_COMPACT, muted);
    }
}

static void activity_lane(int y, const char *label, const uint8_t *levels, const uint16_t *palette)
{
    text(LEFT, y - 2, label, FONT_COMPACT, palette[5]);
    for (int column = 0; column < FLEET_HISTORY_CELLS; ++column) {
        int x = 25 + column * 4;
        if (levels[column]) box(x, y, 3, 5, palette[levels[column]]);
        else box(x, y + 2, 3, 1, divider);
    }
}

static void activity(const display_view_t *view)
{
    static const uint16_t tx_palette[] = {
        0, RGB(34, 49, 40), RGB(67, 86, 55), RGB(113, 131, 73), RGB(173, 195, 111), RGB(213, 250, 147)
    };
    static const uint16_t rx_palette[] = {
        0, RGB(35, 44, 59), RGB(56, 75, 106), RGB(81, 108, 148), RGB(117, 152, 205), RGB(165, 197, 255)
    };
    static const uint16_t stale_palette[] = {
        0, RGB(32, 39, 43), RGB(45, 54, 58), RGB(60, 72, 77), RGB(81, 96, 102), RGB(101, 116, 121)
    };
    text(RIGHT - text_width("30s", FONT_COMPACT), 105, "30s", FONT_COMPACT, muted);
    activity_lane(114, "TX", view->activity.tx, view->stale ? stale_palette : tx_palette);
    activity_lane(122, "RX", view->activity.rx, view->stale ? stale_palette : rx_palette);
}

static void today(const display_view_t *view, const fleet_text_t *values)
{
    uint16_t ink = view->stale ? inactive : white;
    char total[26], uploaded[26], downloaded[26];
    quantity_text(total, sizeof(total), values->day_total);
    quantity_text(uploaded, sizeof(uploaded), values->day_tx);
    quantity_text(downloaded, sizeof(downloaded), values->day_rx);
    face_t upload_face = text_width(uploaded, FONT_LABEL) <= 42 ? FONT_LABEL : FONT_COMPACT;
    face_t download_face = text_width(downloaded, FONT_LABEL) <= 42 ? FONT_LABEL : FONT_COMPACT;
    box(LEFT, TODAY_TOP, RIGHT - LEFT, 1, divider);
    text(LEFT, 136, "TODAY", FONT_LABEL, muted);
    text(RIGHT - text_width(total, FONT_VALUE), 133, total, FONT_VALUE, ink);
    text(LEFT, 149, "TX", FONT_COMPACT, view->stale ? inactive : tx);
    text(22, upload_face == FONT_LABEL ? 148 : 149, uploaded, upload_face, ink);
    text(67, 149, "RX", FONT_COMPACT, view->stale ? inactive : rx);
    text(RIGHT - text_width(downloaded, download_face), download_face == FONT_LABEL ? 148 : 149,
         downloaded, download_face, ink);
}

static void capture_qr(esp_qrcode_handle_t code)
{
    qr_size = esp_qrcode_get_size(code);
    if (qr_size <= 0 || (size_t)qr_size > sizeof(qr_rows) / sizeof(qr_rows[0])) {
        qr_size = 0;
        return;
    }
    for (int y = 0; y < qr_size; ++y) {
        qr_rows[y] = 0;
        for (int x = 0; x < qr_size; ++x) {
            if (esp_qrcode_get_module(code, x, y)) qr_rows[y] |= UINT64_C(1) << x;
        }
    }
}

static void setup_qr(const display_view_t *view)
{
    char payload[64];
    snprintf(payload, sizeof(payload), "WIFI:T:WPA;S:%s;P:%s;;", view->ssid, view->password);
    esp_qrcode_config_t config = ESP_QRCODE_CONFIG_DEFAULT();
    config.display_func = capture_qr;
    config.max_qrcode_version = 4;
    config.qrcode_ecc_level = ESP_QRCODE_ECC_MED;
    qr_size = 0;
    if (esp_qrcode_generate(&config, payload) != ESP_OK) {
        ESP_LOGW("screen", "Wi-Fi QR unavailable");
    }
}

static void setup_screen(const display_view_t *view)
{
    center_text(64, 2, view->title, tx);
    if (qr_size) {
        int scale = min(3, PANEL_WIDTH / (qr_size + 8));
        int size = (qr_size + 8) * scale;
        int left = (PANEL_WIDTH - size) / 2, top = 14;
        box(left, top, size, size, white);
        for (int y = 0; y < qr_size; ++y) {
            int line = top + (y + 4) * scale;
            if (line >= clip_end || line + scale <= clip_start) continue;
            for (int x = 0; x < qr_size; ++x) {
                if (qr_rows[y] & (UINT64_C(1) << x)) box(left + (x + 4) * scale, line, scale, scale, 0);
            }
        }
    }
    center_text(64, 138, "192.168.4.1", white);
    char credentials[32];
    snprintf(credentials, sizeof(credentials), "%s %s", view->ssid, view->password);
    face_t face = text_width(credentials, FONT_LABEL) <= 124 ? FONT_LABEL : FONT_COMPACT;
    text(64 - text_width(credentials, face) / 2, 150, credentials, face, muted);
}

static void render_rows(const display_view_t *view, const fleet_text_t *values, int first, int last)
{
    for (int y = first; y < last; y += PANEL_STRIP) {
        clip_start = y;
        clip_end = min(last, y + PANEL_STRIP);
        box(0, y, PANEL_WIDTH, clip_end - y, bg);
        if (view->mode == DISPLAY_FLEET) {
            if (y < MAIN_TOP) header(view);
            if (y < DETAIL_TOP && clip_end > MAIN_TOP) main_readout(view, values);
            if (y < ACTIVITY_TOP && clip_end > DETAIL_TOP) detail(view, values);
            if (y < TODAY_TOP && clip_end > ACTIVITY_TOP) activity(view);
            if (clip_end > TODAY_TOP) today(view, values);
        } else if (view->mode == DISPLAY_AP) {
            setup_screen(view);
        } else if (view->mode == DISPLAY_TEST) {
            for (int i = 0; i < 4; ++i) {
                const uint16_t colors[] = {RGB(255, 0, 0), RGB(0, 255, 0), RGB(0, 0, 255), white};
                box(1, 1 + i * 39, 126, 39, colors[i]);
            }
            box(0, 0, PANEL_WIDTH, 1, white);
            box(0, 159, PANEL_WIDTH, 1, white);
            box(0, 0, 1, PANEL_HEIGHT, white);
            box(127, 0, 1, PANEL_HEIGHT, white);
        } else {
            center_text(64, 48, view->title, good);
            if (text_width(view->detail, FONT_LABEL) <= 120) center_text(64, 69, view->detail, white);
            if (view->mode == DISPLAY_ADDRESS && view->password[0]) {
                text((128 - text_width(view->password, FONT_LARGE)) / 2,
                     89, view->password, FONT_LARGE, tx);
                center_text(64, 116, "Enter PIN on phone", muted);
            }
        }
        panel_send(y, clip_end - y, pixels[buffer]);
        buffer ^= 1;
    }
}

static bool quantity_changed(const fleet_quantity_t *now, const fleet_quantity_t *old)
{
    return strcmp(now->number, old->number) || strcmp(now->unit, old->unit);
}

static void render_change(const display_view_t *view, const fleet_text_t *values,
                          const display_view_t *previous, const fleet_text_t *old_values)
{
    const fleet_snapshot_t *now = &view->fleet, *old = &previous->fleet;
    if (view->mode != previous->mode || view->stale != previous->stale) {
        if (view->mode == DISPLAY_AP) setup_qr(view);
        render_rows(view, values, 0, PANEL_HEIGHT);
        return;
    }
    if (view->mode != DISPLAY_FLEET) {
        bool credentials_changed = strcmp(view->ssid, previous->ssid) || strcmp(view->password, previous->password);
        if (view->mode == DISPLAY_AP && credentials_changed) setup_qr(view);
        if (credentials_changed || strcmp(view->title, previous->title) || strcmp(view->detail, previous->detail)) {
            render_rows(view, values, 0, PANEL_HEIGHT);
        }
        return;
    }
    uint32_t offline = now->total - now->online;
    uint32_t old_offline = old->total - old->online;
    bool tx_changed = quantity_changed(&values->tx, &old_values->tx);
    bool main_changed;
    if (view->stale) {
        main_changed = values->age != old_values->age || strcmp(values->age_unit, old_values->age_unit) ||
                       view->reconnecting != previous->reconnecting;
    } else if (offline) {
        main_changed = offline != old_offline || strcmp(now->offline_name, old->offline_name);
    } else {
        main_changed = old_offline || tx_changed || quantity_changed(&values->top, &old_values->top) ||
                       strcmp(now->top_name, old->top_name) || (!!now->online != !!old->online);
    }
    const bool changed[] = {
        now->online != old->online || now->total != old->total,
        main_changed,
        !!offline != !!old_offline || quantity_changed(&values->rx, &old_values->rx) ||
            ((view->stale || offline) && tx_changed),
        memcmp(&view->activity, &previous->activity, sizeof(view->activity)) != 0,
        quantity_changed(&values->day_tx, &old_values->day_tx) ||
            quantity_changed(&values->day_rx, &old_values->day_rx) ||
            quantity_changed(&values->day_total, &old_values->day_total),
    };
    const int boundaries[] = {0, MAIN_TOP, DETAIL_TOP, ACTIVITY_TOP, TODAY_TOP, PANEL_HEIGHT};
    const size_t regions = sizeof(changed) / sizeof(changed[0]);
    for (size_t region = 0; region < regions;) {
        size_t start = region++;
        if (!changed[start]) continue;
        while (region < regions && changed[region]) ++region;
        render_rows(view, values, boundaries[start], boundaries[region]);
    }
}

static void display_task(void *context)
{
    (void)context;
    ESP_ERROR_CHECK(panel_init());
    display_view_t previous = {.mode = (display_mode_t)-1}, view;
    fleet_text_t previous_values = {0};
    for (;;) {
        xQueueReceive(views, &view, portMAX_DELAY);
        fleet_text_t values = {0};
        if (view.mode == DISPLAY_FLEET) values = format_fleet(&view);
        render_change(&view, &values, &previous, &previous_values);
        panel_wait();
        previous = view;
        previous_values = values;
    }
}

esp_err_t display_init(void)
{
    views = xQueueCreate(1, sizeof(display_view_t));
    if (!views) return ESP_ERR_NO_MEM;
    if (xTaskCreate(display_task, "display", 4608, NULL, 3, NULL) == pdPASS) return ESP_OK;
    vQueueDelete(views);
    return ESP_ERR_NO_MEM;
}

void display_publish(const display_view_t *view)
{
    xQueueOverwrite(views, view);
}
