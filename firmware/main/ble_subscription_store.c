#include "ble_subscription_store.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nvs.h"
#include "sdkconfig.h"

#define SUB_MAGIC 0x42535542U

typedef struct {
    uint32_t magic;
    uint16_t schema_version;
    uint8_t notify_enabled;
    uint8_t ever_running;
    uint8_t peer_identity[ESP_BD_ADDR_LEN];
    uint32_t crc;
} stored_subscription_t;

static uint32_t record_crc(const stored_subscription_t *record)
{
    const uint8_t *bytes = (const uint8_t *)record;
    uint32_t hash = 2166136261U;
    for (size_t i = 0; i < offsetof(stored_subscription_t, crc); ++i) {
        hash ^= bytes[i];
        hash *= 16777619U;
    }
    return hash;
}

static void make_key(const esp_bd_addr_t peer, char key[14])
{
    snprintf(key, 14, "%02x%02x%02x%02x%02x%02x", peer[0], peer[1], peer[2],
             peer[3], peer[4], peer[5]);
}

bool ble_subscription_peer_is_bonded(const esp_bd_addr_t peer)
{
    int count = esp_ble_get_bond_device_num();
    if (count <= 0) return false;
    esp_ble_bond_dev_t *list = calloc((size_t)count, sizeof(*list));
    if (list == NULL) return false;
    int returned = count;
    bool found = false;
    if (esp_ble_get_bond_device_list(&returned, list) == ESP_OK) {
        for (int i = 0; i < returned; ++i) {
            if (memcmp(list[i].bd_addr, peer, ESP_BD_ADDR_LEN) == 0) {
                found = true;
                break;
            }
        }
    }
    free(list);
    return found;
}

esp_err_t ble_subscription_load(const esp_bd_addr_t peer,
                                ble_subscription_record_t *out)
{
    if (out == NULL) return ESP_ERR_INVALID_ARG;
    *out = (ble_subscription_record_t){0};
    char key[14];
    make_key(peer, key);
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("ble_sub", NVS_READONLY, &nvs);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (err != ESP_OK) return err;
    stored_subscription_t stored;
    size_t length = sizeof(stored);
    err = nvs_get_blob(nvs, key, &stored, &length);
    nvs_close(nvs);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (err != ESP_OK) return err;
    if (length != sizeof(stored) || stored.magic != SUB_MAGIC ||
        memcmp(stored.peer_identity, peer, ESP_BD_ADDR_LEN) != 0 ||
        stored.crc != record_crc(&stored)) return ESP_ERR_INVALID_CRC;
    out->found = true;
    out->schema_match =
        stored.schema_version == CONFIG_GEMINI_GATT_SCHEMA_VERSION;
    out->notify_enabled = stored.notify_enabled != 0;
    out->ever_running = stored.ever_running != 0;
    return ESP_OK;
}

esp_err_t ble_subscription_save(const esp_bd_addr_t peer, bool enabled,
                                bool ever_running)
{
    stored_subscription_t stored = {
        .magic = SUB_MAGIC,
        .schema_version = CONFIG_GEMINI_GATT_SCHEMA_VERSION,
        .notify_enabled = enabled ? 1 : 0,
        .ever_running = ever_running ? 1 : 0,
    };
    memcpy(stored.peer_identity, peer, ESP_BD_ADDR_LEN);
    stored.crc = record_crc(&stored);
    char key[14];
    make_key(peer, key);
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("ble_sub", NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;
    err = nvs_set_blob(nvs, key, &stored, sizeof(stored));
    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
    return err;
}

