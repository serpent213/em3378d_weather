#include "bmp388.h"

#include <stdint.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define BMP388_SDA GPIO_NUM_6
#define BMP388_SCL GPIO_NUM_7
#define BMP388_TIMEOUT_MS 50

#define BMP388_CHIP_ID_REG 0x00
#define BMP388_CHIP_ID 0x50
#define BMP388_DATA_REG 0x04
#define BMP388_PWR_CTRL_REG 0x1b
#define BMP388_OSR_REG 0x1c
#define BMP388_CALIB_REG 0x31

static const char *TAG = "bmp388";

static uint16_t read_u16(const uint8_t *data)
{
    return (uint16_t)data[0] | ((uint16_t)data[1] << 8);
}

static int16_t read_i16(const uint8_t *data)
{
    return (int16_t)read_u16(data);
}

static bool read_registers(bmp388_t *sensor, uint8_t reg, uint8_t *data, size_t len)
{
    return i2c_master_transmit_receive(sensor->device, &reg, 1, data, len,
                                        BMP388_TIMEOUT_MS) == ESP_OK;
}

static bool write_register(bmp388_t *sensor, uint8_t reg, uint8_t value)
{
    const uint8_t data[] = {reg, value};
    return i2c_master_transmit(sensor->device, data, sizeof(data), BMP388_TIMEOUT_MS) == ESP_OK;
}

static void parse_calibration(bmp388_t *sensor, const uint8_t data[21])
{
    /* Quantization follows Bosch BMP3 Sensor API v2.0.6 / BMP388 datasheet. */
    sensor->t1 = (double)read_u16(data) * 256.0;
    sensor->t2 = (double)read_u16(data + 2) / 1073741824.0;
    sensor->t3 = (double)(int8_t)data[4] / 281474976710656.0;
    sensor->p1 = ((double)read_i16(data + 5) - 16384.0) / 1048576.0;
    sensor->p2 = ((double)read_i16(data + 7) - 16384.0) / 536870912.0;
    sensor->p3 = (double)(int8_t)data[9] / 4294967296.0;
    sensor->p4 = (double)(int8_t)data[10] / 137438953472.0;
    sensor->p5 = (double)read_u16(data + 11) * 8.0;
    sensor->p6 = (double)read_u16(data + 13) / 64.0;
    sensor->p7 = (double)(int8_t)data[15] / 256.0;
    sensor->p8 = (double)(int8_t)data[16] / 32768.0;
    sensor->p9 = (double)read_i16(data + 17) / 281474976710656.0;
    sensor->p10 = (double)(int8_t)data[19] / 281474976710656.0;
    sensor->p11 = (double)(int8_t)data[20] / 36893488147419103232.0;
}

void bmp388_init(bmp388_t *sensor)
{
    memset(sensor, 0, sizeof(*sensor));

    const i2c_master_bus_config_t bus_config = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = BMP388_SDA,
        .scl_io_num = BMP388_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    if (i2c_new_master_bus(&bus_config, &sensor->bus) != ESP_OK) {
        ESP_LOGW(TAG, "I2C initialization failed; barometer disabled");
        return;
    }

    static const uint8_t addresses[] = {0x76, 0x77};
    for (size_t i = 0; i < sizeof(addresses); i++) {
        if (i2c_master_probe(sensor->bus, addresses[i], BMP388_TIMEOUT_MS) != ESP_OK) {
            continue;
        }

        const i2c_device_config_t device_config = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = addresses[i],
            .scl_speed_hz = 400000,
        };
        if (i2c_master_bus_add_device(sensor->bus, &device_config, &sensor->device) != ESP_OK) {
            continue;
        }

        uint8_t chip_id;
        if (read_registers(sensor, BMP388_CHIP_ID_REG, &chip_id, 1) &&
            chip_id == BMP388_CHIP_ID) {
            sensor->address = addresses[i];
            break;
        }
        i2c_master_bus_rm_device(sensor->device);
        sensor->device = NULL;
    }

    if (!sensor->device) {
        ESP_LOGI(TAG, "no BMP388 found at startup; continuing without barometer");
        return;
    }

    uint8_t calibration[21];
    if (!read_registers(sensor, BMP388_CALIB_REG, calibration, sizeof(calibration)) ||
        !write_register(sensor, BMP388_OSR_REG, 0x0b)) {
        ESP_LOGW(TAG, "BMP388 setup failed; continuing without barometer");
        i2c_master_bus_rm_device(sensor->device);
        sensor->device = NULL;
        return;
    }

    parse_calibration(sensor, calibration);
    sensor->present = true;
    ESP_LOGI(TAG, "BMP388 detected at 0x%02x", sensor->address);
}

bool bmp388_read(bmp388_t *sensor, double *temperature_c, double *pressure_hpa)
{
    if (!sensor || !sensor->present || !temperature_c || !pressure_hpa) {
        return false;
    }

    /* Pressure + temperature enabled, forced mode; it returns to sleep itself. */
    if (!write_register(sensor, BMP388_PWR_CTRL_REG, 0x13)) {
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(50));

    uint8_t data[6];
    if (!read_registers(sensor, BMP388_DATA_REG, data, sizeof(data))) {
        return false;
    }

    uint32_t raw_pressure = (uint32_t)data[0] | ((uint32_t)data[1] << 8) |
                            ((uint32_t)data[2] << 16);
    uint32_t raw_temperature = (uint32_t)data[3] | ((uint32_t)data[4] << 8) |
                               ((uint32_t)data[5] << 16);

    double delta = (double)raw_temperature - sensor->t1;
    double t_lin = delta * sensor->t2 + delta * delta * sensor->t3;
    double t2 = t_lin * t_lin;
    double t3 = t2 * t_lin;
    double offset = sensor->p5 + sensor->p6 * t_lin + sensor->p7 * t2 + sensor->p8 * t3;
    double sensitivity = sensor->p1 + sensor->p2 * t_lin + sensor->p3 * t2 + sensor->p4 * t3;
    double raw = (double)raw_pressure;
    double pressure_pa = offset + raw * sensitivity + raw * raw *
                         (sensor->p9 + sensor->p10 * t_lin) +
                         raw * raw * raw * sensor->p11;

    if (t_lin < -40.0 || t_lin > 85.0 || pressure_pa < 30000.0 || pressure_pa > 125000.0) {
        return false;
    }
    *temperature_c = t_lin;
    *pressure_hpa = pressure_pa / 100.0;
    return true;
}
