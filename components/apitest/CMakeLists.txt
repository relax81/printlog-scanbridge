idf_component_register(
    SRCS "apitest.c"
    INCLUDE_DIRS "include"
    REQUIRES esp-tls mbedtls esp_netif esp_timer esp_system heap lwip espressif__cjson
)
