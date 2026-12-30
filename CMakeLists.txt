cmake_minimum_required(VERSION 3.20.0)
set(DTC_OVERLAY_FILE "${CMAKE_CURRENT_SOURCE_DIR}/chest_node.overlay")
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(chest_node)

target_sources(app PRIVATE
    #test/eraseAll_flash.c
    #test/readAll_flash.c
    #test/test_bat_handler.c
    #test/test_usb_speed.c
    core/main.c
    applications/app_api.c
    applications/acq_thread.c
    applications/storage_thread.c
    applications/usb_thread.c
    drivers/saadc_acq/saadc_acq.c
    drivers/bmi323/bmi323_i2c.c
    services/debug_io/debug_io.c
    services/battery/battery_monitor.c
    services/ble_service/nus.c
    services/lead_monitor/lead_monitor.c
    services/posture/posture.c
    services/storage_service/storage.c
    services/usb_service/usb_cdc.c
    services/tracking/tracking_system.c
)
target_include_directories(app PRIVATE
    core
    applications
    drivers/saadc_acq
    drivers/bmi323
    services/debug_io
    services/battery
    services/ble_service
    services/lead_monitor
    services/posture
    services/storage_service
    services/usb_service
    services/tracking
)
