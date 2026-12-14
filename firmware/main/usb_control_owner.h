#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "usb/usb_host.h"

typedef enum { CTRL_IDLE, CTRL_SUBMITTING, CTRL_PENDING, CTRL_COMPLETED,
               CTRL_CANCELLING, CTRL_CANCELLED, CTRL_ERROR,
               CTRL_ABANDONED } usb_ctrl_state_t;
typedef enum { CTRL_REQUEST_HID_REPORT = 1,
               CTRL_REQUEST_DEVICE_DESCRIPTOR = 2,
               CTRL_REQUEST_CLEAR_HALT = 3 } usb_ctrl_request_type_t;

typedef struct {
    uint64_t ctrl_allocated, ctrl_released, ctrl_submit_attempts;
    uint64_t ctrl_submit_failures, ctrl_completed, ctrl_cancel_requested;
    uint64_t ctrl_cancelled, ctrl_timeouts, ctrl_abandoned;
    uint64_t ctrl_stale_callbacks, ctrl_duplicate_submit_blocked;
    uint64_t descriptor_requests, descriptor_success, descriptor_failed;
    uint64_t descriptor_malformed;
    uint32_t ctrl_in_flight, ctrl_max_in_flight, generation;
    usb_ctrl_state_t state;
} usb_control_stats_t;

esp_err_t usb_control_owner_start(usb_host_client_handle_t client,
                                  usb_device_handle_t device,
                                  uint32_t generation);
esp_err_t usb_control_request_hid_report(uint8_t interface_number,
                                         uint16_t length, uint32_t timeout_ms,
                                         bool debug_source);
esp_err_t usb_control_request_device_descriptor(uint32_t timeout_ms,
                                                bool debug_source);
/* USB owner only: asynchronous endpoint STALL recovery. */
esp_err_t usb_control_request_clear_halt(uint8_t endpoint);
esp_err_t usb_control_clear_halt_result(void);
void usb_control_owner_poll(void);
void usb_control_owner_request_stop(void);
bool usb_control_owner_is_stopped(void);
void usb_control_owner_get_stats(usb_control_stats_t *stats);

#if CONFIG_GEMINI_USB_FAULT_INJECTION
void usb_control_debug_fail_submits(uint32_t count);
void usb_control_debug_timeout(void);
void usb_control_debug_stale(void);
void usb_control_debug_duplicate(void);
void usb_control_debug_malformed(void);
esp_err_t usb_control_debug_self_test(void);
#endif
