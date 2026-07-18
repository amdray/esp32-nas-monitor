idf_component_register(
    SRCS "main.c" "display.c" "touch.c" "net.c" "snapshot.c" "ui.c" "web.c"
         "assets/vault_icon_64.c" "assets/hard_drive_disk_64.c"
    INCLUDE_DIRS "."
    REQUIRES esp_wifi esp_event esp_netif nvs_flash esp_http_client esp_http_server
)
