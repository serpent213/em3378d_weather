#ifndef BMP388_H
#define BMP388_H

#include <stdbool.h>
#include <stdint.h>

#include "driver/i2c_master.h"

typedef struct {
    bool present;
    uint8_t address;
    i2c_master_bus_handle_t bus;
    i2c_master_dev_handle_t device;
    double t1;
    double t2;
    double t3;
    double p1;
    double p2;
    double p3;
    double p4;
    double p5;
    double p6;
    double p7;
    double p8;
    double p9;
    double p10;
    double p11;
} bmp388_t;

void bmp388_init(bmp388_t *sensor);
bool bmp388_read(bmp388_t *sensor, double *temperature_c, double *pressure_hpa);

#endif
