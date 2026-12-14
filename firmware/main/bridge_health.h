#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    BRIDGE_STARTING,
    BRIDGE_USB_WAIT,
    BRIDGE_BLE_WAIT,
    BRIDGE_SUB_WAIT,
    BRIDGE_RUNNING,
    BRIDGE_USB_RECOVERING,
    BRIDGE_BLE_RECOVERING,
} bridge_state_t;

typedef struct {
    bridge_state_t state;
    bool usb_input_ready;
    bool mapper_ready;
    bool ble_connected;
    bool ble_security_ready;
    bool hid_ready;
    bool subscription_ready;
    bool ble_tx_progress;
    int64_t last_usb_input_us;
    int64_t last_mapper_us;
    int64_t last_ble_tx_attempt_us;
    int64_t last_ble_tx_success_us;
    int64_t last_usb_owner_heartbeat_us;
    int64_t last_ble_owner_heartbeat_us;
    int64_t last_supervisor_heartbeat_us;
} bridge_health_snapshot_t;

void bridge_health_usb_input(int64_t now_us);
void bridge_health_usb_invalid(void);
void bridge_health_mapper(int64_t now_us);
void bridge_health_ble_link(bool connected, bool security_ready, bool hid_ready);
void bridge_health_subscription(bool ready);
void bridge_health_ble_tx(bool success, int64_t now_us);
void bridge_health_usb_owner_heartbeat(int64_t now_us);
void bridge_health_ble_owner_heartbeat(int64_t now_us);
void bridge_health_supervisor_heartbeat(int64_t now_us);
void bridge_health_set_recovery(bool usb, bool active);
void bridge_health_get(bridge_health_snapshot_t *snapshot);
