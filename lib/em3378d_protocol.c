#include "em3378d_protocol.h"

#include <limits.h>
#include <string.h>

#define SHORT_FRAME_LEN 20
#define CURRENT_PAYLOAD_LEN 34
#define FORECAST_PAYLOAD_LEN 43
#define SENSOR_UPLOAD_PAYLOAD_LEN 50

static uint16_t read_le16(const uint8_t *data)
{
    return (uint16_t)data[0] | ((uint16_t)data[1] << 8);
}

static void write_le16(uint8_t *data, uint16_t value)
{
    data[0] = (uint8_t)value;
    data[1] = (uint8_t)(value >> 8);
}

static int32_t divide_rounded(int64_t value, int32_t divisor)
{
    if (value >= 0) {
        return (int32_t)((value + divisor / 2) / divisor);
    }
    return (int32_t)-((-value + divisor / 2) / divisor);
}

int32_t em3378d_temperature_raw_to_millicelsius(uint16_t raw)
{
    return divide_rounded(((int32_t)raw - 1220) * 1000LL, 18);
}

uint16_t em3378d_temperature_millicelsius_to_raw(int32_t millicelsius)
{
    int32_t raw = 1220 + divide_rounded((int64_t)millicelsius * 18, 1000);
    if (raw < 0) {
        return 0;
    }
    if (raw > UINT16_MAX) {
        return UINT16_MAX;
    }
    return (uint16_t)raw;
}

/* The two check bytes are the 16-bit sum of every byte before them, low byte
 * first. The low byte was long taken for 1 + sum(bytes 10..): that holds only
 * for the original module's identity, whose header bytes 0..9 happen to sum to
 * 0x401 (protocol.md, "Checksum"). */
static uint16_t frame_sum(const uint8_t *frame, size_t len)
{
    uint32_t sum = 0;
    for (size_t i = 0; i < len - 4; i++) {
        sum += frame[i];
    }
    return (uint16_t)sum;
}

bool em3378d_frame_valid(const uint8_t *frame, size_t len)
{
    if (!frame || len < SHORT_FRAME_LEN || len > EM3378D_FRAME_MAX ||
        frame[0] != 0xaa || frame[1] != '<' || frame[2] != 'W' ||
        frame[3] != 0x01 || frame[len - 2] != 0xcc || frame[len - 1] != '>') {
        return false;
    }

    if ((size_t)SHORT_FRAME_LEN + read_le16(frame + 14) != len) {
        return false;
    }

    uint16_t sum = frame_sum(frame, len);
    return frame[len - 4] == (uint8_t)sum && frame[len - 3] == (uint8_t)(sum >> 8);
}

em3378d_request_kind_t em3378d_classify_request(const uint8_t *frame, size_t len)
{
    if (!em3378d_frame_valid(frame, len)) {
        return EM3378D_REQUEST_INVALID;
    }

    uint8_t function = frame[10];
    uint8_t subtype = frame[11];
    bool request_marker = frame[12] == 0x01 && frame[13] == 0x00;
    if (len == SHORT_FRAME_LEN && request_marker &&
        function == 0x01 && subtype == 0x01) {
        return EM3378D_REQUEST_PING;
    }
    if (len == SHORT_FRAME_LEN && function == 0xee &&
        frame[12] == 0x00 && frame[13] == 0x00 &&
        (subtype == 0xf8 || subtype == 0xfc || subtype == 0xfd ||
         subtype == 0xfe || subtype == 0xff)) {
        return EM3378D_REQUEST_RETRY;
    }
    if (len == SHORT_FRAME_LEN && request_marker &&
        function == 0x02 && subtype == 0x02) {
        return EM3378D_REQUEST_HANDSHAKE;
    }
    if (len == SHORT_FRAME_LEN && request_marker &&
        function == 0x52 && subtype == 0x30) {
        return EM3378D_REQUEST_CURRENT_WEATHER;
    }
    if (len == SHORT_FRAME_LEN && request_marker &&
        function == 0x52 && subtype == 0x31) {
        return EM3378D_REQUEST_FORECAST;
    }
    if (request_marker && function == 0x53 && subtype == 0x30 &&
        read_le16(frame + 14) == SENSOR_UPLOAD_PAYLOAD_LEN) {
        return EM3378D_REQUEST_SENSOR_UPLOAD;
    }
    if (len == SHORT_FRAME_LEN && request_marker &&
        function == 0x57 && subtype == 0x00) {
        return EM3378D_REQUEST_STATUS;
    }
    if (len == SHORT_FRAME_LEN && request_marker &&
        function == 0x00 && subtype == 0x00) {
        return EM3378D_REQUEST_POLL;
    }
    return EM3378D_REQUEST_UNKNOWN;
}

static bool start_response(const uint8_t *request, size_t request_len,
                           uint8_t *out, size_t out_size, size_t response_len)
{
    if (!request || request_len < 10 || !out || out_size < response_len ||
        response_len < SHORT_FRAME_LEN || response_len > EM3378D_FRAME_MAX) {
        return false;
    }
    memcpy(out, request, 10);
    return true;
}

