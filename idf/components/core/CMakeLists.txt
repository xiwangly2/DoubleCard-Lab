idf_component_register(
    SRCS "src/log.c" "src/sbuf.c" "src/util.c" "src/json_escape.c" "src/config.c" "src/health.c" "src/inbox.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_partition esp_rom nvs_flash mbedtls esp_timer freertos heap esp_app_format
)
