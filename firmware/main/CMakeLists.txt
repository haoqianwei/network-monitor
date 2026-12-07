idf_component_register(
    SRCS "app.c" "fleet.c" "ws_message.c" "feed.c" "feed_session.c" "panel.c" "display.c" "portal.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES bootloader_support corejson esp_driver_gpio esp_driver_spi esp_event esp_http_server
                  esp_lcd esp_netif esp_timer esp_wifi esp-tls lwip mbedtls nvs_flash json http_parser
    EMBED_TXTFILES "config.html"
)
