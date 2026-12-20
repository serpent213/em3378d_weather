#include "em3378d_protocol.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static const uint8_t PING_REQUEST[] = {
    0xaa, 0x3c, 0x57, 0x01, 0x00, 0x95, 0x69, 0xea, 0x21, 0xba,
    0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x04, 0x04, 0xcc, 0x3e,
};

static const uint8_t PING_REPLY[] = {
    0xaa, 0x3c, 0x57, 0x01, 0x00, 0x95, 0x69, 0xea, 0x21, 0xba,
    0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0x05, 0x04, 0xcc, 0x3e,
};

/* The same ping from a console that took the replacement's MAC as its identity
 * after a cold start (2026-12-20). Its header no longer sums to 0x401, so it
 * separates the real checksum from the 1 + sum(10..) rule that only fitted the
 * original identity. */
static const uint8_t PING_REQUEST_NEW_ID[] = {
    0xaa, 0x3c, 0x57, 0x01, 0x58, 0x8c, 0x81, 0x30, 0x32, 0x10,
    0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x18, 0x03, 0xcc, 0x3e,
};

static const uint8_t PING_REPLY_NEW_ID[] = {
    0xaa, 0x3c, 0x57, 0x01, 0x58, 0x8c, 0x81, 0x30, 0x32, 0x10,
    0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0x19, 0x03, 0xcc, 0x3e,
};

static const uint8_t HANDSHAKE_REQUEST[] = {
    0xaa, 0x3c, 0x57, 0x01, 0x00, 0x95, 0x69, 0xea, 0x21, 0xba,
    0x02, 0x02, 0x01, 0x00, 0x00, 0x00, 0x06, 0x04, 0xcc, 0x3e,
};

static const uint8_t HANDSHAKE_REPLY[] = {
    0xaa, 0x3c, 0x57, 0x01, 0x00, 0x95, 0x69, 0xea, 0x21, 0xba,
    0x02, 0x02, 0x00, 0x00, 0x00, 0x00, 0x05, 0x04, 0xcc, 0x3e,
};

static const uint8_t STATUS_REQUEST[] = {
    0xaa, 0x3c, 0x57, 0x01, 0x00, 0x95, 0x69, 0xea, 0x21, 0xba,
    0x57, 0x00, 0x01, 0x00, 0x00, 0x00, 0x59, 0x04, 0xcc, 0x3e,
};

static const uint8_t STATUS_REPLIES[][20] = {
    {0xaa, 0x3c, 0x57, 0x01, 0x00, 0x95, 0x69, 0xea, 0x21, 0xba,
     0x21, 0x01, 0x00, 0x01, 0x00, 0x00, 0x24, 0x04, 0xcc, 0x3e},
    {0xaa, 0x3c, 0x57, 0x01, 0x00, 0x95, 0x69, 0xea, 0x21, 0xba,
     0x22, 0x01, 0x00, 0x01, 0x00, 0x00, 0x25, 0x04, 0xcc, 0x3e},
    {0xaa, 0x3c, 0x57, 0x01, 0x00, 0x95, 0x69, 0xea, 0x21, 0xba,
     0x23, 0x00, 0x00, 0x01, 0x00, 0x00, 0x25, 0x04, 0xcc, 0x3e},
    {0xaa, 0x3c, 0x57, 0x01, 0x00, 0x95, 0x69, 0xea, 0x21, 0xba,
     0x24, 0x00, 0x00, 0x01, 0x00, 0x00, 0x26, 0x04, 0xcc, 0x3e},
    {0xaa, 0x3c, 0x57, 0x01, 0x00, 0x95, 0x69, 0xea, 0x21, 0xba,
     0x25, 0x00, 0x00, 0x01, 0x00, 0x00, 0x27, 0x04, 0xcc, 0x3e},
    {0xaa, 0x3c, 0x57, 0x01, 0x00, 0x95, 0x69, 0xea, 0x21, 0xba,
     0x57, 0x00, 0x00, 0x00, 0x00, 0x00, 0x58, 0x04, 0xcc, 0x3e},
};

