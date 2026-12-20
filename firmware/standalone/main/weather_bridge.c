#include "weather_bridge.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cJSON.h"
#include "driver/gpio.h"
#include "esp_app_desc.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_https_ota.h"
#include "esp_ota_ops.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mqtt_client.h"
#include "network_provisioning/manager.h"
#include "network_provisioning/scheme_ble.h"
#include "nvs.h"
#include "nvs_flash.h"

#define MQTT_HOST_DEFAULT "ha.fritz.box"
#define MQTT_PORT_DEFAULT 1883
#define NTP_HOST_DEFAULT "pool.ntp.org"
/* POSIX TZ string; the console is told local time. */
#define TZ_DEFAULT "CET-1CEST,M3.5.0,M10.5.0/3"
#define MQTT_FORECAST_TOPIC "em3378d/forecast"
#define MQTT_STATE_TOPIC "em3378d/state"
#define MQTT_STATUS_TOPIC "em3378d/status"
#define MQTT_OTA_TOPIC "em3378d/ota"
#define MQTT_OTA_STATUS_TOPIC "em3378d/ota/status"
#define MQTT_CONFIG_TOPIC "em3378d/config"
#define MQTT_CONFIG_STATUS_TOPIC "em3378d/config/status"
#define MQTT_DEBUG_TOPIC "em3378d/debug"
#define DEBUG_COMMAND_MAX 192
#define PROVISIONING_POP "em3378d"
#define RESET_BUTTON GPIO_NUM_9

/* Everything that survives a reboot, NVS namespace "weather". */
typedef struct {
    char host[64];
    uint16_t port;
    char username[33];
    char password[65];
    char ntp_host[64];
    char tz[64];
} bridge_settings_t;

static const char *TAG = "weather_bridge";
static bridge_settings_t s_settings;
static SemaphoreHandle_t s_weather_mutex;
static em3378d_current_weather_t s_current;
static em3378d_forecast_t s_forecast;
static bool s_weather_valid;
static bool s_provisioning;
static bool s_barometer_present;
static bool s_mqtt_connected;
static esp_mqtt_client_handle_t s_mqtt;
static esp_netif_t *s_netif;
static weather_bridge_link_callback_t s_link_callback;
static weather_bridge_debug_callback_t s_debug_callback;

static bool json_number(const cJSON *object, const char *name, double *value)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
    if (!cJSON_IsNumber(item)) {
        return false;
    }
    *value = item->valuedouble;
    return true;
}

static uint8_t clamp_percent(double value)
{
    if (value < 0.0) {
        return 0;
    }
    if (value > 100.0) {
        return 100;
    }
    return (uint8_t)(value + 0.5);
}

static uint16_t clamp_u16(double value)
{
    if (value < 0.0) {
        return 0;
    }
    if (value > 65535.0) {
        return 65535;
    }
    return (uint16_t)(value + 0.5);
}

static uint16_t temperature_raw(double celsius)
{
    int32_t millicelsius = (int32_t)(celsius * 1000.0 +
                                     (celsius >= 0.0 ? 0.5 : -0.5));
    return em3378d_temperature_millicelsius_to_raw(millicelsius);
}

/* Home Assistant condition string -> LCD condition code.
 *
 * The code indexes an art table inside the console; it is not itself a segment
 * bitmap, though the art it selects is built from independent segments. Codes
 * 0x00-0x20 were identified by sweeping them through the four future forecast
 * panels on 2026-09-11; anything above 0x20 falls back to the console's own
 * default art. See protocol.md, "52/31 condition codes".
 *
 * The two vocabularies do not line up evenly. Home Assistant is finer-grained
 * for wind, so several of its conditions share a code; the panel is finer for
 * precipitation -- it distinguishes patchy from heavy rain and three snow
 * densities, which no Home Assistant condition expresses -- so those bands are
 * entered in the middle rather than at an edge.
 */
static const struct {
    const char *condition;
    uint8_t code;
} CONDITION_CODES[] = {
    {"sunny",           0x00}, /* sun alone */
    /* No night artwork exists on this panel: the sun segment is the only way to
     * say "clear", so a clear night reads as a sunny day. */
    {"clear-night",     0x00},
    {"partlycloudy",    0x04}, /* sun + 2 clouds */
    {"cloudy",          0x0a}, /* clouds, sun segment off */
    {"rainy",           0x0c}, /* drops, upper rows */
    {"pouring",         0x0d}, /* drops, all rows */
    /* The panel has no bolt without rain, so dry lightning borrows the thunder
     * artwork. Wrong in the direction that overstates rather than hides. */
    {"lightning",       0x10},
    {"lightning-rainy", 0x10}, /* bolt + rain */
    {"snowy",           0x14}, /* flakes, all rows */
    {"snowy-rainy",     0x1a}, /* flakes + drops */
    {"hail",            0x18}, /* filled blobs */
    {"fog",             0x1c}, /* wave segments */
    {"windy",           0x20}, /* clouds + wind swirl */
    {"windy-variant",   0x20},
    /* "exceptional" is whatever the upstream forecast could not classify, so
     * there is nothing honest to draw. Cloudy is the least assertive icon. */
    {"exceptional",     0x0a},
};

#define CONDITION_CODE_FALLBACK 0x0a /* Cloudy */

static uint8_t condition_code(const char *condition)
{
    if (!condition) {
        return CONDITION_CODE_FALLBACK;
    }
    for (size_t i = 0; i < sizeof(CONDITION_CODES) / sizeof(CONDITION_CODES[0]); i++) {
        if (strcmp(condition, CONDITION_CODES[i].condition) == 0) {
            return CONDITION_CODES[i].code;
        }
    }
    return CONDITION_CODE_FALLBACK;
}

