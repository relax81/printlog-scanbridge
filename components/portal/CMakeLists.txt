idf_component_register(
    SRCS "portal.c"
    INCLUDE_DIRS "include"
    EMBED_TXTFILES "setup.html"
    REQUIRES devcfg netlink esp_http_server esp_wifi esp_netif esp_event esp_timer
             esp_system apitest fmclient mbedtls app_update updater lwip espressif__cjson
)
