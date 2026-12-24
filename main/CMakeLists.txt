# Explicit, like every other component here. "main" would otherwise depend on
# the entire IDF implicitly, which hides what this file actually uses.
idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    REQUIRES devcfg fmmode fmclient portal ble_scanner netlink uplink updater battery buzzer espressif__led_strip nvs_flash esp_timer driver
)
