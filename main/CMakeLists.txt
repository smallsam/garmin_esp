idf_component_register(SRCS "main.c" "gfdi.c" "wifi_mgr.c" "webui.c" "pbhttp.c" "garmin_json.c" "notify.c" INCLUDE_DIRS "."
                       REQUIRES nvs_flash bt driver spiffs mbedtls esp_timer esp_wifi esp_netif esp_event esp_http_server json lwip esp_http_client esp-tls
                       EMBED_FILES "web/index.html")
