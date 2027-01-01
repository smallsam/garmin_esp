idf_component_register(SRCS "main.c" "gfdi.c" "wifi_mgr.c" "webui.c" "pbhttp.c" "garmin_json.c" "notify.c" "ota.c" "version.c" "fit.c" "health.c" "watches.c" "webhook.c" "netlog.c" "sent.c" INCLUDE_DIRS "."
                       REQUIRES nvs_flash bt driver spiffs mbedtls esp_timer esp_wifi esp_netif esp_event esp_http_server json lwip esp_http_client esp-tls esp_https_ota app_update esp_app_format vfs
                       EMBED_FILES "web/index.html")
