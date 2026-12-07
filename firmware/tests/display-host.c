#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "display.c"

static uint16_t frame[PANEL_HEIGHT][PANEL_WIDTH];
static unsigned rows_written;
static int symbol_size;

void panel_send(int y, int rows, const uint16_t *data)
{
    assert(y >= 0 && rows > 0 && rows <= PANEL_STRIP && rows <= PANEL_HEIGHT - y);
    memcpy(frame[y], data, (size_t)rows * sizeof(frame[0]));
    rows_written += rows;
}

int esp_qrcode_get_size(esp_qrcode_handle_t code)
{
    (void)code;
    return symbol_size;
}

bool esp_qrcode_get_module(esp_qrcode_handle_t code, int x, int y)
{
    (void)code;
    return (x + y) % 2 == 0;
}

esp_err_t esp_qrcode_generate(esp_qrcode_config_t *config, const char *payload)
{
    assert(config->max_qrcode_version == 4 && config->qrcode_ecc_level == ESP_QRCODE_ECC_MED);
    assert(strcmp(payload, "WIFI:T:WPA;S:Desk-ABCD;P:23456789;;") == 0);
    config->display_func(NULL);
    return ESP_OK;
}

static uint16_t pixel(int x, int y)
{
    return __builtin_bswap16(frame[y][x]);
}

static void write_frame(const char *path)
{
    FILE *output = fopen(path, "wb");
    if (!output) {
        perror(path);
        exit(EXIT_FAILURE);
    }
    fprintf(output, "P6\n%d %d\n255\n", PANEL_WIDTH, PANEL_HEIGHT);
    for (int y = 0; y < PANEL_HEIGHT; ++y) {
        for (int x = 0; x < PANEL_WIDTH; ++x) {
            uint16_t rgb = pixel(x, y);
            fputc(((rgb >> 11) & 31) * 255 / 31, output);
            fputc(((rgb >> 5) & 63) * 255 / 63, output);
            fputc((rgb & 31) * 255 / 31, output);
        }
    }
    if (ferror(output) || fclose(output) != 0) {
        perror(path);
        exit(EXIT_FAILURE);
    }
}

static bool has_ink(int x0, int y0, int x1, int y1, uint16_t color)
{
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            if (pixel(x, y) == color) return true;
        }
    }
    return false;
}

static void full_frame(const display_view_t *view)
{
    fleet_text_t values = {0};
    if (view->mode == DISPLAY_FLEET) values = format_fleet(view);
    if (view->mode == DISPLAY_AP) setup_qr(view);
    render_rows(view, &values, 0, PANEL_HEIGHT);
}

static unsigned check_refresh(const display_view_t *before, const display_view_t *after)
{
    static uint16_t expected[PANEL_HEIGHT][PANEL_WIDTH];
    full_frame(after);
    memcpy(expected, frame, sizeof(expected));
    full_frame(before);

    fleet_text_t old = format_fleet(before), new = format_fleet(after);
    rows_written = 0;
    render_change(after, &new, before, &old);
    assert(memcmp(frame, expected, sizeof(expected)) == 0);
    return rows_written;
}