static const uint8_t POLL_REQUEST[] = {
    0xaa, 0x3c, 0x57, 0x01, 0x00, 0x95, 0x69, 0xea, 0x21, 0xba,
    0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x02, 0x04, 0xcc, 0x3e,
};

static const uint8_t POLL_REPLY[] = {
    0xaa, 0x3c, 0x57, 0x01, 0x00, 0x95, 0x69, 0xea, 0x21, 0xba,
    0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x02, 0x04, 0xcc, 0x3e,
};

static const uint8_t CURRENT_REQUEST[] = {
    0xaa, 0x3c, 0x57, 0x01, 0x00, 0x95, 0x69, 0xea, 0x21, 0xba,
    0x52, 0x30, 0x01, 0x00, 0x00, 0x00, 0x84, 0x04, 0xcc, 0x3e,
};

static const uint8_t CURRENT_REPLY[] = {
    0xaa, 0x3c, 0x57, 0x01, 0x00, 0x95, 0x69, 0xea, 0x21, 0xba,
    0x52, 0x30, 0x00, 0x00, 0x22, 0x00,
    0x81, 0x0e, 0x1a, 0x08, 0x0e, 0x00, 0x1b, 0x27,
    0x36, 0x06, 0x2e, 0x64, 0x05, 0x04, 0x06, 0xec, 0x27,
    0x8c, 0x00, 0xa6, 0x04, 0xff, 0xff, 0xff, 0xff, 0x05, 0x00,
    0x07, 0x00, 0x46, 0x00, 0xff, 0x64, 0x00, 0x7d, 0x0e, 0xcc, 0x3e,
};

static const uint8_t FORECAST_REQUEST[] = {
    0xaa, 0x3c, 0x57, 0x01, 0x00, 0x95, 0x69, 0xea, 0x21, 0xba,
    0x52, 0x31, 0x01, 0x00, 0x00, 0x00, 0x85, 0x04, 0xcc, 0x3e,
};

static const uint8_t FORECAST_REPLY[] = {
    0xaa, 0x3c, 0x57, 0x01, 0x00, 0x95, 0x69, 0xea, 0x21, 0xba,
    0x52, 0x31, 0x00, 0x00, 0x2b, 0x00,
    0x81, 0x0e, 0x1a, 0x08, 0x0e, 0x00, 0x1b, 0x28,
    0x00, 0x00, 0xff, 0x44, 0x07, 0xd2, 0x05,
    0x06, 0x00, 0xff, 0x26, 0x07, 0x04, 0x06,
    0x08, 0x00, 0xff, 0x86, 0x06, 0xd2, 0x05,
    0x0a, 0x1e, 0xff, 0x18, 0x06, 0xaa, 0x05,
    0x0a, 0x00, 0xff, 0x4a, 0x06, 0x82, 0x05,
    0x4c, 0x0f, 0xcc, 0x3e,
};

static const uint8_t SENSOR_UPLOAD[] = {
    0xaa, 0x3c, 0x57, 0x01, 0x00, 0x95, 0x69, 0xea, 0x21, 0xba,
    0x53, 0x30, 0x01, 0x00, 0x32, 0x00,
    0x01, 0x0e, 0x1a, 0x08, 0x0e, 0x00, 0x1b, 0x28,
    0x00, 0xa8, 0x06, 0x1c, 0xa8, 0x06, 0x20, 0xa3, 0x06, 0x1b,
    0x0f, 0x06, 0x28, 0x13, 0x06, 0x28, 0x0f, 0x06, 0x28,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0x01, 0xfc, 0xff, 0xff, 0xff,
    0x38, 0x1e, 0xcc, 0x3e,
};

