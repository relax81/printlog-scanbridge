idf_component_register(
    SRCS "fmmode.c"
    INCLUDE_DIRS "include"
    REQUIRES fmflow fmclient devcfg esp_timer
)
