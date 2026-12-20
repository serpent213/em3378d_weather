#ifndef WEATHER_BRIDGE_H
#define WEATHER_BRIDGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "em3378d_protocol.h"

typedef void (*weather_bridge_link_callback_t)(bool connected);

/* `hold` takes the LED away from the UART activity indication for the duration
 * of an update, so a long OTA shows its phase instead of flickering with
 * console traffic. Passing hold=false hands it back. */
typedef void (*weather_bridge_led_callback_t)(uint8_t r, uint8_t g, uint8_t b,
                                              bool hold);

void weather_bridge_start(bool barometer_present,
                          weather_bridge_link_callback_t link_callback,
                          weather_bridge_led_callback_t led_callback);
bool weather_bridge_get_weather(em3378d_current_weather_t *current,
                                em3378d_forecast_t *forecast);
void weather_bridge_publish_sensors(const em3378d_sensor_upload_t *upload,
                                    bool barometer_valid,
                                    double barometer_temperature_c,
                                    double barometer_pressure_hpa);
int weather_bridge_rssi(void);
/* For the AT replies: the provisioned SSID, and the current DHCP lease. Both
 * return false when there is nothing truthful to say. */
bool weather_bridge_ssid(char *out, size_t size);
bool weather_bridge_ip_info(char *ip, char *netmask, char *gateway, size_t size);

/* Debugging over MQTT (firmware.md, "Debugging over MQTT"). The callback gets
 * every command published to em3378d/debug, NUL-terminated, in the MQTT task:
 * it must copy the text and return. */
typedef void (*weather_bridge_debug_callback_t)(const char *command);
void weather_bridge_set_debug_callback(weather_bridge_debug_callback_t callback);
/* Publish to em3378d/debug/<subtopic>, QoS 1, never retained. False when the
 * broker is not reachable. */
bool weather_bridge_debug_publish(const char *subtopic, const char *payload);

#endif
