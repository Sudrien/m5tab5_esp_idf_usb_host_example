cmake_minimum_required(VERSION 3.16)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(m5tab5_usb_host_example)

# The SD probe loop polls once a second while the slot is empty, and
# esp_driver_sdmmc greets every attempt with
#
#   I (nnn) SD_HOST: src_freq_hz: 160000000
#
# It uses ESP_EARLY_LOGI, the pre-scheduler variant, which is resolved
# against LOG_LOCAL_LEVEL at compile time and never consults the runtime
# tag registry -- esp_log_level_set("SD_HOST", ...) cannot reach it.
#
# Raising LOG_LOCAL_LEVEL for that one component compiles the line out.
# Scoped deliberately: it silences info and debug from esp_driver_sdmmc
# only, and warnings and errors still come through. Delete these two
# lines to get the chatter back while debugging card init.
idf_component_get_property(sdmmc_lib esp_driver_sdmmc COMPONENT_LIB)
target_compile_definitions(${sdmmc_lib} PRIVATE LOG_LOCAL_LEVEL=ESP_LOG_WARN)
