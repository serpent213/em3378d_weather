idf_component_register(SRCS "main.c" "../../../lib/em3378d_protocol.c"
                    INCLUDE_DIRS "." "../../../lib"
                    PRIV_REQUIRES esp_driver_uart esp_driver_gpio
                                  esp_driver_usb_serial_jtag esp_timer)
