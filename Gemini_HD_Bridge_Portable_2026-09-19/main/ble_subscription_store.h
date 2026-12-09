#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_gap_ble_api.h"

typedef enum {
    BLE_SUB_NONE = 0,
    BLE_SUB_LIVE,
    BLE_SUB_RESTORED,
    BLE_SUB_MIGRATED,
    BLE_SUB_DISABLED,
} ble_subscription_source_t;

typedef struct {
    bool found;
    bool schema_match;
    bool notify_enabled;
    bool ever_running;
} ble_subscription_record_t;

bool ble_subscription_peer_is_bonded(const esp_bd_addr_t peer);
esp_err_t ble_subscription_load(const esp_bd_addr_t peer,
                                ble_subscription_record_t *record);
esp_err_t ble_subscription_save(const esp_bd_addr_t peer, bool enabled,
                                bool ever_running);