static size_t finish_response(uint8_t *out, size_t len)
{
    uint16_t sum = frame_sum(out, len);
    out[len - 4] = (uint8_t)sum;
    out[len - 3] = (uint8_t)(sum >> 8);
    out[len - 2] = 0xcc;
    out[len - 1] = '>';
    return len;
}

static size_t encode_short(const uint8_t *request, size_t request_len,
                           const uint8_t body[6], uint8_t *out, size_t out_size)
{
    if (!start_response(request, request_len, out, out_size, SHORT_FRAME_LEN)) {
        return 0;
    }
    memcpy(out + 10, body, 6);
    return finish_response(out, SHORT_FRAME_LEN);
}

size_t em3378d_encode_ping_reply(const uint8_t *request, size_t request_len,
                                 uint8_t *out, size_t out_size)
{
    static const uint8_t body[6] = {0x01, 0x01, 0x01, 0x01, 0x00, 0x00};
    return encode_short(request, request_len, body, out, out_size);
}

size_t em3378d_encode_handshake_reply(const uint8_t *request, size_t request_len,
                                      uint8_t *out, size_t out_size)
{
    static const uint8_t body[6] = {0x02, 0x02, 0x00, 0x00, 0x00, 0x00};
    return encode_short(request, request_len, body, out, out_size);
}

size_t em3378d_encode_status_reply(const uint8_t *request, size_t request_len,
                                   unsigned stage, uint8_t *out, size_t out_size)
{
    static const uint8_t bodies[][6] = {
        {0x21, 0x01, 0x00, 0x01, 0x00, 0x00},
        {0x22, 0x01, 0x00, 0x01, 0x00, 0x00},
        {0x23, 0x00, 0x00, 0x01, 0x00, 0x00},
        {0x24, 0x00, 0x00, 0x01, 0x00, 0x00},
        {0x25, 0x00, 0x00, 0x01, 0x00, 0x00},
        {0x57, 0x00, 0x00, 0x00, 0x00, 0x00},
    };
    unsigned index = stage < 5 ? stage : 5;
    return encode_short(request, request_len, bodies[index], out, out_size);
}

size_t em3378d_encode_poll_reply(const uint8_t *request, size_t request_len,
                                 uint8_t *out, size_t out_size)
{
    static const uint8_t body[6] = {0x00, 0x00, 0x00, 0x01, 0x00, 0x00};
    return encode_short(request, request_len, body, out, out_size);
}

size_t em3378d_encode_sensor_ok(const uint8_t *request, size_t request_len,
                                uint8_t *out, size_t out_size)
{
    const size_t len = 22;
    if (!start_response(request, request_len, out, out_size, len)) {
        return 0;
    }
    static const uint8_t body[] = {0x53, 0x30, 0x00, 0x00, 0x02, 0x00, 'O', 'K'};
    memcpy(out + 10, body, sizeof(body));
    return finish_response(out, len);
}

static void encode_timestamp(uint8_t *out, const em3378d_timestamp_t *timestamp)
{
    out[0] = timestamp->year_since_2000;
    out[1] = timestamp->month;
    out[2] = timestamp->day;
    out[3] = timestamp->hour;
    out[4] = timestamp->minute;
    out[5] = timestamp->second;
}

static void decode_timestamp(const uint8_t *data, em3378d_timestamp_t *timestamp)
{
    timestamp->year_since_2000 = data[0];
    timestamp->month = data[1];
    timestamp->day = data[2];
    timestamp->hour = data[3];
    timestamp->minute = data[4];
    timestamp->second = data[5];
}

size_t em3378d_encode_current_weather(const uint8_t *request, size_t request_len,
                                      const em3378d_current_weather_t *weather,
                                      uint8_t *out, size_t out_size)
{
    const size_t len = SHORT_FRAME_LEN + CURRENT_PAYLOAD_LEN;
    if (!weather || !start_response(request, request_len, out, out_size, len)) {
        return 0;
    }

    static const uint8_t tail[] = {
        0xff, 0xff, 0xff, 0xff,
        0x05, 0x00, 0x07, 0x00, 0x46, 0x00, 0xff, 0x64, 0x00,
    };
    out[10] = 0x52;
    out[11] = 0x30;
    out[12] = 0x00;
    out[13] = 0x00;
    write_le16(out + 14, CURRENT_PAYLOAD_LEN);
    out[16] = 0x81;
    out[17] = 0x0e;
    encode_timestamp(out + 18, &weather->timestamp);
    write_le16(out + 24, weather->temperature_raw);
    out[26] = weather->humidity_pct;
    write_le16(out + 27, weather->dew_point_raw);
    write_le16(out + 29, weather->feels_like_raw);
    write_le16(out + 31, weather->pressure_decihpa);
    write_le16(out + 33, weather->wind_speed_decikmh);
    write_le16(out + 35, weather->wind_direction_decidegrees);
    memcpy(out + 37, tail, sizeof(tail));
    return finish_response(out, len);
}

