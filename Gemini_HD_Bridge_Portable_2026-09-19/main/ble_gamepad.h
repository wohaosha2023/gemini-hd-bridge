#pragma once

#include "esp_err.h"
#include <stdint.h>

typedef struct __attribute__((packed)) {
    uint16_t buttons;
    uint8_t hat;
    int16_t left_x;
    int16_t left_y;
    int16_t right_x;
    int16_t right_y;
    uint16_t left_trigger;
    uint16_t right_trigger;
} ble_gamepad_report_t;

esp_err_t ble_gamepad_start(void);
esp_err_t ble_gamepad_send(const ble_gamepad_report_t *report);
/* Cache operations do not wake the owner. Wake it after releasing caller locks. */
esp_err_t ble_gamepad_cache_input(const ble_gamepad_report_t *report);
void ble_gamepad_cache_neutral(void);
void ble_gamepad_wake_owner(void);
void ble_gamepad_stop(void);

#if CONFIG_GEMINI_DEBUG_FAULT_INJECTION
void ble_gamepad_debug_command(const char *line);
#endif