static bool parse_forecast(const char *data, size_t len)
{
    cJSON *root = cJSON_ParseWithLength(data, len);
    if (!root) {
        return false;
    }

    em3378d_current_weather_t current = {0};
    em3378d_forecast_t forecast = {0};
    double temperature;
    double humidity;
    double dew_point;
    double feels_like;
    double pressure;
    double wind_speed;
    double wind_direction;
    const cJSON *days = cJSON_GetObjectItemCaseSensitive(root, "forecast");

    bool valid = json_number(root, "temperature_c", &temperature) &&
                 json_number(root, "humidity_pct", &humidity) &&
                 json_number(root, "dew_point_c", &dew_point) &&
                 json_number(root, "feels_like_c", &feels_like) &&
                 json_number(root, "pressure_hpa", &pressure) &&
                 json_number(root, "wind_speed_kmh", &wind_speed) &&
                 json_number(root, "wind_direction_deg", &wind_direction) &&
                 cJSON_IsArray(days) &&
                 cJSON_GetArraySize(days) >= EM3378D_FORECAST_DAYS;

    current.temperature_raw = temperature_raw(temperature);
    current.humidity_pct = clamp_percent(humidity);
    current.dew_point_raw = temperature_raw(dew_point);
    current.feels_like_raw = temperature_raw(feels_like);
    current.pressure_decihpa = clamp_u16(pressure * 10.0);
    current.wind_speed_decikmh = clamp_u16(wind_speed * 10.0);
    current.wind_direction_decidegrees = clamp_u16(wind_direction * 10.0);

    for (size_t i = 0; valid && i < EM3378D_FORECAST_DAYS; i++) {
        const cJSON *day = cJSON_GetArrayItem(days, (int)i);
        const cJSON *condition = cJSON_GetObjectItemCaseSensitive(day, "condition");
        double precipitation;
        double high;
        double low;
        valid = cJSON_IsObject(day) && cJSON_IsString(condition) &&
                json_number(day, "precipitation_probability", &precipitation) &&
                json_number(day, "temperature_c", &high) &&
                json_number(day, "low_temperature_c", &low);
        if (valid) {
            forecast.days[i].condition_code = condition_code(condition->valuestring);
            /* Optional raw override, used by tools/icon_sweep.py to put chosen
             * codes on the panel; this is how the condition table was mapped.
             * The key is absent from every message Home Assistant publishes,
             * so the normal path is untouched; `condition` stays required so a
             * malformed sweep payload still fails the same validation as any
             * other. */
            double raw_code;
            if (json_number(day, "condition_code", &raw_code) &&
                raw_code >= 0.0 && raw_code <= 255.0) {
                forecast.days[i].condition_code = (uint8_t)raw_code;
            }
            forecast.days[i].precipitation_probability_pct = clamp_percent(precipitation);
            forecast.days[i].high_temperature_raw = temperature_raw(high);
            forecast.days[i].low_temperature_raw = temperature_raw(low);
        }
    }

    if (valid) {
        xSemaphoreTake(s_weather_mutex, portMAX_DELAY);
        s_current = current;
        s_forecast = forecast;
        s_weather_valid = true;
        xSemaphoreGive(s_weather_mutex);
    }
    cJSON_Delete(root);
    return valid;
}

static void load_settings(void)
{
    snprintf(s_settings.host, sizeof(s_settings.host), "%s", MQTT_HOST_DEFAULT);
    s_settings.port = MQTT_PORT_DEFAULT;
    s_settings.username[0] = '\0';
    s_settings.password[0] = '\0';
    snprintf(s_settings.ntp_host, sizeof(s_settings.ntp_host), "%s", NTP_HOST_DEFAULT);
    snprintf(s_settings.tz, sizeof(s_settings.tz), "%s", TZ_DEFAULT);

    nvs_handle_t nvs;
    if (nvs_open("weather", NVS_READONLY, &nvs) != ESP_OK) {
        return;
    }
    size_t length = sizeof(s_settings.host);
    nvs_get_str(nvs, "mqtt_host", s_settings.host, &length);
    uint16_t port;
    if (nvs_get_u16(nvs, "mqtt_port", &port) == ESP_OK && port != 0) {
        s_settings.port = port;
    }
    length = sizeof(s_settings.username);
    nvs_get_str(nvs, "mqtt_user", s_settings.username, &length);
    length = sizeof(s_settings.password);
    nvs_get_str(nvs, "mqtt_pass", s_settings.password, &length);
    length = sizeof(s_settings.ntp_host);
    nvs_get_str(nvs, "ntp_host", s_settings.ntp_host, &length);
    length = sizeof(s_settings.tz);
    nvs_get_str(nvs, "tz", s_settings.tz, &length);
    nvs_close(nvs);
}

static esp_err_t save_settings(const bridge_settings_t *settings)
{
    nvs_handle_t nvs = 0;
    esp_err_t err = nvs_open("weather", NVS_READWRITE, &nvs);
    if (err == ESP_OK) err = nvs_set_str(nvs, "mqtt_host", settings->host);
    if (err == ESP_OK) err = nvs_set_u16(nvs, "mqtt_port", settings->port);
    if (err == ESP_OK) err = nvs_set_str(nvs, "mqtt_user", settings->username);
    if (err == ESP_OK) err = nvs_set_str(nvs, "mqtt_pass", settings->password);
    if (err == ESP_OK) err = nvs_set_str(nvs, "ntp_host", settings->ntp_host);
    if (err == ESP_OK) err = nvs_set_str(nvs, "tz", settings->tz);
    if (err == ESP_OK) err = nvs_commit(nvs);
    if (nvs) nvs_close(nvs);
    return err;
}

static bool copy_json_string(const cJSON *root, const char *name,
                             char *destination, size_t size)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, name);
    if (!item) {
        return true;
    }
    if (!cJSON_IsString(item) || strlen(item->valuestring) >= size) {
        return false;
    }
    snprintf(destination, size, "%s", item->valuestring);
    return true;
}

/* Any subset of {"host","port","username","password","ntp","tz"}; omitted keys
 * keep their current value. Shared by the provisioning endpoint and the config
 * topic so the two cannot drift apart on what they accept. */
static bool parse_settings_json(const char *text, size_t length,
                                bridge_settings_t *out)
{
    cJSON *root = cJSON_ParseWithLength(text, length);
    bridge_settings_t candidate = s_settings;
    bool valid = root && copy_json_string(root, "host", candidate.host, sizeof(candidate.host)) &&
                 copy_json_string(root, "username", candidate.username, sizeof(candidate.username)) &&
                 copy_json_string(root, "password", candidate.password, sizeof(candidate.password)) &&
                 copy_json_string(root, "ntp", candidate.ntp_host, sizeof(candidate.ntp_host)) &&
                 copy_json_string(root, "tz", candidate.tz, sizeof(candidate.tz));
    const cJSON *port = root ? cJSON_GetObjectItemCaseSensitive(root, "port") : NULL;
    if (port && (!cJSON_IsNumber(port) || port->valuedouble < 1 || port->valuedouble > 65535)) {
        valid = false;
    } else if (port) {
        candidate.port = (uint16_t)port->valueint;
    }
    if (candidate.host[0] == '\0' || candidate.ntp_host[0] == '\0' || candidate.tz[0] == '\0') {
        valid = false;
    }
    cJSON_Delete(root);
    if (valid) {
        *out = candidate;
    }
    return valid;
}