static const uint8_t SENSOR_REPLY[] = {
    0xaa, 0x3c, 0x57, 0x01, 0x00, 0x95, 0x69, 0xea, 0x21, 0xba,
    0x53, 0x30, 0x00, 0x00, 0x02, 0x00, 0x4f, 0x4b, 0x20, 0x05, 0xcc, 0x3e,
};

static void test_validation_and_classification(void)
{
    assert(em3378d_frame_valid(PING_REQUEST, sizeof(PING_REQUEST)));
    assert(em3378d_classify_request(PING_REQUEST, sizeof(PING_REQUEST)) == EM3378D_REQUEST_PING);
    assert(em3378d_classify_request(PING_REPLY, sizeof(PING_REPLY)) == EM3378D_REQUEST_UNKNOWN);
    assert(em3378d_frame_valid(PING_REQUEST_NEW_ID, sizeof(PING_REQUEST_NEW_ID)));
    assert(em3378d_classify_request(PING_REQUEST_NEW_ID, sizeof(PING_REQUEST_NEW_ID)) ==
           EM3378D_REQUEST_PING);
    uint8_t reply[sizeof(PING_REPLY_NEW_ID)];
    assert(em3378d_encode_ping_reply(PING_REQUEST_NEW_ID, sizeof(PING_REQUEST_NEW_ID),
                                     reply, sizeof(reply)) == sizeof(reply));
    assert(memcmp(reply, PING_REPLY_NEW_ID, sizeof(reply)) == 0);
    assert(em3378d_classify_request(HANDSHAKE_REQUEST, sizeof(HANDSHAKE_REQUEST)) ==
           EM3378D_REQUEST_HANDSHAKE);
    assert(em3378d_classify_request(CURRENT_REQUEST, sizeof(CURRENT_REQUEST)) ==
           EM3378D_REQUEST_CURRENT_WEATHER);
    assert(em3378d_classify_request(FORECAST_REQUEST, sizeof(FORECAST_REQUEST)) ==
           EM3378D_REQUEST_FORECAST);
    assert(em3378d_classify_request(SENSOR_UPLOAD, sizeof(SENSOR_UPLOAD)) ==
           EM3378D_REQUEST_SENSOR_UPLOAD);
    assert(em3378d_classify_request(STATUS_REQUEST, sizeof(STATUS_REQUEST)) ==
           EM3378D_REQUEST_STATUS);
    assert(em3378d_classify_request(POLL_REQUEST, sizeof(POLL_REQUEST)) ==
           EM3378D_REQUEST_POLL);

    uint8_t corrupt[sizeof(PING_REQUEST)];
    memcpy(corrupt, PING_REQUEST, sizeof(corrupt));
    corrupt[17]++;
    assert(!em3378d_frame_valid(corrupt, sizeof(corrupt)));
    assert(em3378d_classify_request(corrupt, sizeof(corrupt)) == EM3378D_REQUEST_INVALID);
    memcpy(corrupt, PING_REQUEST, sizeof(corrupt));
    corrupt[16]++;
    assert(!em3378d_frame_valid(corrupt, sizeof(corrupt)));

    static const uint8_t retry_subtypes[] = {0xf8, 0xfc, 0xfd, 0xfe, 0xff};
    for (size_t i = 0; i < sizeof(retry_subtypes); i++) {
        uint8_t retry[sizeof(PING_REQUEST)];
        memcpy(retry, PING_REQUEST, sizeof(retry));
        retry[10] = 0xee;
        retry[11] = retry_subtypes[i];
        retry[12] = retry[13] = retry[14] = retry[15] = 0;
        retry[16] = (uint8_t)(0xef + retry_subtypes[i]);
        uint32_t sum = 0;
        for (size_t j = 0; j < 16; j++) {
            sum += retry[j];
        }
        retry[17] = (uint8_t)(sum >> 8);
        assert(em3378d_frame_valid(retry, sizeof(retry)));
        assert(em3378d_classify_request(retry, sizeof(retry)) == EM3378D_REQUEST_RETRY);
    }
}

