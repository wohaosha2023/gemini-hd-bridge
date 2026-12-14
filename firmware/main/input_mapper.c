#include "input_mapper.h"

#include <stdbool.h>
#include <inttypes.h>
#include <string.h>
#include "ble_gamepad.h"
#include "bridge_health.h"
#include "time_utils.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define RAW_REPORT_LENGTH 20
#define BLE_SEND_FAIL_LOG_PERIOD 100

static const char *TAG = "input_mapper";
static TaskHandle_t s_task;
static portMUX_TYPE s_input_lock = portMUX_INITIALIZER_UNLOCKED;
static uint8_t s_latest_raw[RAW_REPORT_LENGTH];
static uint64_t s_usb_sequence;
static uint64_t s_mapped_sequence;
static uint64_t s_input_epoch;
static bool s_latest_valid;

static int16_t read_i16(const uint8_t *data)
{
    return (int16_t)((uint16_t)data[0] | ((uint16_t)data[1] << 8));
}

static int16_t invert_axis(int16_t value)
{
    return value == INT16_MIN ? INT16_MAX : (int16_t)-value;
}

static uint8_t map_hat(uint8_t dpad)
{
    const bool up = dpad & 0x01;
    const bool down = dpad & 0x02;
    const bool left = dpad & 0x04;
    const bool right = dpad & 0x08;
    if (up && right) return 1;
    if (down && right) return 3;
    if (down && left) return 5;
    if (up && left) return 7;
    if (up) return 0;
    if (right) return 2;
    if (down) return 4;
    if (left) return 6;
    return 8;
}

static ble_gamepad_report_t map_report(const uint8_t *raw)
{
    ble_gamepad_report_t out = {0};
    if (raw[3] & 0x20) out.buttons |= BIT(0);  /* A */
    if (raw[3] & 0x10) out.buttons |= BIT(1);  /* B */
    if (raw[3] & 0x80) out.buttons |= BIT(3);  /* X: HID button usage 4 */
    if (raw[3] & 0x40) out.buttons |= BIT(4);  /* Y: HID button usage 5 */
    if (raw[3] & 0x01) out.buttons |= BIT(6);  /* LB: HID button usage 7 */
    if (raw[3] & 0x02) out.buttons |= BIT(7);  /* RB: HID button usage 8 */
    /* LT/RT are analog axes only; do not synthesize shoulder buttons. */
    if (raw[2] & 0x20) out.buttons |= BIT(10); /* Back: HID button usage 11 */
    if (raw[2] & 0x10) out.buttons |= BIT(11); /* Start: HID button usage 12 */
    if (raw[3] & 0x04) out.buttons |= BIT(12); /* Home */
    if (raw[2] & 0x40) out.buttons |= BIT(13); /* L3: HID button usage 14 */
    if (raw[2] & 0x80) out.buttons |= BIT(14); /* R3: HID button usage 15 */
    out.hat = map_hat(raw[2] & 0x0f);
    out.left_x = read_i16(raw + 6);
    out.left_y = invert_axis(read_i16(raw + 8));
    out.right_x = read_i16(raw + 10);
    out.right_y = invert_axis(read_i16(raw + 12));
    out.left_trigger = (uint16_t)raw[4] * 128U;
    out.right_trigger = (uint16_t)raw[5] * 128U;
    return out;
}

static void mapper_task(void *arg)
{
    (void)arg;
    uint8_t raw[RAW_REPORT_LENGTH];
    uint32_t send_failures = 0;
    while (true) {
        (void)ulTaskNotifyTake(pdTRUE, ms_to_ticks_min1(8));
        /* This is a scheduler/owner heartbeat, not an input-change marker.
         * A held stick produces identical reports and must remain healthy. */
        bridge_health_mapper(esp_timer_get_time());
        uint64_t sequence = 0;
        uint64_t epoch = 0;
        bool have_new = false;
        taskENTER_CRITICAL(&s_input_lock);
        if (s_latest_valid && s_usb_sequence != s_mapped_sequence) {
            memcpy(raw, s_latest_raw, sizeof(raw));
            sequence = s_usb_sequence;
            epoch = s_input_epoch;
            have_new = true;
        }
        taskEXIT_CRITICAL(&s_input_lock);
        if (have_new) {
            ble_gamepad_report_t mapped = map_report(raw);
            /* Serialize publication with invalidation. A preempted mapper
             * must never republish a report from before a disconnect. */
            taskENTER_CRITICAL(&s_input_lock);
            esp_err_t err = ESP_ERR_INVALID_STATE;
            if (s_latest_valid && epoch == s_input_epoch) {
                /* A newer valid frame can follow this one. Only invalidation
                 * must prevent publication of the captured frame. */
                err = ble_gamepad_cache_input(&mapped);
                s_mapped_sequence = sequence;
            }
            taskEXIT_CRITICAL(&s_input_lock);
            if (err == ESP_OK) ble_gamepad_wake_owner();
            if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
                ++send_failures;
                if (send_failures == 1U ||
                    (send_failures % BLE_SEND_FAIL_LOG_PERIOD) == 0U) {
                    ESP_LOGW(TAG, "BLE input send failed count=%" PRIu32 ": %s",
                             send_failures, esp_err_to_name(err));
                }
            } else if (send_failures != 0U) {
                ESP_LOGI(TAG, "BLE input send recovered after %" PRIu32 " failures",
                         send_failures);
                send_failures = 0;
            }
        }
    }
}

esp_err_t input_mapper_start(void)
{
    if (s_task != NULL) return ESP_ERR_INVALID_STATE;
    taskENTER_CRITICAL(&s_input_lock);
    s_usb_sequence = 0;
    s_mapped_sequence = 0;
    s_input_epoch = 0;
    s_latest_valid = false;
    memset(s_latest_raw, 0, sizeof(s_latest_raw));
    taskEXIT_CRITICAL(&s_input_lock);
    if (xTaskCreate(mapper_task, "input_mapper", 4096, NULL, 4, &s_task) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

bool input_mapper_submit(const uint8_t *report, size_t length)
{
    if (s_task != NULL && report != NULL && length == RAW_REPORT_LENGTH) {
        taskENTER_CRITICAL(&s_input_lock);
        if (s_latest_valid &&
            memcmp(s_latest_raw, report, RAW_REPORT_LENGTH) == 0) {
            taskEXIT_CRITICAL(&s_input_lock);
            return false;
        }
        const bool overwritten = s_latest_valid &&
                                 s_usb_sequence != s_mapped_sequence;
        memcpy(s_latest_raw, report, RAW_REPORT_LENGTH);
        ++s_usb_sequence;
        if (s_usb_sequence == 0) ++s_usb_sequence;
        s_latest_valid = true;
        taskEXIT_CRITICAL(&s_input_lock);
        xTaskNotifyGive(s_task);
        return overwritten;
    }
    return false;
}

void input_mapper_publish_neutral(void)
{
    taskENTER_CRITICAL(&s_input_lock);
    s_latest_valid = false;
    ++s_input_epoch;
    s_mapped_sequence = s_usb_sequence;
    memset(s_latest_raw, 0, sizeof(s_latest_raw));
    ble_gamepad_cache_neutral();
    taskEXIT_CRITICAL(&s_input_lock);
    bridge_health_usb_invalid();
    ble_gamepad_wake_owner();
}

void input_mapper_stop(void)
{
    if (s_task != NULL) {
        vTaskDelete(s_task);
        s_task = NULL;
    }
}
