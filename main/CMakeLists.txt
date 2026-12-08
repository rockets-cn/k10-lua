idf_component_register(SRCS "lua_app.c" "k10_upload.c" "k10_network.c" "k10_modules.c" "k10_audio.c" "k10_sd.c" "k10_camera.c" "font5x7.c"
    INCLUDE_DIRS "."
    REQUIRES fatfs vfs esp_timer esp_lcd driver led_strip esp_driver_i2s sdmmc esp_driver_spi esp_driver_cam esp_driver_usb_serial_jtag esp32-camera esp_wifi esp_netif esp_event nvs_flash esp_http_client app_update mqtt mbedtls
)