static void test_exact_encoders(void)
{
    uint8_t out[EM3378D_FRAME_MAX];
    size_t len = em3378d_encode_ping_reply(PING_REQUEST, sizeof(PING_REQUEST), out, sizeof(out));
    assert(len == sizeof(PING_REPLY));
    assert(memcmp(out, PING_REPLY, len) == 0);

    len = em3378d_encode_handshake_reply(HANDSHAKE_REQUEST, sizeof(HANDSHAKE_REQUEST),
                                          out, sizeof(out));
    assert(len == sizeof(HANDSHAKE_REPLY));
    assert(memcmp(out, HANDSHAKE_REPLY, len) == 0);

    for (size_t stage = 0; stage < 6; stage++) {
        len = em3378d_encode_status_reply(STATUS_REQUEST, sizeof(STATUS_REQUEST), stage,
                                           out, sizeof(out));
        assert(len == sizeof(STATUS_REPLIES[stage]));
        assert(memcmp(out, STATUS_REPLIES[stage], len) == 0);
    }

    len = em3378d_encode_poll_reply(POLL_REQUEST, sizeof(POLL_REQUEST), out, sizeof(out));
    assert(len == sizeof(POLL_REPLY));
    assert(memcmp(out, POLL_REPLY, len) == 0);

    len = em3378d_encode_sensor_ok(SENSOR_UPLOAD, sizeof(SENSOR_UPLOAD), out, sizeof(out));
    assert(len == sizeof(SENSOR_REPLY));
    assert(memcmp(out, SENSOR_REPLY, len) == 0);

    const em3378d_current_weather_t current = {
        .timestamp = {0x1a, 0x08, 0x0e, 0x00, 0x1b, 0x27},
        .temperature_raw = 0x0636,
        .humidity_pct = 0x2e,
        .dew_point_raw = 0x0564,
        .feels_like_raw = 0x0604,
        .pressure_decihpa = 0x27ec,
        .wind_speed_decikmh = 0x008c,
        .wind_direction_decidegrees = 0x04a6,
    };
    len = em3378d_encode_current_weather(CURRENT_REQUEST, sizeof(CURRENT_REQUEST),
                                         &current, out, sizeof(out));
    assert(len == sizeof(CURRENT_REPLY));
    assert(memcmp(out, CURRENT_REPLY, len) == 0);

    const em3378d_forecast_t forecast = {
        .timestamp = {0x1a, 0x08, 0x0e, 0x00, 0x1b, 0x28},
        .days = {
            {0x00, 0x00, 0x0744, 0x05d2},
            {0x06, 0x00, 0x0726, 0x0604},
            {0x08, 0x00, 0x0686, 0x05d2},
            {0x0a, 0x1e, 0x0618, 0x05aa},
            {0x0a, 0x00, 0x064a, 0x0582},
        },
    };
    len = em3378d_encode_forecast(FORECAST_REQUEST, sizeof(FORECAST_REQUEST),
                                  &forecast, out, sizeof(out));
    assert(len == sizeof(FORECAST_REPLY));
    assert(memcmp(out, FORECAST_REPLY, len) == 0);
}

static void test_temperature_conversion(void)
{
    assert(em3378d_temperature_raw_to_millicelsius(0x0636) == 20556);
    assert(em3378d_temperature_millicelsius_to_raw(20556) == 0x0636);
    assert(em3378d_temperature_raw_to_millicelsius(0x05d2) == 15000);
    assert(em3378d_temperature_millicelsius_to_raw(15000) == 0x05d2);
}

