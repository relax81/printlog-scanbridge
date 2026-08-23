# bt pulls in NimBLE. This component owns every BLE call in the firmware:
# nothing outside it includes a host/ or nimble/ header.
idf_component_register(
    SRCS "ble_scanner.c"
    INCLUDE_DIRS "include"
    REQUIRES bt esp_timer
)