/* The "custom-data" provisioning endpoint. */
static esp_err_t mqtt_provisioning_handler(uint32_t session_id, const uint8_t *input,
                                           ssize_t input_len, uint8_t **output,
                                           ssize_t *output_len, void *context)
{
    (void)session_id;
    (void)context;
    bridge_settings_t candidate;
    bool valid = parse_settings_json((const char *)input, (size_t)input_len, &candidate);

    esp_err_t err = valid ? save_settings(&candidate) : ESP_ERR_INVALID_ARG;
    if (err == ESP_OK) {
        s_settings = candidate;
    }

    const char *reply = err == ESP_OK ? "{\"status\":\"ok\"}" :
                                        "{\"status\":\"invalid\"}";
    *output = (uint8_t *)strdup(reply);
    if (!*output) {
        return ESP_ERR_NO_MEM;
    }
    *output_len = (ssize_t)strlen(reply);
    return ESP_OK;
}

/* One MQTT discovery document. `component` is "sensor" or "binary_sensor".
 *
 * Every entity reads its value out of the em3378d/state JSON with a template
 * on `key`. A key that is JSON null renders as "None", which Home Assistant's
 * MQTT platform maps to unknown -- that is how a channel that stops being
 * heard disappears instead of freezing at its last reading. Booleans render as
 * "True"/"False", hence the payload_on/payload_off pair on binary sensors. */
static void publish_discovery_entity(const char *component, const char *id,
                                     const char *name, const char *key,
                                     const char *unit, const char *device_class)
{
    char topic[128];
    snprintf(topic, sizeof(topic), "homeassistant/%s/em3378d/%s/config", component, id);
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "name", name);
    cJSON_AddStringToObject(root, "unique_id", id);
    cJSON_AddStringToObject(root, "state_topic", MQTT_STATE_TOPIC);
    cJSON_AddStringToObject(root, "availability_topic", MQTT_STATUS_TOPIC);
    char value_template[96];
    snprintf(value_template, sizeof(value_template), "{{ value_json.%s }}", key);
    cJSON_AddStringToObject(root, "value_template", value_template);
    if (strcmp(component, "binary_sensor") == 0) {
        cJSON_AddStringToObject(root, "payload_on", "True");
        cJSON_AddStringToObject(root, "payload_off", "False");
    } else {
        cJSON_AddStringToObject(root, "state_class", "measurement");
    }
    if (unit) cJSON_AddStringToObject(root, "unit_of_measurement", unit);
    if (device_class) cJSON_AddStringToObject(root, "device_class", device_class);
    cJSON *device = cJSON_AddObjectToObject(root, "device");
    cJSON *identifiers = cJSON_AddArrayToObject(device, "identifiers");
    cJSON_AddItemToArray(identifiers, cJSON_CreateString("em3378d_weather_station"));
    cJSON_AddStringToObject(device, "name", "Emax weather station");
    cJSON_AddStringToObject(device, "manufacturer", "Emax");
    cJSON_AddStringToObject(device, "model", "EM3378D");
    /* Which build is actually running. IDF fills `version` from git describe,
     * so this is the commit the image was built from. Reported on the device
     * rather than in the state topic: it changes only across a reboot, and the
     * discovery documents are retained and republished on every connect, so
     * after an OTA the new value is in place without costing a field on every
     * sensor publish. Until this existed, confirming an update meant inferring
     * it from which keys had appeared in em3378d/state. */
    const esp_app_desc_t *running = esp_app_get_description();
    char firmware[96];
    snprintf(firmware, sizeof(firmware), "%.32s (%.16s, IDF %.32s)",
             running->version, running->date, running->idf_ver);
    cJSON_AddStringToObject(device, "sw_version", firmware);
    char *payload = cJSON_PrintUnformatted(root);
    if (payload) {
        esp_mqtt_client_publish(s_mqtt, topic, payload, 0, 1, 1);
        free(payload);
    }
    cJSON_Delete(root);
}

static void publish_discovery_sensor(const char *id, const char *name, const char *key,
                                     const char *unit, const char *device_class)
{
    publish_discovery_entity("sensor", id, name, key, unit, device_class);
}

static void publish_discovery(void)
{
    publish_discovery_sensor("em3378d_indoor_temperature", "Indoor temperature",
                             "indoor_temperature_c", "°C", "temperature");
    publish_discovery_sensor("em3378d_indoor_humidity", "Indoor humidity",
                             "indoor_humidity_pct", "%", "humidity");
    for (unsigned i = 1; i <= 3; i++) {
        char id[48];
        char name[48];
        char key[48];
        snprintf(id, sizeof(id), "em3378d_channel_%u_temperature", i);
        snprintf(name, sizeof(name), "Channel %u temperature", i);
        snprintf(key, sizeof(key), "channel_%u_temperature_c", i);
        publish_discovery_sensor(id, name, key, "°C", "temperature");
        snprintf(id, sizeof(id), "em3378d_channel_%u_humidity", i);
        snprintf(name, sizeof(name), "Channel %u humidity", i);
        snprintf(key, sizeof(key), "channel_%u_humidity_pct", i);
        publish_discovery_sensor(id, name, key, "%", "humidity");
        /* The console's own early warning: it has not heard the sensor for an
         * hour and will drop the reading after another. */
        snprintf(id, sizeof(id), "em3378d_channel_%u_stale", i);
        snprintf(name, sizeof(name), "Channel %u signal lost", i);
        snprintf(key, sizeof(key), "channel_%u_stale", i);
        publish_discovery_entity("binary_sensor", id, name, key, NULL, "problem");
    }
    publish_discovery_entity("binary_sensor", "em3378d_backup_battery_low",
                             "Backup battery low", "backup_battery_low", NULL, "battery");
    publish_discovery_sensor("em3378d_wifi_rssi", "Wi-Fi signal strength",
                             "wifi_rssi_dbm", "dBm", "signal_strength");
    if (s_barometer_present) {
        publish_discovery_sensor("em3378d_bmp388_temperature", "BMP388 temperature",
                                 "bmp388_temperature_c", "°C", "temperature");
        publish_discovery_sensor("em3378d_bmp388_pressure", "BMP388 pressure",
                                 "bmp388_pressure_hpa", "hPa", "atmospheric_pressure");
    }
}

