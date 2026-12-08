idf_component_register(SRCS main.c mic.c enc.c m4a.c store_sd.c recorder.c clock.c settings.c modem.c uplink.c panic.c
                       INCLUDE_DIRS .
                       EMBED_TXTFILES hbox_ca.pem cf_roots.pem
                       PRIV_REQUIRES esp_driver_i2s esp_driver_usb_serial_jtag esp_driver_uart esp_timer esp_rom
                                     fatfs sdmmc esp_driver_sdspi esp_ringbuf
                                     nvs_flash shine app_update esp_app_format esp_system xtensa)
# сбой прошивки: адреса стека — в память, что переживает перезагрузку (panic.c)
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_panic_handler")
