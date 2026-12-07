#include "panel.h"

#include <stdbool.h>
#include "esp_check.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_io_spi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"

typedef struct {
    uint8_t command, size;
    uint16_t delay_ms;
    uint8_t data[16];
} panel_command_t;

// Panel command parameters follow the corresponding ST7735 register maps.
#ifdef CONFIG_DESK_LCD_INIT_ST7735B
static const panel_command_t initialization[] = {
    {0x01, 0, 150, {0}},
    {0x11, 0, 500, {0}},
    {0x3a, 1, 10, {0x05}},
    {0xb1, 3, 10, {0x00, 0x06, 0x03}},
    {0xb6, 2, 0, {0x15, 0x02}},
    {0xb4, 1, 0, {0x00}},
    {0xc0, 2, 10, {0x02, 0x70}},
    {0xc1, 1, 0, {0x05}},
    {0xc2, 2, 0, {0x01, 0x02}},
    {0xc5, 2, 10, {0x3c, 0x38}},
    {0xfc, 2, 0, {0x11, 0x15}},
    {0xe0, 16, 0, {0x09, 0x16, 0x09, 0x20, 0x21, 0x1b, 0x13, 0x19,
                   0x17, 0x15, 0x1e, 0x2b, 0x04, 0x05, 0x02, 0x0e}},
    {0xe1, 16, 10, {0x0b, 0x14, 0x08, 0x1e, 0x22, 0x1d, 0x18, 0x1e,
                    0x1b, 0x1a, 0x24, 0x2b, 0x06, 0x06, 0x02, 0x0f}},
};
#else
static const panel_command_t initialization[] = {
    {0x01, 0, 150, {0}},
    {0x11, 0, 150, {0}},
    {0xb1, 3, 0, {0x01, 0x2c, 0x2d}},
    {0xb2, 3, 0, {0x01, 0x2c, 0x2d}},
    {0xb3, 6, 0, {0x01, 0x2c, 0x2d, 0x01, 0x2c, 0x2d}},
    {0xb4, 1, 0, {0x07}},
    {0xc0, 3, 0, {0xa2, 0x02, 0x84}},
    {0xc1, 1, 0, {0xc5}},
    {0xc2, 2, 0, {0x0a, 0x00}},
    {0xc3, 2, 0, {0x8a, 0x2a}},
    {0xc4, 2, 0, {0x8a, 0xee}},
    {0xc5, 1, 0, {0x0e}},
    {0x3a, 1, 10, {0x05}},
    {0xe0, 16, 0, {0x02, 0x1c, 0x07, 0x12, 0x37, 0x32, 0x29, 0x2d,
                   0x29, 0x25, 0x2b, 0x39, 0x00, 0x01, 0x03, 0x10}},
    {0xe1, 16, 0, {0x03, 0x1d, 0x07, 0x06, 0x2e, 0x2c, 0x29, 0x2d,
                   0x2e, 0x2e, 0x37, 0x3f, 0x00, 0x00, 0x02, 0x10}},
};
#endif

static esp_lcd_panel_io_handle_t io;
static SemaphoreHandle_t transferred;
static bool pending;

#if defined(CONFIG_DESK_LCD_BACKLIGHT) && CONFIG_DESK_LCD_BACKLIGHT >= 0
static const int backlight_pin = CONFIG_DESK_LCD_BACKLIGHT;
#ifdef CONFIG_DESK_LCD_BACKLIGHT_ACTIVE_LOW
static const int backlight_on = 0;
#else
static const int backlight_on = 1;
#endif

static esp_err_t backlight_init(void)
{
    if (backlight_pin == CONFIG_DESK_LCD_SCLK || backlight_pin == CONFIG_DESK_LCD_MOSI ||
        backlight_pin == CONFIG_DESK_LCD_CS || backlight_pin == CONFIG_DESK_LCD_DC ||
        backlight_pin == CONFIG_DESK_LCD_RST || backlight_pin == CONFIG_DESK_BUTTON ||
        (backlight_pin >= 12 && backlight_pin <= 19) ||
        !GPIO_IS_VALID_OUTPUT_GPIO(backlight_pin)) {
        return ESP_ERR_INVALID_ARG;
    }
    ESP_RETURN_ON_ERROR(gpio_reset_pin(backlight_pin), "lcd", "reset backlight GPIO");
    ESP_RETURN_ON_ERROR(gpio_set_level(backlight_pin, !backlight_on), "lcd", "set backlight level");
    return gpio_set_direction(backlight_pin, GPIO_MODE_OUTPUT);
}
#endif

