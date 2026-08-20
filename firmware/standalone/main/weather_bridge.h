#ifndef WEATHER_BRIDGE_H
#define WEATHER_BRIDGE_H

#include <stdbool.h>

#include "em3378d_protocol.h"

typedef void (*weather_bridge_link_callback_t)(bool connected);

void weather_bridge_start(bool barometer_present,
                          weather_bridge_link_callback_t link_callback);
bool weather_bridge_get_weather(em3378d_current_weather_t *current,
                                em3378d_forecast_t *forecast);
void weather_bridge_publish_sensors(const em3378d_sensor_upload_t *upload,
                                    bool barometer_valid,
                                    double barometer_temperature_c,
                                    double barometer_pressure_hpa);
int weather_bridge_rssi(void);

#endif
