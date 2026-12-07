cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(desk_monitor)

# Keep request contents and provisioning credentials out of serial output.
foreach(component IN ITEMS esp-tls esp_http_server tcp_transport espressif__esp_websocket_client espressif__qrcode)
    idf_component_get_property(component_lib ${component} COMPONENT_LIB)
    target_compile_definitions(${component_lib} PRIVATE LOG_LOCAL_LEVEL=ESP_LOG_NONE)
endforeach()