static bool color_done(esp_lcd_panel_io_handle_t handle,
                       esp_lcd_panel_io_event_data_t *event, void *context)
{
    (void)handle;
    (void)event;
    BaseType_t wake = pdFALSE;
    xSemaphoreGiveFromISR(context, &wake);
    return wake == pdTRUE;
}

esp_err_t panel_init(void)
{
#if defined(CONFIG_DESK_LCD_BACKLIGHT) && CONFIG_DESK_LCD_BACKLIGHT >= 0
    ESP_RETURN_ON_ERROR(backlight_init(), "lcd", "initialize backlight");
#endif
    const spi_bus_config_t bus = {
        .mosi_io_num = CONFIG_DESK_LCD_MOSI, .miso_io_num = -1,
        .sclk_io_num = CONFIG_DESK_LCD_SCLK, .quadwp_io_num = -1, .quadhd_io_num = -1,
        .max_transfer_sz = PANEL_WIDTH * PANEL_STRIP * sizeof(uint16_t)
    };
    ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO));
    transferred = xSemaphoreCreateBinary();
    if (!transferred) return ESP_ERR_NO_MEM;
    const esp_lcd_panel_io_spi_config_t configuration = {
        .dc_gpio_num = CONFIG_DESK_LCD_DC, .cs_gpio_num = CONFIG_DESK_LCD_CS,
        .pclk_hz = CONFIG_DESK_LCD_CLOCK_MHZ * 1000000, .trans_queue_depth = 1,
        .lcd_cmd_bits = 8, .lcd_param_bits = 8, .spi_mode = 0,
        .cs_ena_pretrans = 1, .cs_ena_posttrans = 1,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI2_HOST, &configuration, &io));
    const esp_lcd_panel_io_callbacks_t callbacks = {.on_color_trans_done = color_done};
    ESP_ERROR_CHECK(esp_lcd_panel_io_register_event_callbacks(io, &callbacks, transferred));

    ESP_ERROR_CHECK(gpio_reset_pin(CONFIG_DESK_LCD_RST));
    ESP_ERROR_CHECK(gpio_set_direction(CONFIG_DESK_LCD_RST, GPIO_MODE_OUTPUT));
    gpio_set_level(CONFIG_DESK_LCD_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(30));
    gpio_set_level(CONFIG_DESK_LCD_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(150));
    for (size_t i = 0; i < sizeof(initialization) / sizeof(initialization[0]); ++i) {
        const panel_command_t *entry = &initialization[i];
        ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(io, entry->command, entry->data, entry->size));
        if (entry->delay_ms) vTaskDelay(pdMS_TO_TICKS(entry->delay_ms));
    }

    uint8_t direction = 0;
#ifdef CONFIG_DESK_LCD_BGR
    direction |= 0x08;
#endif
#ifdef CONFIG_DESK_LCD_ROTATE_180
    direction |= 0xc0;
#endif
    ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(io, 0x36, &direction, 1));
#ifdef CONFIG_DESK_LCD_INVERT
    ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(io, 0x21, NULL, 0));
#else
    ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(io, 0x20, NULL, 0));
#endif
    ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(io, 0x13, NULL, 0));
    vTaskDelay(pdMS_TO_TICKS(10));
    ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(io, 0x29, NULL, 0), "lcd", "turn on panel");
    vTaskDelay(pdMS_TO_TICKS(100));
#if defined(CONFIG_DESK_LCD_BACKLIGHT) && CONFIG_DESK_LCD_BACKLIGHT >= 0
    return gpio_set_level(backlight_pin, backlight_on);
#else
    return ESP_OK;
#endif
}

void panel_wait(void)
{
    if (!pending) return;
    xSemaphoreTake(transferred, portMAX_DELAY);
    pending = false;
}

void panel_send(int y, int rows, const uint16_t *pixels)
{
    panel_wait();
    int x0 = CONFIG_DESK_LCD_X_OFFSET, x1 = x0 + PANEL_WIDTH - 1;
    int y0 = y + CONFIG_DESK_LCD_Y_OFFSET, y1 = y0 + rows - 1;
    const uint8_t columns[] = {x0 >> 8, x0, x1 >> 8, x1};
    const uint8_t lines[] = {y0 >> 8, y0, y1 >> 8, y1};
    ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(io, 0x2a, columns, sizeof(columns)));
    ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(io, 0x2b, lines, sizeof(lines)));
    ESP_ERROR_CHECK(esp_lcd_panel_io_tx_color(io, 0x2c, pixels,
                                           PANEL_WIDTH * rows * sizeof(uint16_t)));
    pending = true;
}
