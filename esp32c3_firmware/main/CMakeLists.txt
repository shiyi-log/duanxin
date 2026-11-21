idf_component_register(
    SRCS
        "app_main.c"
        "boot_guard.c"
        "config_store.c"
        "fw_config.c"
        "maintenance.c"
        "modem_service.c"
        "notification_service.c"
        "web_server.c"
    INCLUDE_DIRS "."
    EMBED_FILES "../web/index.html" "../web/style.css" "../web/app.js"
    REQUIRES
        app_update
        esp_event
        esp_driver_uart
        esp_driver_usb_serial_jtag
        esp_http_server
        esp_http_client
        esp_netif
        esp_wifi
        json
        lwip
        nvs_flash
        mbedtls
)
