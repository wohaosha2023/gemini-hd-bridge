#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "rate_stats.h"
#include "usb/usb_host.h"

typedef enum { USB_IN_FREE, USB_IN_SUBMITTING, USB_IN_PENDING,
               USB_IN_COMPLETED, USB_IN_CANCELLING, USB_IN_CANCELLED,
               USB_IN_ERROR } usb_in_state_t;

typedef struct {
    uint64_t callback_count, valid_reports, submit_attempts, submit_failures;
    uint64_t duplicate_submit_blocked, stale_callbacks, reports_overwritten;
    uint64_t owner_max_processing_us;
    int64_t last_valid_input_us;
    int64_t started_us;
    uint32_t valid_input_generation;
    uint32_t generation;
    usb_in_state_t state;
    rate_stats_t rate;
} gemini_receiver_stats_t;

/* Lifecycle and full stats belong to USB Owner. */
esp_err_t gemini_receiver_owner_start(usb_host_client_handle_t client_hdl,
    usb_device_handle_t device_hdl, uint8_t interface_number,
    uint8_t alternate_setting, uint8_t in_endpoint, uint16_t in_max_packet,
    uint32_t generation);
void gemini_receiver_owner_poll(void);
void gemini_receiver_owner_request_stop(void);
esp_err_t gemini_receiver_owner_fast_recover(uint32_t new_generation);
bool gemini_receiver_owner_is_stopped(void);
void gemini_receiver_get_stats(gemini_receiver_stats_t *stats);
/* The BLE task may copy rate statistics for its diagnostics. */
void gemini_receiver_get_rate_stats(rate_stats_t *stats);
