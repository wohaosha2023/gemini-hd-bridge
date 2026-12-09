#pragma once

#include "esp_err.h"
#include <stdbool.h>

esp_err_t usb_host_service_start(void);
void usb_host_service_stop(void);

typedef enum {
    USB_RECOVERY_NONE,
    USB_RECOVERY_CONTROL_TIMEOUT,
    USB_RECOVERY_CONTROL_STUCK,
    USB_RECOVERY_CRITICAL_EVENT_INCONSISTENT,
    USB_RECOVERY_DESCRIPTOR_FATAL,
    USB_RECOVERY_OWNER_NO_PROGRESS,
    USB_RECOVERY_IN_NO_PROGRESS,
    USB_RECOVERY_OUT_NO_PROGRESS,
    USB_RECOVERY_ALL_NO_PROGRESS,
    USB_RECOVERY_OWNER_STALL,
    USB_RECOVERY_VALID_REPORT_STALL,
    USB_RECOVERY_DEV_GONE_MISSING,
    USB_RECOVERY_L3_TIMEOUT,
} usb_recovery_reason_t;
void usb_owner_request_recovery(usb_recovery_reason_t reason);

#if CONFIG_GEMINI_USB_FAULT_INJECTION
bool usb_host_service_debug_command(const char *line);
#endif