static void test_sensor_upload_decoder(void)
{
    em3378d_sensor_upload_t upload;
    assert(em3378d_decode_sensor_upload(SENSOR_UPLOAD, sizeof(SENSOR_UPLOAD), &upload));
    assert(upload.timestamp.year_since_2000 == 0x1a);
    assert(upload.timestamp.second == 0x28);
    assert(upload.weather_refresh_status == 0);
    assert(upload.sources[0].readings[0].available);
    assert(upload.sources[0].readings[0].temperature_raw == 0x06a8);
    assert(upload.sources[0].readings[0].humidity_pct == 28);
    assert(upload.sources[1].readings[0].available);
    assert(upload.sources[1].readings[0].temperature_raw == 0x060f);
    assert(!upload.sources[2].readings[0].available);
    assert(!upload.sources[3].readings[0].available);
    assert(upload.power_status == 0x01);
    assert(upload.backup_battery_low);
    assert(upload.wireless_status == 0xfc);
    assert(upload.sources[0].age == EM3378D_CHANNEL_LIVE);
    assert(upload.sources[1].age == EM3378D_CHANNEL_LIVE);
    assert(upload.sources[2].age == EM3378D_CHANNEL_EXPIRED);
    assert(upload.sources[3].age == EM3378D_CHANNEL_EXPIRED);
    assert(!upload.pressure_available);
    assert(!upload.local_forecast_available);
}

/* Frame layout of SENSOR_UPLOAD, for the mutations below: the 50-byte payload
 * starts at 16, so source s occupies 25 + s*9 (0 indoor, 1..3 remote) and
 * wirelessStatus sits at 62. The last four bytes are two check bytes and the
 * cc 3e trailer. */
#define UPLOAD_SOURCE(s) (25u + (s) * 9u)
#define UPLOAD_WIRELESS_STATUS 62u

static void reseal_upload(uint8_t *frame, size_t len)
{
    uint32_t sum = 0;
    for (size_t i = 0; i < len - 4; i++) {
        sum += frame[i];
    }
    frame[len - 4] = (uint8_t)sum;
    frame[len - 3] = (uint8_t)(sum >> 8);
}

static void put_reading(uint8_t *frame, size_t source, uint16_t raw, uint8_t humidity)
{
    uint8_t *block = frame + UPLOAD_SOURCE(source);
    block[0] = (uint8_t)raw;
    block[1] = (uint8_t)(raw >> 8);
    block[2] = humidity;
}

static void test_sensor_gate(void)
{
    uint8_t frame[sizeof(SENSOR_UPLOAD)];
    em3378d_sensor_upload_t upload;

    /* A stray OOK decode lands a plausible -25 C in channel 2, which the
     * console is not reporting as live. The block alone would accept it. */
    memcpy(frame, SENSOR_UPLOAD, sizeof(frame));
    put_reading(frame, 2, 0x0302, 53);
    reseal_upload(frame, sizeof(frame));
    assert(em3378d_decode_sensor_upload(frame, sizeof(frame), &upload));
    assert(frame[UPLOAD_WIRELESS_STATUS] == 0xfc); /* channel 2 pair is 0b11 */
    assert(!upload.sources[2].readings[0].available);

    /* Same block, but now wirelessStatus agrees that channel 2 is live. The
     * gate must not be a blanket refusal. */
    frame[UPLOAD_WIRELESS_STATUS] = 0xf0;
    reseal_upload(frame, sizeof(frame));
    assert(em3378d_decode_sensor_upload(frame, sizeof(frame), &upload));
    assert(upload.sources[2].readings[0].available);
    assert(upload.sources[2].readings[0].temperature_raw == 0x0302);

    /* Temperature absent, humidity present. The old byte-wise OR called this
     * available and published 0xffff as roughly 3573 C. */
    memcpy(frame, SENSOR_UPLOAD, sizeof(frame));
    put_reading(frame, 1, 0xffff, 40);
    reseal_upload(frame, sizeof(frame));
    assert(em3378d_decode_sensor_upload(frame, sizeof(frame), &upload));
    assert(!upload.sources[1].readings[0].available);

    /* Humidity is a percent; 200 is not a reading. */
    memcpy(frame, SENSOR_UPLOAD, sizeof(frame));
    put_reading(frame, 1, 0x060f, 200);
    reseal_upload(frame, sizeof(frame));
    assert(em3378d_decode_sensor_upload(frame, sizeof(frame), &upload));
    assert(!upload.sources[1].readings[0].available);

    /* A low byte of 0xff is legitimate: raw 0x03ff is about -11 C. A byte-wise
     * test would have been wrong about this one in the other direction. */
    memcpy(frame, SENSOR_UPLOAD, sizeof(frame));
    put_reading(frame, 1, 0x03ff, 61);
    reseal_upload(frame, sizeof(frame));
    assert(em3378d_decode_sensor_upload(frame, sizeof(frame), &upload));
    assert(upload.sources[1].readings[0].available);
    assert(em3378d_temperature_raw_to_millicelsius(0x03ff) < -10000);

    /* Indoor is wired and carries no wirelessStatus bits, so it survives an
     * offset 46 that declares every remote channel absent. */
    memcpy(frame, SENSOR_UPLOAD, sizeof(frame));
    frame[UPLOAD_WIRELESS_STATUS] = 0xff;
    reseal_upload(frame, sizeof(frame));
    assert(em3378d_decode_sensor_upload(frame, sizeof(frame), &upload));
    assert(upload.sources[0].readings[0].available);
    assert(!upload.sources[1].readings[0].available);
}

