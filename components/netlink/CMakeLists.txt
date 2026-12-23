# Explicit REQUIRES, unlike main: a component that declares its dependencies
# is a component whose dependencies can be reasoned about. nvs_flash is here
# because the last good AP is cached across boots.
idf_component_register(
    SRCS "netlink.c"
    INCLUDE_DIRS "include"
    REQUIRES devcfg esp_wifi esp_netif esp_event nvs_flash esp_timer
)
