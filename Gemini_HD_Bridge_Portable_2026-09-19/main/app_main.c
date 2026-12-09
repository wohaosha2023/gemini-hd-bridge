#include "esp_log.h"

#include "rumble_engine.h"
#include "ble_gamepad.h"
#include "input_mapper.h"
#include "usb_host_service.h"
#include "bridge_health.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "time_utils.h"
#include "nvs_flash.h"

#if CONFIG_GEMINI_DEBUG_FAULT_INJECTION || CONFIG_GEMINI_USB_FAULT_INJECTION
#include <string.h>
#include "driver/uart.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "time_utils.h"

static void debug_console_task(void *arg)
{
    (void)arg;
    char line[96];
    size_t used = 0;
    ESP_ERROR_CHECK(uart_driver_install(UART_NUM_0, 256, 0, 0, NULL, 0));
    while (true) {
        uint8_t byte;
        int count = uart_read_bytes(UART_NUM_0, &byte, 1,
                                    ms_to_ticks_min1(100));
        if (count != 1) continue;
        if (byte == '\r' || byte == '\n') {
            if (used != 0) {
                line[used] = '\0';
#if CONFIG_GEMINI_USB_FAULT_INJECTION
                bool handled = usb_host_service_debug_command(line);
#else
                bool handled = false;
#endif
#if CONFIG_GEMINI_DEBUG_FAULT_INJECTION
                if (!handled) ble_gamepad_debug_command(line);
#else
                (void)handled;
#endif
                used = 0;
            }
        } else if (used + 1 < sizeof(line)) {
            line[used++] = (char)byte;
        } else {
            used = 0;
        }
    }
}
#endif

static const char *TAG = "gemini_bridge";

#define CONTINUITY_POLL_MS 5
#define OWNER_STALL_US 50000
#define MAPPER_STALL_US 50000
#define SOFT_RECOVERY_GRACE_US 150000

static void continuity_supervisor_task(void *arg)
{
    (void)arg;
    ESP_ERROR_CHECK(esp_task_wdt_add(NULL));
    int64_t fault_since_us = 0;
    while (true) {
        const int64_t now = esp_timer_get_time();
        bridge_health_supervisor_heartbeat(now);
        bridge_health_snapshot_t h;
        bridge_health_get(&h);
        const bool initialized = h.last_usb_owner_heartbeat_us != 0 &&
                                 h.last_ble_owner_heartbeat_us != 0;
        const bool usb_owner_stale = initialized &&
            now - h.last_usb_owner_heartbeat_us > OWNER_STALL_US;
        const bool ble_owner_stale = initialized &&
            now - h.last_ble_owner_heartbeat_us > OWNER_STALL_US;
        const bool mapper_stale = h.usb_input_ready && h.last_mapper_us != 0 &&
            now - h.last_mapper_us > MAPPER_STALL_US;
        const bool fault = usb_owner_stale || ble_owner_stale || mapper_stale;
        if (fault) {
            if (fault_since_us == 0) {
                fault_since_us = now;
                ESP_LOGE(TAG, "continuity fault usb_owner=%u ble_owner=%u mapper=%u",
                         usb_owner_stale, ble_owner_stale, mapper_stale);
            }
            /* A cooperative recovery must prove progress quickly.  A blocked
             * owner cannot repair itself, so retain bonds in NVS and reboot
             * before a multi-second invisible freeze can develop. */
            if (now - fault_since_us >= SOFT_RECOVERY_GRACE_US) {
                ESP_LOGE(TAG, "continuity did not recover within 150ms; restarting");
                /* A stalled owner may be holding a lock, and a cached
                 * neutral report cannot reach the peer before this reset. */
                esp_restart();
            }
        } else {
            fault_since_us = 0;
        }
        ESP_ERROR_CHECK(esp_task_wdt_reset());
        vTaskDelay(ms_to_ticks_min1(CONTINUITY_POLL_MS));
    }
}

void app_main(void)
{
    /* Stage 0 safety invariant: firmware starts with rumble disabled. */
    rumble_stop_all();

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES ||
        err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    ESP_ERROR_CHECK(ble_gamepad_start());
    ESP_ERROR_CHECK(input_mapper_start());

    ESP_LOGI(TAG, "Gemini HD bridge: USB input and captured rumble transport");
    ESP_ERROR_CHECK(usb_host_service_start());
    BaseType_t supervisor_ok = xTaskCreatePinnedToCore(
        continuity_supervisor_task, "continuity", 4096, NULL, 5, NULL, 1);
    ESP_ERROR_CHECK(supervisor_ok == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_LOGI(TAG, "USB Host ready; connect only the Gemini receiver");
    ESP_LOGI(TAG, "BLE HID advertising as Gemini HD Bridge");
#if CONFIG_GEMINI_DEBUG_FAULT_INJECTION || CONFIG_GEMINI_USB_FAULT_INJECTION
    xTaskCreate(debug_console_task, "fault_console", 4096, NULL, 2, NULL);
    ESP_LOGW(TAG, "DEBUG fault injection enabled");
#endif
}
