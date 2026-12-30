idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    REQUIRES
        app_update
        bt
        esp_driver_gpio
        esp_driver_i2c
        esp_driver_usb_serial_jtag
        esp_event
        esp_http_client
        esp_lcd
        esp_netif
        esp_psram
        esp_timer
        esp_wifi
        mbedtls
        nvs_flash
        vfs
)

idf_component_get_property(lvgl_lib lvgl__lvgl COMPONENT_LIB)
target_compile_definitions(${lvgl_lib} PUBLIC
    "LV_ASSERT_HANDLER_INCLUDE=<stdlib.h>"
    "LV_ASSERT_HANDLER=abort()\;")