/* ---- OTA ----------------------------------------------------------------
 *
 * Publish an image URL to em3378d/ota and the board fetches it and reboots.
 * The board sits inside the console, so once it is mounted USB is not a
 * realistic way to change anything.
 *
 * Rollback is armed in sdkconfig: a freshly written image boots in
 * PENDING_VERIFY and reverts on the next restart unless it confirms itself.
 * This confirms only from the MQTT connect handler, so the test an image has
 * to pass is "reaches the broker" -- which is exactly the capability needed to
 * push a replacement. An image that boots but cannot be talked to undoes
 * itself rather than stranding the board.
 */
#define LED_OTA_FETCH_A   16, 0, 16   /* magenta, alternating with B to show life */
#define LED_OTA_FETCH_B    4, 0,  4
#define LED_OTA_FINISH    16, 16, 0   /* yellow: verifying and activating */
#define LED_OTA_OK         0, 24, 0   /* green: written, about to reboot */
#define LED_OTA_FAIL      24, 0,  0   /* red: held briefly, then the LED is released */

static weather_bridge_led_callback_t s_led;
static char s_ota_url[256];
static volatile bool s_ota_running;

static void ota_status(const char *text)
{
    if (s_mqtt) {
        esp_mqtt_client_publish(s_mqtt, MQTT_OTA_STATUS_TOPIC, text, 0, 1, 0);
    }
}

/* Called on every MQTT connect; does nothing unless this boot is on trial. */
static void ota_confirm_if_pending(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    if (!running || esp_ota_get_state_partition(running, &state) != ESP_OK) {
        return;
    }
    if (state != ESP_OTA_IMG_PENDING_VERIFY) {
        return;
    }
    if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
        ESP_LOGW(TAG, "OTA image confirmed: broker reachable from %s", running->label);
        ota_status("confirmed");
    } else {
        ESP_LOGE(TAG, "could not confirm OTA image; it will roll back");
    }
}

static void ota_led(uint8_t r, uint8_t g, uint8_t b, bool hold)
{
    if (s_led) {
        s_led(r, g, b, hold);
    }
}

/* Fetched in ranged chunks rather than as one long stream.
 *
 * A single 1.7 MB GET does not survive this link: at about -88 dBm the first
 * attempt aborted mid-transfer with errno 113 while the MQTT socket timed out
 * underneath it. Ranged requests keep each transfer short, so a stall costs one
 * chunk instead of the whole image, and they give a progress figure worth
 * publishing. Weak radio remains the underlying problem; this only stops it
 * being fatal. */
#define OTA_CHUNK_BYTES (32 * 1024)

static void ota_task(void *argument)
{
    (void)argument;
    esp_http_client_config_t http = {
        .url = s_ota_url,
        .timeout_ms = 20000,
        .keep_alive_enable = true,
    };
    esp_https_ota_config_t config = {
        .http_config = &http,
        .partial_http_download = true,
        .max_http_request_size = OTA_CHUNK_BYTES,
    };

    ESP_LOGW(TAG, "OTA starting from %s", s_ota_url);
    ota_status("fetching");
    ota_led(LED_OTA_FETCH_A, true);

    esp_https_ota_handle_t handle = NULL;
    esp_err_t err = esp_https_ota_begin(&config, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA begin failed: %s", esp_err_to_name(err));
        goto failed;
    }

    /* Anyone who can publish to em3378d/ota can hand this board an image. The
     * app descriptor at least rejects an ESP-IDF project that is not this one;
     * it is not a signature. The name is matched by prefix so a rename of the
     * CMake project does not strand boards running the previous name. */
    /* Zero-initialised on purpose: every error path in
     * esp_https_ota_get_img_desc returns before writing the struct, so on
     * failure project_name would otherwise be indeterminate stack memory. The
     * two failures are reported apart because they mean different things --
     * an unreadable descriptor is a broken fetch, not a wrong image. */
    esp_app_desc_t incoming = {0};
    err = esp_https_ota_get_img_desc(handle, &incoming);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA image descriptor unreadable: %s", esp_err_to_name(err));
        esp_https_ota_abort(handle);
        goto failed;
    }
    if (strncmp(incoming.project_name, "em3378d", 7) != 0) {
        ESP_LOGE(TAG, "OTA image rejected: project \"%.32s\"", incoming.project_name);
        esp_https_ota_abort(handle);
        err = ESP_ERR_INVALID_VERSION;
        goto failed;
    }
    ESP_LOGI(TAG, "OTA image %s %s", incoming.project_name, incoming.version);

    int total = esp_https_ota_get_image_size(handle);
    int last_percent = -1;
    bool tick = false;
    while ((err = esp_https_ota_perform(handle)) == ESP_ERR_HTTPS_OTA_IN_PROGRESS) {
        tick = !tick;
        /* Not a ternary: the colour macros expand to comma-separated argument
         * lists, which a ternary would swallow. */
        if (tick) {
            ota_led(LED_OTA_FETCH_A, true);
        } else {
            ota_led(LED_OTA_FETCH_B, true);
        }
        if (total > 0) {
            int percent = esp_https_ota_get_image_len_read(handle) * 100 / total;
            if (percent >= last_percent + 10) {
                last_percent = percent - (percent % 10);
                char text[24];
                snprintf(text, sizeof(text), "fetching %d%%", last_percent);
                ota_status(text);
                ESP_LOGI(TAG, "OTA %s", text);
            }
        }
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA transfer failed: %s", esp_err_to_name(err));
        esp_https_ota_abort(handle);
        goto failed;
    }

    ota_status("verifying");
    ota_led(LED_OTA_FINISH, true);
    if (!esp_https_ota_is_complete_data_received(handle)) {
        ESP_LOGE(TAG, "OTA image truncated");
        esp_https_ota_abort(handle);
        err = ESP_ERR_INVALID_SIZE;
        goto failed;
    }
    err = esp_https_ota_finish(handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA finish failed: %s", esp_err_to_name(err));
        goto failed;
    }

    ESP_LOGW(TAG, "OTA written, restarting");
    ota_status("written, restarting");
    ota_led(LED_OTA_OK, true);
    /* Let the status publish leave before the reboot. */
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();