size_t em3378d_encode_forecast(const uint8_t *request, size_t request_len,
                               const em3378d_forecast_t *forecast,
                               uint8_t *out, size_t out_size)
{
    const size_t len = SHORT_FRAME_LEN + FORECAST_PAYLOAD_LEN;
    if (!forecast || !start_response(request, request_len, out, out_size, len)) {
        return 0;
    }

    out[10] = 0x52;
    out[11] = 0x31;
    out[12] = 0x00;
    out[13] = 0x00;
    write_le16(out + 14, FORECAST_PAYLOAD_LEN);
    out[16] = 0x81;
    out[17] = 0x0e;
    encode_timestamp(out + 18, &forecast->timestamp);
    for (size_t i = 0; i < EM3378D_FORECAST_DAYS; i++) {
        size_t offset = 24 + i * 7;
        out[offset] = forecast->days[i].condition_code;
        out[offset + 1] = forecast->days[i].precipitation_probability_pct;
        out[offset + 2] = 0xff;
        write_le16(out + offset + 3, forecast->days[i].high_temperature_raw);
        write_le16(out + offset + 5, forecast->days[i].low_temperature_raw);
    }
    return finish_response(out, len);
}

/* Indoor is the console's own wired sensor and carries no wirelessStatus bits.
 * The three remote channels occupy bit pairs 0..1, 2..3 and 4..5 of offset 46.
 * Each pair is a two-stage age counter: 00 heard within the hour, 10 held for
 * an hour, 11 expired after two. See protocol.md, "53/30: station sensor
 * upload". */
em3378d_channel_age_t em3378d_channel_age(uint8_t wireless_status, size_t source)
{
    if (source == 0 || source >= EM3378D_SENSOR_SOURCES) {
        return EM3378D_CHANNEL_LIVE;
    }
    const unsigned pair = (wireless_status >> (2u * (unsigned)(source - 1))) & 0x3u;
    if (pair == 0x3u) {
        return EM3378D_CHANNEL_EXPIRED;
    }
    return (pair & 0x2u) ? EM3378D_CHANNEL_HELD : EM3378D_CHANNEL_LIVE;
}

bool em3378d_decode_sensor_upload(const uint8_t *frame, size_t len,
                                  em3378d_sensor_upload_t *upload)
{
    if (!upload || em3378d_classify_request(frame, len) != EM3378D_REQUEST_SENSOR_UPLOAD) {
        return false;
    }

    memset(upload, 0, sizeof(*upload));
    const uint8_t *payload = frame + 16;
    decode_timestamp(payload + 2, &upload->timestamp);
    upload->weather_refresh_status = payload[8];

    /* A remote channel must clear two independent gates: its own block sentinel
     * and the console's wirelessStatus. The block alone is not enough, because
     * 433 MHz is shared with garage remotes, TPMS and the neighbours' sensors,
     * and a single stray OOK decode drops a plausible-looking reading into an
     * unused channel. Downstream that becomes a sensor which reads -25 C for
     * days, because an MQTT sensor holds its last value rather than going
     * unavailable. Requiring the console to agree that it is hearing the
     * channel at all discards those.
     *
     * The trade is a false negative if the pair rule turns out wrong for a
     * value not yet observed: a live channel would be dropped rather than a
     * dead one published. That failure announces itself -- the console's LCD
     * keeps showing the channel while MQTT omits it -- where publishing junk
     * does not. */
    const uint8_t wireless_status = payload[46];

    for (size_t source = 0; source < EM3378D_SENSOR_SOURCES; source++) {
        const uint8_t *block = payload + 9 + source * 9;
        const em3378d_channel_age_t age = em3378d_channel_age(wireless_status, source);
        const bool rf_present = age != EM3378D_CHANNEL_EXPIRED;
        upload->sources[source].age = age;
        for (size_t reading = 0; reading < EM3378D_SENSOR_READINGS; reading++) {
            const uint8_t *raw = block + reading * 3;
            em3378d_sensor_reading_t *decoded = &upload->sources[source].readings[reading];
            const uint16_t temperature_raw = read_le16(raw);
            /* Per field, not per byte. raw[0] is the low half of a little-endian
             * temperature and is legitimately 0xff at -11 C, so a byte-wise test
             * cannot speak for the temperature; only the full 0xffff does.
             * Humidity is a percent, which makes >100 junk and 0xff absent. The
             * previous OR accepted a block with no temperature at all and
             * published 0xffff as roughly 3573 C. */
            decoded->available = rf_present &&
                                 temperature_raw != 0xffffu &&
                                 raw[2] <= 100u;
            decoded->temperature_raw = temperature_raw;
            decoded->humidity_pct = raw[2];
        }
    }

    upload->power_status = payload[45];
    upload->backup_battery_low = (payload[45] & 0x01u) != 0;
    upload->wireless_status = wireless_status;
    upload->pressure_available = payload[47] != 0xff || payload[48] != 0xff;
    upload->pressure_hpa = read_le16(payload + 47);
    upload->local_forecast_available = payload[49] != 0xff;
    upload->local_forecast = payload[49];
    return true;
}
