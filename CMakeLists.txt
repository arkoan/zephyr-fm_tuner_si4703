# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)

# Expose local DTS bindings (bindings YAML under drivers/si4703/dts)
list(APPEND DTS_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/drivers/si4703)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(radio_reveil)

target_sources(app PRIVATE
    src/main.c
    src/app_si4703.c
)

add_subdirectory(drivers/si4703)

target_include_directories(app PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/drivers/si4703)