failed:
    ota_status(esp_err_to_name(err));
    ota_led(LED_OTA_FAIL, true);
    vTaskDelay(pdMS_TO_TICKS(5000));
    /* Hand the LED back to the console-traffic indication. */
    ota_led(0, 0, 0, false);
    s_ota_running = false;
    vTaskDelete(NULL);
}

static void ota_command(const char *data, int len)
{
    if (s_ota_running) {
        ESP_LOGW(TAG, "OTA already in progress, command ignored");
        return;
    }
    while (len > 0 && isspace((unsigned char)data[len - 1])) {
        len--;
    }
    if (len <= 0) {
        /* Our own retained-clear coming back, or someone else clearing the
         * topic. Nothing to do -- and in particular nothing to publish, or the
         * broker would echo that back here and the two of us would clear the
         * topic at each other indefinitely. */
        return;
    }
    /* Clear the retained copy before acting on it. A retained image URL would
     * restart the update on every boot, and the reboot at the end of a
     * successful one would make that a loop. */
    esp_mqtt_client_publish(s_mqtt, MQTT_OTA_TOPIC, "", 0, 1, 1);
    if ((size_t)len >= sizeof(s_ota_url)) {
        ESP_LOGW(TAG, "OTA url too long (%d bytes)", len);
        ota_status("url too long");
        return;
    }
    memcpy(s_ota_url, data, (size_t)len);
    s_ota_url[len] = '\0';
    if (strncmp(s_ota_url, "http://", 7) != 0 && strncmp(s_ota_url, "https://", 8) != 0) {
        ESP_LOGW(TAG, "OTA payload is not a url, ignored");
        ota_status("not a url");
        return;
    }
    s_ota_running = true;
    if (xTaskCreate(ota_task, "ota", 8192, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "could not start OTA task");
        ota_status("no memory for ota task");
        s_ota_running = false;
    }
}

/* Settings changes over MQTT.
 *
 * Without this the broker, its credentials, the NTP host and the timezone can
 * only be set at provisioning time: the custom-data endpoint stops answering
 * once Wi-Fi credentials exist, and OTA deliberately preserves NVS. Changing
 * any of them otherwise means holding BOOT to factory-reset, which means
 * opening the console.
 *
 * Trial-and-confirm, the same shape as the OTA path above and for the same
 * reason. A host that turns out to be unreachable would stranded the board
 * exactly where it cannot be reached to fix it. So the previous settings are
 * kept alongside the new ones, a trial flag is set, and the board reboots;
 * only an MQTT connect clears the flag. If none arrives within
 * CONFIG_TRIAL_SECONDS the old settings go back and the board reboots again,
 * so the worst a wrong payload costs is a couple of minutes.
 *
 * This is not an access control boundary. Anyone who can publish here can
 * already publish to em3378d/ota and run arbitrary code on the board; both are
 * restricted at the broker or not at all.
 */
#define CONFIG_TRIAL_SECONDS 120

static char s_config_payload[512];
static volatile bool s_config_running;
static volatile bool s_config_trial;
static volatile bool s_config_confirmed;

static void config_status(const char *text)
{
    if (s_mqtt) {
        esp_mqtt_client_publish(s_mqtt, MQTT_CONFIG_STATUS_TOPIC, text, 0, 1, 0);
    }
}

/* The backup is a struct blob rather than six keys: it is written and read by
 * one firmware build within a couple of minutes of itself, so the layout
 * cannot change underneath it, and one key keeps the restore atomic. */
static esp_err_t config_trial_arm(const bridge_settings_t *previous)
{
    nvs_handle_t nvs = 0;
    esp_err_t err = nvs_open("weather", NVS_READWRITE, &nvs);
    if (err == ESP_OK) err = nvs_set_blob(nvs, "prev", previous, sizeof(*previous));
    if (err == ESP_OK) err = nvs_set_u8(nvs, "cfg_trial", 1);
    if (err == ESP_OK) err = nvs_commit(nvs);
    if (nvs) nvs_close(nvs);
    return err;
}

static void config_trial_disarm(void)
{
    nvs_handle_t nvs = 0;
    if (nvs_open("weather", NVS_READWRITE, &nvs) != ESP_OK) {
        return;
    }
    nvs_erase_key(nvs, "cfg_trial");
    nvs_erase_key(nvs, "prev");
    nvs_commit(nvs);
    nvs_close(nvs);
}

static bool config_trial_armed(void)
{
    nvs_handle_t nvs = 0;
    uint8_t flag = 0;
    if (nvs_open("weather", NVS_READONLY, &nvs) != ESP_OK) {
        return false;
    }
    nvs_get_u8(nvs, "cfg_trial", &flag);
    nvs_close(nvs);
    return flag != 0;
}

/* Called on every MQTT connect; does nothing unless this boot is on trial. */
static void config_confirm_if_pending(void)
{
    if (!s_config_trial || s_config_confirmed) {
        return;
    }
    s_config_confirmed = true;
    config_trial_disarm();
    ESP_LOGW(TAG, "settings confirmed: broker reachable at %s:%u",
             s_settings.host, (unsigned)s_settings.port);
    config_status("confirmed");
}

