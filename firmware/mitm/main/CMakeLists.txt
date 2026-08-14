# USB-only diagnostic target; networking is provided by the host proxy.
idf_component_register(SRCS "main.c"
                    INCLUDE_DIRS "."
                    PRIV_REQUIRES esp_driver_uart esp_driver_gpio
                                  esp_driver_usb_serial_jtag esp_timer)
