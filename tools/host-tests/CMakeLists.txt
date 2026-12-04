# Host-side tests for components that have no ESP-IDF or LVGL dependency.
#
# gauge_config, gauge_shape, sensor_hub's sensor_math, net_svc's frame parsing and app_settings'
# brightness rule are deliberately pure-data leaves (docs/architecture.md), so the
# schema and the shape rasteriser can be developed and regression-tested with no board attached.
# CI runs this on every push.
cmake_minimum_required(VERSION 3.16)
project(ai_gauge_host_tests C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

enable_testing()

set(GAUGE_CONFIG_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../firmware/components/gauge_config")
set(GAUGE_SHAPE_DIR  "${CMAKE_CURRENT_SOURCE_DIR}/../../firmware/components/gauge_shape")
set(SENSOR_HUB_DIR   "${CMAKE_CURRENT_SOURCE_DIR}/../../firmware/components/sensor_hub")
set(NET_SVC_DIR      "${CMAKE_CURRENT_SOURCE_DIR}/../../firmware/components/net_svc")
set(APP_SETTINGS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../firmware/components/app_settings")

add_executable(test_gauge_config
    test_gauge_config.c
    "${GAUGE_CONFIG_DIR}/gauge_config.c"
    "${GAUGE_CONFIG_DIR}/gauge_config_default.c"
)
target_include_directories(test_gauge_config PRIVATE "${GAUGE_CONFIG_DIR}/include")

add_executable(test_gauge_shape
    test_gauge_shape.c
    "${GAUGE_SHAPE_DIR}/gauge_shape.c"
)
target_include_directories(test_gauge_shape PRIVATE
    "${GAUGE_SHAPE_DIR}/include"
    "${GAUGE_CONFIG_DIR}/include"
)

# Only sensor_math: the rest of sensor_hub is the I2C driver and needs a board.
add_executable(test_sensor_math
    test_sensor_math.c
    "${SENSOR_HUB_DIR}/sensor_math.c"
)
target_include_directories(test_sensor_math PRIVATE "${SENSOR_HUB_DIR}/include")

# The OBD Display link: frame parsing (net_svc_frames.c) and the brightness rule (app_settings_dim.c),
# the two pure pieces of net_svc and app_settings.
add_executable(test_link
    test_link.c
    "${NET_SVC_DIR}/net_svc_frames.c"
    "${APP_SETTINGS_DIR}/app_settings_dim.c"
)
target_include_directories(test_link PRIVATE "${NET_SVC_DIR}/include" "${APP_SETTINGS_DIR}/include")

# Not a test: prints parse results as JSON so the web editor's parser port can be checked against
# this one (tools/config-app/test/firmware-diff.test.mjs).
add_executable(gauge_config_dump
    gauge_config_dump.c
    "${GAUGE_CONFIG_DIR}/gauge_config.c"
)
target_include_directories(gauge_config_dump PRIVATE "${GAUGE_CONFIG_DIR}/include")

foreach(t test_gauge_config test_gauge_shape test_sensor_math test_link gauge_config_dump)
    if(NOT MSVC)
        target_compile_options(${t} PRIVATE -Wall -Wextra -Werror)
        target_link_libraries(${t} PRIVATE m)
    endif()
endforeach()

add_test(NAME gauge_config COMMAND test_gauge_config)
add_test(NAME gauge_shape COMMAND test_gauge_shape)
add_test(NAME sensor_math COMMAND test_sensor_math)
add_test(NAME link COMMAND test_link)
