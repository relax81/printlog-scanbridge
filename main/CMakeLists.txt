# No explicit REQUIRES: "main" is given an implicit dependency on every
# component in the build, and declaring any requirement replaces that instead
# of adding to it -- which turns into a hunt for missing headers.
idf_component_register(SRCS "main.c" "wifi.c" "mqtt.c" INCLUDE_DIRS ".")
