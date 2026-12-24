idf_component_register(
    SRCS "fmclient.c"
    INCLUDE_DIRS "include"
    REQUIRES fmflow devcfg netlink esp-tls mbedtls esp_netif esp_timer esp_system lwip nvs_flash
)
