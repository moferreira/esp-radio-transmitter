idf_component_register(SRCS "main.c" "bluetooth.c" "stream.c" "firmware.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES esp_wifi esp_event esp_netif nvs_flash esp_http_server
                  esp_timer esp_system esp_hw_support lwip json bt heap app_update esp_app_format bootloader_support
    EMBED_TXTFILES "network.html" "bluetooth.html" "firmware.html")
# Keep the layout compatibility marker directly after esp_app_desc_t.
target_link_libraries(${COMPONENT_LIB} INTERFACE "-u radio_ota_compat")
