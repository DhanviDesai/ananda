cmake_minimum_required(VERSION 3.20.0)

# Local Wi-Fi credentials. Copy overlay.conf.example to overlay.conf.
# Must be set before find_package(Zephyr) so Kconfig picks it up.
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/overlay.conf")
  list(APPEND EXTRA_CONF_FILE "${CMAKE_CURRENT_SOURCE_DIR}/overlay.conf")
endif()

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(esp32_ping)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

target_sources(app PRIVATE src/main.c)