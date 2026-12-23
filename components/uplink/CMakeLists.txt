# espressif__mqtt is the registry component (esp-mqtt left core IDF in v6.0);
# it is named here rather than inherited so the dependency is visible.
idf_component_register(
    SRCS "uplink.c"
    INCLUDE_DIRS "include"
    REQUIRES devcfg espressif__mqtt espressif__cjson esp_event esp_netif nvs_flash esp_timer app_update esp_system
)
