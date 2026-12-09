#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

typedef enum { RUMBLE_CHANNEL_LEFT, RUMBLE_CHANNEL_RIGHT,
               RUMBLE_CHANNEL_BOTH } rumble_channel_t;

typedef struct {
    uint8_t left, right;
    uint32_t duration_ms, usb_generation, sequence;
    bool stop;
} rumble_command_t;

typedef struct {
    uint64_t commands_received, commands_coalesced;
    uint64_t stop_requested, stop_submitted, stop_completed;
    uint64_t stale_timer_ignored;
} rumble_logic_stats_t;

esp_err_t rumble_engine_init(void);
esp_err_t rumble_start(rumble_channel_t channel, uint8_t strength,
                       uint32_t duration_ms);
esp_err_t rumble_set(uint8_t left_strength, uint8_t right_strength,
                     uint32_t duration_ms);
void rumble_stop_all(void);

/* Logical-state exchange only. These functions never receive USB handles. */
void rumble_owner_bind(TaskHandle_t owner, uint32_t usb_generation);
void rumble_owner_unbind(uint32_t usb_generation);
bool rumble_owner_take(rumble_command_t *command);
void rumble_owner_stop_submitted(uint32_t sequence);
void rumble_owner_stop_completed(uint32_t sequence);
void rumble_owner_usb_lifecycle_end(uint32_t generation);
void rumble_get_logic_stats(rumble_logic_stats_t *stats);

#if CONFIG_GEMINI_USB_FAULT_INJECTION
void rumble_debug_inject_old_timer(void);
#endif
