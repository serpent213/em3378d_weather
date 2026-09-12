idf_component_register(SRCS "main.c" "bmp388.c" "weather_bridge.c"
                            "../../../lib/em3378d_protocol.c"
                    INCLUDE_DIRS "." "../../../lib"
                    PRIV_REQUIRES esp_driver_uart esp_driver_gpio esp_driver_i2c
                                  app_update esp_https_ota esp_http_client
                                  esp_driver_usb_serial_jtag esp_timer esp_wifi
                                  esp_netif nvs_flash network_provisioning mqtt cjson)
