// File: Smartwatch_OS/main/battery.h
#ifndef BATTERY_H
#define BATTERY_H

#include <stdbool.h>
#include <stdint.h>
#include "driver/i2c_master.h"

typedef struct {
    float alpha;             // Filtering factor (e.g., 0.05f). Smaller = smoother, slower.
    float filtered_voltage;  // Smoothed battery voltage in Volts
    bool is_initialized;     // Flag to check if we need to seed the filter
} battery_tracker_t;

typedef struct {
    bool  present;       // A battery is connected
    bool  vbus_good;     // USB / charger power is attached
    bool  charging;      // Battery is actively charging
    bool  charge_done;   // Charger finished (battery full, still on USB)
    float voltage;       // Smoothed battery voltage (V)
    int   percent;       // 0..100, or -1 if unknown
} battery_status_t;

// Reads the PMU once and fills `out`. Returns false if the PMU couldn't be read
// (keep showing the previous value in that case).
bool battery_poll(battery_tracker_t *tracker, battery_status_t *out);
int  battery_voltage_to_percent(float volts);
bool axp2101_is_vbus_good(void);
int  axp2101_get_gauge_percentage(void);   // -1 on I2C error

bool axp2101_init_pmu(i2c_master_bus_handle_t bus);
float axp2101_get_voltage(void);
bool axp2101_is_battery_present(void);
bool axp2101_is_charging(void);
bool axp2101_check_short_press(void);
uint8_t axp2101_get_internal_percentage(void);
void battery_update(battery_tracker_t *tracker, float *out_voltage, float *out_percentage);

#endif // BATTERY_H