static void config_trial_task(void *argument)
{
    (void)argument;
    for (int i = 0; i < CONFIG_TRIAL_SECONDS && !s_config_confirmed; i++) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    if (!s_config_confirmed) {
        bridge_settings_t previous;
        size_t size = sizeof(previous);
        nvs_handle_t nvs = 0;
        bool restored = false;
        if (nvs_open("weather", NVS_READONLY, &nvs) == ESP_OK) {
            restored = nvs_get_blob(nvs, "prev", &previous, &size) == ESP_OK &&
                       size == sizeof(previous);
            nvs_close(nvs);
        }
        ESP_LOGE(TAG, "no broker within %d s; %s", CONFIG_TRIAL_SECONDS,
                 restored ? "restoring previous settings"
                          : "no backup readable, falling back to built-in defaults");
        if (restored) {
            save_settings(&previous);
            config_trial_disarm();
        } else {
            /* Nothing to go back to, and rebooting into settings that have
             * just failed with the trial disarmed would strand the board for
             * good -- the one outcome this whole path exists to avoid. Erase
             * the namespace instead so load_settings() falls back to the
             * compile-time defaults, which are at least a known target. */
            nvs_handle_t erase = 0;
            if (nvs_open("weather", NVS_READWRITE, &erase) == ESP_OK) {
                nvs_erase_all(erase);
                nvs_commit(erase);
                nvs_close(erase);
            }
        }
        esp_restart();
    }
    vTaskDelete(NULL);
}

static void config_task(void *argument)
{
    (void)argument;
    bridge_settings_t candidate;
    if (!parse_settings_json(s_config_payload, strlen(s_config_payload), &candidate)) {
        ESP_LOGW(TAG, "invalid config payload ignored");
        config_status("invalid");
    } else if (memcmp(&candidate, &s_settings, sizeof(candidate)) == 0) {
        config_status("unchanged");
    } else if (config_trial_arm(&s_settings) != ESP_OK ||
               save_settings(&candidate) != ESP_OK) {
        ESP_LOGE(TAG, "could not store new settings");
        config_trial_disarm();
        config_status("write failed");
    } else {
        ESP_LOGW(TAG, "settings written, restarting on trial: %s:%u",
                 candidate.host, (unsigned)candidate.port);
        config_status("accepted, restarting");
        vTaskDelay(pdMS_TO_TICKS(1000)); /* let the status publish leave */
        esp_restart();
    }
    s_config_running = false;
    vTaskDelete(NULL);
}

static void config_command(const char *data, int len)
{
    if (s_config_running) {
        ESP_LOGW(TAG, "config change already in progress, command ignored");
        return;
    }
    while (len > 0 && isspace((unsigned char)data[len - 1])) {
        len--;
    }
    if (len <= 0) {
        /* Our own retained-clear coming back; publishing anything here would
         * have the two of us clearing the topic at each other. */
        return;
    }
    /* Clear the retained copy before acting on it, and while the broker that
     * holds it is still the one we are talking to. After the reboot we may be
     * pointed somewhere else entirely, and a retained command left behind
     * would re-trial on every boot. */
    esp_mqtt_client_publish(s_mqtt, MQTT_CONFIG_TOPIC, "", 0, 1, 1);
    if ((size_t)len >= sizeof(s_config_payload)) {
        ESP_LOGW(TAG, "config payload too long (%d bytes)", len);
        config_status("payload too long");
        return;
    }
    memcpy(s_config_payload, data, (size_t)len);
    s_config_payload[len] = '\0';
    s_config_running = true;
    if (xTaskCreate(config_task, "config", 4096, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "could not start config task");
        config_status("no memory for config task");
        s_config_running = false;
    }
}

static bool topic_is(esp_mqtt_event_handle_t event, const char *topic)
{
    return event->topic_len == (int)strlen(topic) &&
           memcmp(event->topic, topic, (size_t)event->topic_len) == 0;
}

/* Debug commands are one-shot. A retained one would be replayed on every
 * reconnect -- `restart` would loop -- so it is cleared and not acted on. The
 * empty payload of that clearing comes back here too and is dropped as well. */
static void debug_command(esp_mqtt_event_handle_t event)
{
    if (event->data_len <= 0) {
        return;
    }
    if (event->retain) {
        ESP_LOGW(TAG, "retained debug command cleared, not run");
        esp_mqtt_client_publish(s_mqtt, MQTT_DEBUG_TOPIC, "", 0, 1, 1);
        return;
    }
    if (event->current_data_offset != 0 || event->data_len != event->total_data_len ||
        event->data_len >= DEBUG_COMMAND_MAX) {
        ESP_LOGW(TAG, "debug command too long, ignored");
        return;
    }
    if (!s_debug_callback) {
        return;
    }
    char command[DEBUG_COMMAND_MAX];
    memcpy(command, event->data, (size_t)event->data_len);
    command[event->data_len] = '\0';
    s_debug_callback(command);
}

static void mqtt_event_handler(void *argument, esp_event_base_t base,
                               int32_t event_id, void *event_data)
{
    (void)argument;
    (void)base;
    esp_mqtt_event_handle_t event = event_data;
    if (event_id == MQTT_EVENT_CONNECTED) {
        s_mqtt_connected = true;
        esp_mqtt_client_publish(s_mqtt, MQTT_STATUS_TOPIC, "online", 0, 1, 1);
        esp_mqtt_client_subscribe(s_mqtt, MQTT_FORECAST_TOPIC, 1);
        esp_mqtt_client_subscribe(s_mqtt, MQTT_OTA_TOPIC, 1);
        esp_mqtt_client_subscribe(s_mqtt, MQTT_CONFIG_TOPIC, 1);
        esp_mqtt_client_subscribe(s_mqtt, MQTT_DEBUG_TOPIC, 1);
        publish_discovery();
        ota_confirm_if_pending();
        config_confirm_if_pending();
        ESP_LOGI(TAG, "MQTT connected");
    } else if (event_id == MQTT_EVENT_DISCONNECTED) {
        s_mqtt_connected = false;
        ESP_LOGW(TAG, "MQTT disconnected");
    } else if (event_id == MQTT_EVENT_DATA && topic_is(event, MQTT_FORECAST_TOPIC)) {
        if (event->current_data_offset != 0 || event->data_len != event->total_data_len) {
            ESP_LOGW(TAG, "forecast payload exceeds MQTT buffer");
        } else if (parse_forecast(event->data, (size_t)event->data_len)) {
            ESP_LOGI(TAG, "forecast updated");
        } else {
            ESP_LOGW(TAG, "invalid forecast payload ignored");
        }
    } else if (event_id == MQTT_EVENT_DATA && topic_is(event, MQTT_OTA_TOPIC)) {
        ota_command(event->data, event->data_len);
    } else if (event_id == MQTT_EVENT_DATA && topic_is(event, MQTT_CONFIG_TOPIC)) {
        config_command(event->data, event->data_len);
    } else if (event_id == MQTT_EVENT_DATA && topic_is(event, MQTT_DEBUG_TOPIC)) {
        debug_command(event);
    }
}