static void fleet_screen(bool render)
{
    const uint64_t mib = UINT64_C(1024) * 1024, tib = mib * mib;
    display_view_t live = {
        .mode = DISPLAY_FLEET,
        .fleet = {
            .online = 99, .total = 99, .tx_known = true, .rx_known = true,
            .day_tx_known = true, .day_rx_known = true,
            .tx = 210 * mib, .rx = 185 * mib,
            .day_tx = tib * 3 / 4, .day_rx = tib * 49 / 100,
            .top_tx = 145 * mib, .top_name = "Singapore-Edge-Transit-0123456789012345678",
        },
        .activity = {.tx = {5, 0, 1, 2}, .rx = {2, 4, 0, 5}},
    };
    display_view_t offline = live;
    offline.fleet.online = 97;
    strcpy(offline.fleet.offline_name, "Singapore-very-long-offline-transit-0123456789");
    display_view_t stale = offline;
    stale.stale = true;
    stale.reconnecting = true;
    stale.age_seconds = 240;

    fleet_text_t values = format_fleet(&live);
    assert(strcmp(values.tx.number, "210") == 0 && strcmp(values.tx.unit, "MiB/s") == 0);
    assert(strcmp(values.day_total.number, "1.24") == 0 && strcmp(values.day_total.unit, "TiB") == 0);
    full_frame(&live);
    assert(has_ink(8, 4, 55, 17, white) && has_ink(88, 6, 121, 17, good));
    assert(has_ink(8, 26, 80, 36, tx) && has_ink(8, 38, 80, 72, white));
    if (render) write_frame("live.ppm");

    full_frame(&offline);
    assert(has_ink(8, 4, 55, 17, danger));
    assert(has_ink(8, 26, 120, 70, danger) && !has_ink(120, 26, 128, 71, danger));
    assert(has_ink(8, 75, 120, 85, muted));
    if (render) write_frame("offline.ppm");

    full_frame(&stale);
    assert(has_ink(8, 26, 120, 70, warning) && !has_ink(8, 26, 120, 70, danger));
    assert(has_ink(75, 132, 120, 146, inactive) && !has_ink(75, 132, 120, 146, white));
    if (render) write_frame("stale.ppm");

    assert(check_refresh(&live, &live) == 0);
    assert(check_refresh(&offline, &offline) == 0);
    assert(check_refresh(&stale, &stale) == 0);
    assert(check_refresh(&live, &offline) == ACTIVITY_TOP);
    assert(check_refresh(&offline, &live) == ACTIVITY_TOP);
    assert(check_refresh(&offline, &stale) == PANEL_HEIGHT);
    assert(check_refresh(&stale, &live) == PANEL_HEIGHT);

    display_view_t updated = live;
    updated.fleet.day_rx = UINT64_MAX;
    assert(check_refresh(&live, &updated) == PANEL_HEIGHT - TODAY_TOP);
    updated = live;
    updated.activity.tx[FLEET_HISTORY_CELLS - 1] = 5;
    assert(check_refresh(&live, &updated) == TODAY_TOP - ACTIVITY_TOP);
    updated = live;
    updated.fleet.due = 99;
    assert(check_refresh(&live, &updated) < PANEL_HEIGHT);
    assert(check_refresh(&updated, &live) < PANEL_HEIGHT);
    updated = stale;
    updated.age_seconds += 60;
    assert(check_refresh(&stale, &updated) == DETAIL_TOP - MAIN_TOP);

    fleet_text_t limit = format_fleet(&(display_view_t){
        .fleet = {.day_tx = UINT64_MAX, .day_rx = UINT64_MAX, .day_tx_known = true, .day_rx_known = true},
    });
    assert(strcmp(limit.day_total.number, "16") == 0 && strcmp(limit.day_total.unit, "EiB") == 0);
}

static void qr_screen(void)
{
    const display_view_t ap = {
        .mode = DISPLAY_AP, .title = "SCAN TO SET UP", .ssid = "Desk-ABCD", .password = "23456789"
    };
    const int sizes[] = {21, 33};
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        symbol_size = sizes[i];
        full_frame(&ap);
        int size = (symbol_size + 8) * 3;
        assert(size <= PANEL_WIDTH);
        int left = (PANEL_WIDTH - size) / 2;
        for (int x = 0; x < size; ++x) {
            for (int y = 0; y < size; ++y) {
                int col = x / 3 - 4, row = y / 3 - 4;
                bool inside = col >= 0 && row >= 0 && col < symbol_size && row < symbol_size;
                uint16_t expected = inside && (col + row) % 2 == 0 ? 0 : white;
                assert(pixel(left + x, 14 + y) == expected);
            }
        }
    }
    symbol_size = 34;
    full_frame(&ap);
    assert(!has_ink(0, 14, PANEL_WIDTH, 137, white));
}

int main(int argc, char **argv)
{
    bool render = argc == 2 && strcmp(argv[1], "--render") == 0;
    if (argc != 1 && !render) return EXIT_FAILURE;
    fleet_screen(render);
    qr_screen();
    puts("Fleet layout, dirty regions, state priority and QR quiet zone tests passed.");
}
