# The application component. The pure code in core/ is also built on the PC by
# tools/run_native_tests.py.
FILE(GLOB_RECURSE app_sources ${CMAKE_SOURCE_DIR}/src/*.c)

idf_component_register(SRCS ${app_sources}
                       INCLUDE_DIRS "." "core"
                       PRIV_REQUIRES esp_driver_i2s esp_driver_tsens esp_driver_gpio
                                     esp_driver_usb_serial_jtag esp_http_server esp_wifi
                                     esp_netif esp_event nvs_flash esp_timer esp_psram
                                     esp_app_format lwip spi_flash fatfs esp_driver_sdspi esp_driver_sdmmc
                                     esp_driver_spi sdmmc mbedtls vfs bootloader_support)