static void mqtt_start(void)
{
    if (s_mqtt) {
        return;
    }
    const esp_mqtt_client_config_t config = {
        .broker.address = {
            .hostname = s_settings.host,
            .transport = MQTT_TRANSPORT_OVER_TCP,
            .port = s_settings.port,
        },
        .credentials = {
            .username = s_settings.username[0] ? s_settings.username : NULL,
            .authentication.password = s_settings.password[0] ? s_settings.password : NULL,
        },
        .session.last_will = {
            .topic = MQTT_STATUS_TOPIC,
            .msg = "offline",
            .qos = 1,
            .retain = 1,
        },
        .buffer.size = 4096,
    };
    s_mqtt = esp_mqtt_client_init(&config);
    if (!s_mqtt) {
        ESP_LOGE(TAG, "MQTT initialization failed");
        return;
    }
    esp_mqtt_client_register_event(s_mqtt, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_mqtt_client_start(s_mqtt);
}

static void network_event_handler(void *argument, esp_event_base_t base,
                                  int32_t event_id, void *event_data)
{
    (void)argument;
    if (base == NETWORK_PROV_EVENT) {
        if (event_id == NETWORK_PROV_START) {
            ESP_LOGI(TAG, "BLE provisioning started");
        } else if (event_id == NETWORK_PROV_WIFI_CRED_FAIL) {
            ESP_LOGW(TAG, "provisioned Wi-Fi credentials failed");
        } else if (event_id == NETWORK_PROV_END) {
            s_provisioning = false;
            network_prov_mgr_deinit();
        }
    } else if (base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START && !s_provisioning) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        if (!s_provisioning) {
            esp_wifi_connect();
        }
        if (s_link_callback) s_link_callback(false);
    } else if (base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        if (s_link_callback) s_link_callback(true);
        mqtt_start();
    }
}

