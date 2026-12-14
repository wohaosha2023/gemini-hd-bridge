#include "bridge_health.h"

#include "freertos/FreeRTOS.h"

static portMUX_TYPE s_health_lock = portMUX_INITIALIZER_UNLOCKED;
static bridge_health_snapshot_t s_health = {.state = BRIDGE_STARTING};
static bool s_usb_recovering;
static bool s_ble_recovering;

static void recompute(void)
{
    if (s_usb_recovering) s_health.state = BRIDGE_USB_RECOVERING;
    else if (s_ble_recovering) s_health.state = BRIDGE_BLE_RECOVERING;
    else if (!s_health.usb_input_ready || !s_health.mapper_ready)
        s_health.state = BRIDGE_USB_WAIT;
    else if (!s_health.ble_connected || !s_health.ble_security_ready ||
             !s_health.hid_ready)
        s_health.state = BRIDGE_BLE_WAIT;
    else if (!s_health.subscription_ready)
        s_health.state = BRIDGE_SUB_WAIT;
    else if (s_health.ble_tx_progress)
        s_health.state = BRIDGE_RUNNING;
    else s_health.state = BRIDGE_BLE_WAIT;
}

void bridge_health_usb_input(int64_t now_us)
{
    taskENTER_CRITICAL(&s_health_lock);
    s_health.usb_input_ready = true;
    s_health.last_usb_input_us = now_us;
    recompute();
    taskEXIT_CRITICAL(&s_health_lock);
}

void bridge_health_mapper(int64_t now_us)
{
    taskENTER_CRITICAL(&s_health_lock);
    s_health.mapper_ready = true;
    s_health.last_mapper_us = now_us;
    recompute();
    taskEXIT_CRITICAL(&s_health_lock);
}

void bridge_health_usb_invalid(void)
{
    taskENTER_CRITICAL(&s_health_lock);
    s_health.usb_input_ready = false;
    recompute();
    taskEXIT_CRITICAL(&s_health_lock);
}

void bridge_health_ble_link(bool connected, bool security_ready, bool hid_ready)
{
    taskENTER_CRITICAL(&s_health_lock);
    s_health.ble_connected = connected;
    s_health.ble_security_ready = security_ready;
    s_health.hid_ready = hid_ready;
    if (!connected) {
        s_health.subscription_ready = false;
        s_health.ble_tx_progress = false;
    }
    recompute();
    taskEXIT_CRITICAL(&s_health_lock);
}

void bridge_health_subscription(bool ready)
{
    taskENTER_CRITICAL(&s_health_lock);
    s_health.subscription_ready = ready;
    if (!ready) s_health.ble_tx_progress = false;
    recompute();
    taskEXIT_CRITICAL(&s_health_lock);
}

void bridge_health_ble_tx(bool success, int64_t now_us)
{
    taskENTER_CRITICAL(&s_health_lock);
    s_health.last_ble_tx_attempt_us = now_us;
    if (success) {
        s_health.last_ble_tx_success_us = now_us;
        s_health.ble_tx_progress = true;
    }
    recompute();
    taskEXIT_CRITICAL(&s_health_lock);
}

void bridge_health_usb_owner_heartbeat(int64_t now_us)
{
    taskENTER_CRITICAL(&s_health_lock);
    s_health.last_usb_owner_heartbeat_us = now_us;
    taskEXIT_CRITICAL(&s_health_lock);
}

void bridge_health_ble_owner_heartbeat(int64_t now_us)
{
    taskENTER_CRITICAL(&s_health_lock);
    s_health.last_ble_owner_heartbeat_us = now_us;
    taskEXIT_CRITICAL(&s_health_lock);
}

void bridge_health_supervisor_heartbeat(int64_t now_us)
{
    taskENTER_CRITICAL(&s_health_lock);
    s_health.last_supervisor_heartbeat_us = now_us;
    taskEXIT_CRITICAL(&s_health_lock);
}

void bridge_health_set_recovery(bool usb, bool active)
{
    taskENTER_CRITICAL(&s_health_lock);
    if (usb) s_usb_recovering = active;
    else s_ble_recovering = active;
    recompute();
    taskEXIT_CRITICAL(&s_health_lock);
}

void bridge_health_get(bridge_health_snapshot_t *out)
{
    if (out == NULL) return;
    taskENTER_CRITICAL(&s_health_lock);
    *out = s_health;
    taskEXIT_CRITICAL(&s_health_lock);
}