static void test_channel_age(void)
{
    /* Values from the 2026-08-14 capture: fe/fc channel 1 only, fb/f3 channel
     * 2 only, cf channel 3 only, ce/cc channels 1 and 3. */
    assert(em3378d_channel_age(0xff, 1) == EM3378D_CHANNEL_EXPIRED);
    assert(em3378d_channel_age(0xfe, 1) == EM3378D_CHANNEL_HELD);
    assert(em3378d_channel_age(0xfc, 1) == EM3378D_CHANNEL_LIVE);
    assert(em3378d_channel_age(0xfb, 2) == EM3378D_CHANNEL_HELD);
    assert(em3378d_channel_age(0xf3, 2) == EM3378D_CHANNEL_LIVE);
    assert(em3378d_channel_age(0xcf, 3) == EM3378D_CHANNEL_LIVE);
    assert(em3378d_channel_age(0xcf, 1) == EM3378D_CHANNEL_EXPIRED);
    assert(em3378d_channel_age(0xce, 1) == EM3378D_CHANNEL_HELD);
    assert(em3378d_channel_age(0xce, 3) == EM3378D_CHANNEL_LIVE);
    /* Indoor is wired and never ages. */
    assert(em3378d_channel_age(0xff, 0) == EM3378D_CHANNEL_LIVE);

    /* A held channel still carries its last reading, and the decoder must
     * keep publishing it: the console does the same on its LCD. */
    uint8_t frame[sizeof(SENSOR_UPLOAD)];
    em3378d_sensor_upload_t upload;
    memcpy(frame, SENSOR_UPLOAD, sizeof(frame));
    frame[UPLOAD_WIRELESS_STATUS] = 0xfe;
    reseal_upload(frame, sizeof(frame));
    assert(em3378d_decode_sensor_upload(frame, sizeof(frame), &upload));
    assert(upload.sources[1].age == EM3378D_CHANNEL_HELD);
    assert(upload.sources[1].readings[0].available);

    /* powerStatus 0x02: cells fitted and healthy, bit 1 set (meaning unknown). */
    memcpy(frame, SENSOR_UPLOAD, sizeof(frame));
    frame[16 + 45] = 0x02;
    reseal_upload(frame, sizeof(frame));
    assert(em3378d_decode_sensor_upload(frame, sizeof(frame), &upload));
    assert(!upload.backup_battery_low);
    assert(upload.power_status == 0x02);
}

int main(void)
{
    test_validation_and_classification();
    test_exact_encoders();
    test_temperature_conversion();
    test_sensor_upload_decoder();
    test_sensor_gate();
    test_channel_age();
    puts("em3378d protocol tests passed");
    return 0;
}
