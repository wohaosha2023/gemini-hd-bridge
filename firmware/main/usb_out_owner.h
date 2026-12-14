#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "usb/usb_host.h"

typedef enum { OUT_FREE, OUT_SUBMITTING, OUT_PENDING, OUT_COMPLETED,
               OUT_CANCELLING, OUT_CANCELLED, OUT_ERROR } usb_out_state_t;

typedef struct {
    uint64_t out_allocated, out_released, out_submit_attempts;
    uint64_t out_submit_failures, out_completed, out_cancelled;
    uint64_t out_duplicate_submit_blocked, out_stale_callbacks;
    uint64_t out_transfer_errors;
    int64_t last_submit_us, last_complete_us;
    uint32_t consecutive_errors;
    uint32_t out_in_flight, max_out_in_flight, generation;
    usb_out_state_t state;
} usb_out_stats_t;

esp_err_t usb_out_owner_start(usb_device_handle_t device, uint8_t endpoint,
                              uint16_t max_packet, uint32_t generation);
void usb_out_owner_poll(void);
void usb_out_owner_set_paused(bool paused);
void usb_out_owner_request_stop(void);
bool usb_out_owner_is_stopped(void);
void usb_out_owner_get_stats(usb_out_stats_t *stats);

#if CONFIG_GEMINI_USB_FAULT_INJECTION
void usb_out_debug_fail_submits(uint32_t count);
void usb_out_debug_stale_callback(void);
void usb_out_debug_duplicate_submit(void);
void usb_out_debug_cancel_timeout(void);
esp_err_t usb_out_debug_self_test(void);
#endif