static void factory_reset_task(void *argument)
{
    (void)argument;
    unsigned held = 0;
    while (true) {
        held = gpio_get_level(RESET_BUTTON) == 0 ? held + 1 : 0;
        if (held >= 50) {
            ESP_LOGW(TAG, "BOOT held for 5 seconds; clearing provisioning");
            esp_wifi_restore();
            nvs_handle_t nvs;
            if (nvs_open("weather", NVS_READWRITE, &nvs) == ESP_OK) {
                nvs_erase_all(nvs);
                nvs_commit(nvs);
                nvs_close(nvs);
            }
            ESP_LOGW(TAG, "release BOOT to restart in provisioning mode");
            while (gpio_get_level(RESET_BUTTON) == 0) {
                vTaskDelay(pdMS_TO_TICKS(50));
            }
            vTaskDelay(pdMS_TO_TICKS(100));
            esp_restart();
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

void weather_bridge_start(bool barometer_present,
                          weather_bridge_link_callback_t link_callback,
                          weather_bridge_led_callback_t led_callback)
{
    s_led = led_callback;
    esp_err_t nvs_result = nvs_flash_init();
    if (nvs_result == ESP_ERR_NVS_NO_FREE_PAGES ||
        nvs_result == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    } else {
        ESP_ERROR_CHECK(nvs_result);
    }
    s_barometer_present = barometer_present;
    s_link_callback = link_callback;
    s_weather_mutex = xSemaphoreCreateMutex();
    load_settings();

    gpio_config_t button = {
        .pin_bit_mask = 1ULL << RESET_BUTTON,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&button);
    xTaskCreate(factory_reset_task, "factory_reset", 3072, NULL, 3, NULL);

    /* Booted into settings that have not proved themselves yet: start the
     * clock that puts the old ones back if no broker turns up. */
    s_config_trial = config_trial_armed();
    if (s_config_trial) {
        ESP_LOGW(TAG, "settings on trial, %d s to reach %s", CONFIG_TRIAL_SECONDS,
                 s_settings.host);
        xTaskCreate(config_trial_task, "config_trial", 3072, NULL, 3, NULL);
    }

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ESP_ERROR_CHECK(esp_event_handler_register(NETWORK_PROV_EVENT, ESP_EVENT_ANY_ID,
                                               network_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                               network_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                               network_event_handler, NULL));
    s_netif = esp_netif_create_default_wifi_sta();
    wifi_init_config_t wifi_config = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wifi_config));

    /* lwIP keeps the server pointer rather than a copy; s_settings is static. */
    esp_sntp_config_t sntp_config = ESP_NETIF_SNTP_DEFAULT_CONFIG(s_settings.ntp_host);
    ESP_ERROR_CHECK(esp_netif_sntp_init(&sntp_config));
    setenv("TZ", s_settings.tz, 1);
    tzset();
    ESP_LOGI(TAG, "NTP %s, TZ %s", s_settings.ntp_host, s_settings.tz);

    network_prov_mgr_config_t provisioning_config = {
        .scheme = network_prov_scheme_ble,
        .scheme_event_handler = NETWORK_PROV_SCHEME_BLE_EVENT_HANDLER_FREE_BTDM,
    };
    ESP_ERROR_CHECK(network_prov_mgr_init(provisioning_config));
    bool provisioned = false;
    ESP_ERROR_CHECK(network_prov_mgr_is_wifi_provisioned(&provisioned));
    if (provisioned) {
        ESP_LOGI(TAG, "Wi-Fi provisioned; connecting to %s:%u",
                 s_settings.host, s_settings.port);
        ESP_ERROR_CHECK(network_prov_mgr_deinit());
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
        ESP_ERROR_CHECK(esp_wifi_start());
        return;
    }

    uint8_t mac[6];
    char service_name[20];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(service_name, sizeof(service_name), "EM3378D_%02X%02X%02X",
             mac[3], mac[4], mac[5]);
    s_provisioning = true;
    ESP_ERROR_CHECK(network_prov_mgr_endpoint_create("custom-data"));
    ESP_ERROR_CHECK(network_prov_mgr_start_provisioning(NETWORK_PROV_SECURITY_1,
                                                       PROVISIONING_POP,
                                                       service_name, NULL));
    ESP_ERROR_CHECK(network_prov_mgr_endpoint_register("custom-data",
                                                       mqtt_provisioning_handler, NULL));
    ESP_LOGI(TAG, "provision with BLE service %s, PoP %s", service_name, PROVISIONING_POP);
}

bool weather_bridge_get_weather(em3378d_current_weather_t *current,
                                em3378d_forecast_t *forecast)
{
    if (!current || !forecast || !s_weather_mutex) {
        return false;
    }
    xSemaphoreTake(s_weather_mutex, portMAX_DELAY);
    bool valid = s_weather_valid;
    if (valid) {
        *current = s_current;
        *forecast = s_forecast;
    }
    xSemaphoreGive(s_weather_mutex);
    if (!valid) {
        return false;
    }

    time_t now;
    struct tm local;
    time(&now);
    localtime_r(&now, &local);
    if (local.tm_year < 100) {
        return false;
    }
    em3378d_timestamp_t timestamp = {
        .year_since_2000 = (uint8_t)(local.tm_year - 100),
        .month = (uint8_t)(local.tm_mon + 1),
        .day = (uint8_t)local.tm_mday,
        .hour = (uint8_t)local.tm_hour,
        .minute = (uint8_t)local.tm_min,
        .second = (uint8_t)local.tm_sec,
    };
    current->timestamp = timestamp;
    forecast->timestamp = timestamp;
    return true;
}

void weather_bridge_publish_sensors(const em3378d_sensor_upload_t *upload,
                                    bool barometer_valid,
                                    double barometer_temperature_c,
                                    double barometer_pressure_hpa)
{
    if (!upload || !s_mqtt_connected) {
        return;
    }
    cJSON *root = cJSON_CreateObject();
    for (size_t source = 0; source < EM3378D_SENSOR_SOURCES; source++) {
        const em3378d_sensor_block_t *block = &upload->sources[source];
        const em3378d_sensor_reading_t *reading = &block->readings[0];
        char temperature_key[48];
        char humidity_key[48];
        char stale_key[48];
        if (source == 0) {
            snprintf(temperature_key, sizeof(temperature_key), "indoor_temperature_c");
            snprintf(humidity_key, sizeof(humidity_key), "indoor_humidity_pct");
        } else {
            snprintf(temperature_key, sizeof(temperature_key),
                     "channel_%u_temperature_c", (unsigned)source);
            snprintf(humidity_key, sizeof(humidity_key),
                     "channel_%u_humidity_pct", (unsigned)source);
            snprintf(stale_key, sizeof(stale_key), "channel_%u_stale", (unsigned)source);
        }
        /* An absent channel is published as null rather than left out. A key
         * that is missing renders to an empty string in Home Assistant, which
         * the MQTT sensor ignores -- so the entity would keep its last reading
         * for as long as the sensor stayed silent. null renders as "None",
         * which becomes unknown. */
        if (reading->available) {
            cJSON_AddNumberToObject(root, temperature_key,
                                    em3378d_temperature_raw_to_millicelsius(
                                        reading->temperature_raw) / 1000.0);
            cJSON_AddNumberToObject(root, humidity_key, reading->humidity_pct);
        } else {
            cJSON_AddNullToObject(root, temperature_key);
            cJSON_AddNullToObject(root, humidity_key);
        }
        if (source != 0) {
            if (block->age == EM3378D_CHANNEL_EXPIRED) {
                cJSON_AddNullToObject(root, stale_key);
            } else {
                cJSON_AddBoolToObject(root, stale_key, block->age == EM3378D_CHANNEL_HELD);
            }
        }
    }
    /* Decoded flags, plus the raw bytes they came from. powerStatus bit 1 and
     * the per-channel remote low-battery indication are still unidentified
     * (protocol.md, "Remaining unknowns"); the raw values stay published so
     * they can be watched. */
    cJSON_AddBoolToObject(root, "backup_battery_low", upload->backup_battery_low);
    cJSON_AddNumberToObject(root, "wireless_status", upload->wireless_status);
    cJSON_AddNumberToObject(root, "power_status", upload->power_status);
    cJSON_AddNumberToObject(root, "wifi_rssi_dbm", weather_bridge_rssi());
    if (barometer_valid) {
        cJSON_AddNumberToObject(root, "bmp388_temperature_c", barometer_temperature_c);
        cJSON_AddNumberToObject(root, "bmp388_pressure_hpa", barometer_pressure_hpa);
    }
    char *payload = cJSON_PrintUnformatted(root);
    if (payload) {
        esp_mqtt_client_publish(s_mqtt, MQTT_STATE_TOPIC, payload, 0, 1, 0);
        free(payload);
    }
    cJSON_Delete(root);
}

bool weather_bridge_ssid(char *out, size_t size)
{
    wifi_config_t config;
    if (!out || size == 0 || esp_wifi_get_config(WIFI_IF_STA, &config) != ESP_OK) {
        return false;
    }
    snprintf(out, size, "%.32s", (const char *)config.sta.ssid);
    return out[0] != '\0';
}

bool weather_bridge_ip_info(char *ip, char *netmask, char *gateway, size_t size)
{
    esp_netif_ip_info_t info;
    if (!s_netif || !ip || !netmask || !gateway || size < 16 ||
        esp_netif_get_ip_info(s_netif, &info) != ESP_OK || info.ip.addr == 0) {
        return false;
    }
    esp_ip4addr_ntoa(&info.ip, ip, (int)size);
    esp_ip4addr_ntoa(&info.netmask, netmask, (int)size);
    esp_ip4addr_ntoa(&info.gw, gateway, (int)size);
    return true;
}

int weather_bridge_rssi(void)
{
    wifi_ap_record_t access_point;
    return esp_wifi_sta_get_ap_info(&access_point) == ESP_OK ? access_point.rssi : -127;
}

void weather_bridge_set_debug_callback(weather_bridge_debug_callback_t callback)
{
    s_debug_callback = callback;
}

bool weather_bridge_debug_publish(const char *subtopic, const char *payload)
{
    if (!s_mqtt || !s_mqtt_connected || !subtopic || !payload) {
        return false;
    }
    char topic[64];
    snprintf(topic, sizeof(topic), MQTT_DEBUG_TOPIC "/%s", subtopic);
    return esp_mqtt_client_publish(s_mqtt, topic, payload, 0, 1, 0) >= 0;
}
