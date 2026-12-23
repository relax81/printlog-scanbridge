cmake_minimum_required(VERSION 3.16)

# Credentials stay out of git. sdkconfig.defaults holds everything shareable;
# sdkconfig.defaults.local holds the WiFi PSK for this bench and is ignored.
# Listing a file that does not exist is a hard error, so probe for it.
set(sb_defaults "sdkconfig.defaults")
if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults.local")
    list(APPEND sb_defaults "sdkconfig.defaults.local")
endif()
# Per-chip overlay (sdkconfig.defaults.esp32s3 ...): board-level defaults that
# differ between chips. IDF_TARGET arrives as a -D from idf.py set-target or
# from the environment.
if(DEFINED IDF_TARGET)
    set(sb_target "${IDF_TARGET}")
elseif(DEFINED ENV{IDF_TARGET})
    set(sb_target "$ENV{IDF_TARGET}")
endif()
if(sb_target AND EXISTS "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults.${sb_target}")
    list(APPEND sb_defaults "sdkconfig.defaults.${sb_target}")
endif()
if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults.local")
    list(REMOVE_ITEM sb_defaults "sdkconfig.defaults.local")
    list(APPEND sb_defaults "sdkconfig.defaults.local")
endif()
set(SDKCONFIG_DEFAULTS "${sb_defaults}")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(scanbridge)
