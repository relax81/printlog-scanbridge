# Pure logic, no ESP-IDF calls: it is also compiled and tested on a PC in CI
# (tests/host/test_fmflow.c).
idf_component_register(
    SRCS "fmflow.c"
    INCLUDE_DIRS "include"
)
