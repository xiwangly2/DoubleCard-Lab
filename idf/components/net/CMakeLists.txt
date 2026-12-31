idf_component_register(
    SRCS "src/scan.c" "src/captive.c" "src/wifi.c" "src/wifi_portal.c" "src/time_sync.c" "src/heartbeat.c" "src/mdns.c"
    EMBED_TXTFILES "setup.html" "networks.js"
    INCLUDE_DIRS "include"
    REQUIRES core esp_driver_gpio esp_hw_support esp_wifi esp_netif esp_event lwip mdns esp_http_server nvs_flash
)
