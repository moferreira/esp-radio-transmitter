idf_component_register(SRCS "main.c" "bluetooth.c" "stream.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES esp_wifi esp_event esp_netif nvs_flash esp_http_server
                  esp_timer esp_system esp_hw_support lwip json bt heap
    EMBED_TXTFILES "network.html" "bluetooth.html")
