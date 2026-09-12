#ifndef EM3378D_PROTOCOL_H
#define EM3378D_PROTOCOL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define EM3378D_FRAME_MAX 256
#define EM3378D_FORECAST_DAYS 5
#define EM3378D_SENSOR_SOURCES 4
#define EM3378D_SENSOR_READINGS 3

typedef enum {
    EM3378D_REQUEST_INVALID = 0,
    EM3378D_REQUEST_UNKNOWN,
    EM3378D_REQUEST_PING,
    EM3378D_REQUEST_RETRY,
    EM3378D_REQUEST_HANDSHAKE,
    EM3378D_REQUEST_CURRENT_WEATHER,
    EM3378D_REQUEST_FORECAST,
    EM3378D_REQUEST_SENSOR_UPLOAD,
    EM3378D_REQUEST_STATUS,
    EM3378D_REQUEST_POLL,
} em3378d_request_kind_t;

typedef struct {
    uint8_t year_since_2000;
    uint8_t month;
    uint8_t day;
    uint8_t hour;
    uint8_t minute;
    uint8_t second;
} em3378d_timestamp_t;

typedef struct {
    em3378d_timestamp_t timestamp;
    uint16_t temperature_raw;
    uint8_t humidity_pct;
    uint16_t dew_point_raw;
    uint16_t feels_like_raw;
    uint16_t pressure_decihpa;
    uint16_t wind_speed_decikmh;
    uint16_t wind_direction_decidegrees;
} em3378d_current_weather_t;

typedef struct {
    uint8_t condition_code;
    uint8_t precipitation_probability_pct;
    uint16_t high_temperature_raw;
    uint16_t low_temperature_raw;
} em3378d_forecast_day_t;

typedef struct {
    em3378d_timestamp_t timestamp;
    em3378d_forecast_day_t days[EM3378D_FORECAST_DAYS];
} em3378d_forecast_t;

typedef struct {
    bool available;
    uint16_t temperature_raw;
    uint8_t humidity_pct;
} em3378d_sensor_reading_t;

/* The console's own age counter for a remote channel, from the wirelessStatus
 * byte of the sensor upload. Indoor is wired and is always LIVE. */
typedef enum {
    EM3378D_CHANNEL_LIVE = 0,  /* a reading was received within the last hour */
    EM3378D_CHANNEL_HELD,      /* nothing heard for an hour; old value still shown */
    EM3378D_CHANNEL_EXPIRED,   /* nothing heard for two hours; block is 0xff */
} em3378d_channel_age_t;

typedef struct {
    em3378d_channel_age_t age;
    em3378d_sensor_reading_t readings[EM3378D_SENSOR_READINGS];
} em3378d_sensor_block_t;

typedef struct {
    em3378d_timestamp_t timestamp;
    uint8_t weather_refresh_status;
    em3378d_sensor_block_t sources[EM3378D_SENSOR_SOURCES];
    uint8_t power_status;
    bool backup_battery_low;   /* power_status bit 0: console AA cells absent or flat */
    uint8_t wireless_status;
    bool pressure_available;
    uint16_t pressure_hpa;
    bool local_forecast_available;
    uint8_t local_forecast;
} em3378d_sensor_upload_t;

bool em3378d_frame_valid(const uint8_t *frame, size_t len);
em3378d_channel_age_t em3378d_channel_age(uint8_t wireless_status, size_t source);
em3378d_request_kind_t em3378d_classify_request(const uint8_t *frame, size_t len);

int32_t em3378d_temperature_raw_to_millicelsius(uint16_t raw);
uint16_t em3378d_temperature_millicelsius_to_raw(int32_t millicelsius);

size_t em3378d_encode_ping_reply(const uint8_t *request, size_t request_len,
                                 uint8_t *out, size_t out_size);
size_t em3378d_encode_handshake_reply(const uint8_t *request, size_t request_len,
                                      uint8_t *out, size_t out_size);
size_t em3378d_encode_status_reply(const uint8_t *request, size_t request_len,
                                   unsigned stage, uint8_t *out, size_t out_size);
size_t em3378d_encode_poll_reply(const uint8_t *request, size_t request_len,
                                 uint8_t *out, size_t out_size);
size_t em3378d_encode_sensor_ok(const uint8_t *request, size_t request_len,
                                uint8_t *out, size_t out_size);
size_t em3378d_encode_current_weather(const uint8_t *request, size_t request_len,
                                      const em3378d_current_weather_t *weather,
                                      uint8_t *out, size_t out_size);
size_t em3378d_encode_forecast(const uint8_t *request, size_t request_len,
                               const em3378d_forecast_t *forecast,
                               uint8_t *out, size_t out_size);

bool em3378d_decode_sensor_upload(const uint8_t *frame, size_t len,
                                  em3378d_sensor_upload_t *upload);

#endif
