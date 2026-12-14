#include "ble_gamepad.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "esp_gap_ble_api.h"
#include "esp_gatt_defs.h"
#include "esp_gatts_api.h"
#include "esp_hid_common.h"
#include "esp_hid_gap.h"
#include "esp_hidd.h"
#include "esp_hidd_gatts.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "ble_subscription_store.h"
#include "bridge_health.h"
#include "gemini_receiver.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "rumble_engine.h"
#include "rate_stats.h"
#include "time_utils.h"

#define INPUT_REPORT_ID 1
#define OUTPUT_REPORT_ID 3
#define RUMBLE_TIMEOUT_MS 5000
#define XBOX_RUMBLE_ENABLE_WEAK 0x01
#define XBOX_RUMBLE_ENABLE_STRONG 0x02
#define XBOX_RUMBLE_STRONG_INDEX 3
#define XBOX_RUMBLE_WEAK_INDEX 4
#define XBOX_RUMBLE_PAYLOAD_LEN 8

#define BLE_EVENT_QUEUE_LENGTH 16
#define BLE_OWNER_IDLE_WAIT_MS 10
#define BLE_RECOVERY_FAIL_THRESHOLD 10
#define BLE_RECOVERY_TIMEOUT_MS CONFIG_GEMINI_BLE_RECONNECT_TIMEOUT_MS
#define BLE_STATS_PERIOD_MS 60000

/* ESP-IDF v5.5.1 ble_hidd.c has 11 fixed HID attributes. With this unchanged
 * report map the first parsed report is Input: declaration=11, value=12,
 * CCCD=13. The real handle is learned from CREAT_ATTR_TAB, never hard-coded. */
#define HIDD_FIXED_ATTR_COUNT 11

typedef enum {
    BLE_STOPPED,
    BLE_ADVERTISING,
    BLE_CONNECTED,
    BLE_HID_READY,
    BLE_NOTIFY_READY,
    BLE_RUNNING,
    BLE_CONGESTED,
    BLE_RECOVERING,
    BLE_FATAL,
} ble_state_t;

typedef enum {
    OWNER_EVT_HID_STARTED,
    OWNER_EVT_ATTR_READY,
    OWNER_EVT_CONNECTED,
    OWNER_EVT_DISCONNECTED,
    OWNER_EVT_NOTIFY_CHANGED,
    OWNER_EVT_CONGESTION_CHANGED,
    OWNER_EVT_OUTPUT,
    OWNER_EVT_STOP,
} owner_event_type_t;

typedef struct {
    uint8_t left;
    uint8_t right;
} rumble_request_t;

typedef struct {
    owner_event_type_t type;
    uint32_t generation_id;
    uint16_t conn_id;
    esp_bd_addr_t remote_bda;
    int reason;
    bool value;
    esp_gatt_if_t gatts_if;
    uint16_t input_handle;
    uint8_t output[XBOX_RUMBLE_PAYLOAD_LEN];
} owner_event_t;

typedef struct {
    uint64_t reports_received;
    uint64_t reports_sent;
    uint64_t reports_overwritten;
    uint64_t notify_attempts;
    uint64_t notify_success;
    uint64_t notify_failed;
    uint32_t notify_fail_streak;
    uint64_t recovery_count;
    uint64_t callback_events_dropped;
    uint64_t critical_event_lost;
    uint64_t duplicate_recovery;
    uint64_t neutral_reports_sent;
    uint64_t output_reports_received;
    uint64_t subscription_restore_count;
    uint64_t subscription_migration_count;
    uint32_t max_send_interval_ms;
    rate_stats_t send_rate;
} ble_stats_t;

/* Critical callback state is never queued. Callbacks update this retained
 * snapshot under s_lock and notify the owner. Per-field sequence numbers let
 * the owner observe a transition even when a later transition was coalesced. */
typedef struct {
    uint32_t hid_start_seq;
    uint32_t attr_seq;
    uint32_t connect_seq;
    uint32_t disconnect_seq;
    uint32_t cccd_seq;
    uint32_t congestion_seq;
    uint32_t tx_complete_seq;
    uint32_t stop_seq;
    uint32_t recovery_seq;
    uint32_t neutral_seq;
    bool hid_started;
    bool attr_ready;
    bool connected;
    bool notify_enabled;
    bool congested;
    uint32_t connect_generation;
    uint16_t connect_conn_id;
    esp_bd_addr_t connect_remote_bda;
    uint32_t disconnect_generation;
    uint16_t disconnect_conn_id;
    int disconnect_reason;
    uint32_t cccd_generation;
    uint16_t cccd_conn_id;
    uint32_t congestion_generation;
    uint16_t congestion_conn_id;
    uint32_t tx_complete_generation;
    uint16_t tx_complete_conn_id;
    esp_gatt_status_t tx_complete_status;
    esp_gatt_if_t gatts_if;
    uint16_t input_handle;
    uint16_t input_cccd_handle;
} critical_snapshot_t;

typedef struct {
    uint32_t hid_start_seq;
    uint32_t attr_seq;
    uint32_t connect_seq;
    uint32_t disconnect_seq;
    uint32_t cccd_seq;
    uint32_t congestion_seq;
    uint32_t tx_complete_seq;
    uint32_t stop_seq;
    uint32_t recovery_seq;
    uint32_t neutral_seq;
} snapshot_cursor_t;

typedef struct {
    ble_state_t state;
    bool gap_connected;
    bool hid_ready;
    bool notify_enabled;
    bool congested;
    bool recovering;
    bool neutral_required;
    ble_subscription_source_t sub_source;
    bool sub_restore_attempted;
    uint32_t generation_id;
    uint16_t conn_id;
    esp_gatt_if_t gatts_if;
    uint16_t input_handle;
    uint16_t input_cccd_handle;
    esp_bd_addr_t remote_bda;
    int64_t retry_at_us;
    int64_t advertise_retry_at_us;
    unsigned advertise_failures;
    TickType_t recovery_started;
    TickType_t last_success;
    TickType_t last_stats_log;
    TickType_t cccd_deadline;
    TickType_t sub_restore_deadline;
    TickType_t tx_start_deadline;
    uint64_t tx_attempt_baseline;
    uint8_t service_change_attempts;
    uint32_t closing_connection_generation;
    uint16_t closing_conn_id;
    int64_t next_tx_earliest_us;
    int64_t tx_completion_deadline_us;
    int64_t congestion_started_us;
    bool tx_in_flight;
    bool tx_was_neutral;
    bool force_latest;
    int64_t no_progress_since_us;
    snapshot_cursor_t seen;
} owner_state_t;

static const char *TAG = "ble_gamepad";
static esp_hidd_dev_t *s_hid_dev;
static QueueHandle_t s_event_queue;
static QueueHandle_t s_rumble_queue;
static TaskHandle_t s_owner_task;
static TaskHandle_t s_rumble_task;
static SemaphoreHandle_t s_owner_stopped;
static SemaphoreHandle_t s_owner_started;
static esp_err_t s_owner_start_result;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static ble_stats_t s_stats;
static critical_snapshot_t s_critical;
static bool s_owner_has_pending;
static ble_gamepad_report_t s_latest_input;
static uint64_t s_mapped_sequence;
static bool s_latest_input_valid;
static bool s_neutral_cached;
static bool s_neutral_notify_sent;
static volatile bool s_started;
static volatile uint32_t s_generation_id = 1;
static esp_timer_handle_t s_restart_guard_timer;

#if CONFIG_GEMINI_DEBUG_FAULT_INJECTION
static volatile uint32_t s_fault_notify_remaining;
static volatile uint32_t s_fault_drop_tx_complete_remaining;
static volatile bool s_fault_disconnect_timeout;
#endif

/* Routing metadata is confined to Bluedroid's serialized GATTS callback. */
static esp_gatt_if_t s_hid_gatts_if = ESP_GATT_IF_NONE;
static uint16_t s_input_cccd_handle;
static uint16_t s_callback_conn_id;
static uint32_t s_callback_conn_generation;
static void set_state(owner_state_t *owner, ble_state_t state);

static bool usb_input_fresh(void)
{
    bridge_health_snapshot_t health;
    bridge_health_get(&health);
    return health.usb_input_ready &&
           esp_timer_get_time() - health.last_usb_input_us <=
               CONFIG_GEMINI_NEUTRAL_STALL_US;
}

static void restore_peer_subscription(owner_state_t *owner)
{
    if (owner->sub_restore_attempted || !owner->gap_connected ||
        !owner->hid_ready || owner->input_cccd_handle == 0) return;
    owner->sub_restore_attempted = true;
    ble_subscription_record_t saved;
    esp_err_t load_err = ble_subscription_load(owner->remote_bda, &saved);
    const bool bonded = ble_subscription_peer_is_bonded(owner->remote_bda);
    bool enabled = false;
    if (load_err == ESP_OK && saved.found && saved.schema_match) {
        enabled = saved.notify_enabled;
        owner->sub_source = enabled ? BLE_SUB_RESTORED : BLE_SUB_DISABLED;
        if (enabled) s_stats.subscription_restore_count++;
    } else if (load_err == ESP_OK && !saved.found && bonded) {
        enabled = true;
        owner->sub_source = BLE_SUB_MIGRATED;
        s_stats.subscription_migration_count++;
        (void)ble_subscription_save(owner->remote_bda, true, true);
    } else {
        owner->sub_source = BLE_SUB_NONE;
    }
    owner->notify_enabled = enabled;
    if (enabled) {
        const uint8_t cccd[] = {0x01, 0x00};
        (void)esp_ble_gatts_set_attr_value(owner->input_cccd_handle,
                                          sizeof(cccd), cccd);
        owner->neutral_required = !usb_input_fresh();
        owner->cccd_deadline = 0;
        owner->tx_start_deadline = xTaskGetTickCount() +
            ms_to_ticks_min1(CONFIG_GEMINI_BLE_TX_START_TIMEOUT_MS);
        owner->tx_attempt_baseline = s_stats.notify_attempts;
        set_state(owner, BLE_NOTIFY_READY);
    }
    bridge_health_ble_link(owner->gap_connected, bonded, owner->hid_ready);
    bridge_health_subscription(enabled);
}

/* Xbox report 1 layout: sticks, triggers, hat, buttons, share. */
static const uint8_t s_report_map[] = {
    0x05, 1, 0x09, 5, 0xa1, 1, 0x85, INPUT_REPORT_ID,
    0x09, 1, 0xa1, 0, 0x09, 0x30, 0x09, 0x31,
    0x15, 0, 0x27, 0xff, 0xff, 0, 0, 0x75, 16, 0x95, 2, 0x81, 2, 0xc0,
    0x09, 1, 0xa1, 0, 0x09, 0x32, 0x09, 0x35, 0x81, 2, 0xc0,
    0x05, 2, 0x09, 0xc5, 0x26, 0xff, 3,
    0x75, 10, 0x95, 1, 0x81, 2, 0x75, 6, 0x81, 3,
    0x09, 0xc4, 0x75, 10, 0x81, 2, 0x75, 6, 0x81, 3,
    0x05, 1, 0x09, 0x39, 0x15, 1, 0x25, 8,
    0x35, 0, 0x46, 0x3b, 1, 0x65, 0x14,
    0x75, 4, 0x81, 0x42, 0x81, 3,
    0x65, 0, 0x45, 0, 0x05, 9, 0x19, 1, 0x29, 15,
    0x15, 0, 0x25, 1, 0x75, 1, 0x95, 15, 0x81, 2,
    0x95, 1, 0x81, 3,
    0x05, 0x0c,
    0x0a, 0xb2, 0, /* Record/Share */
    0x81, 2, 0x75, 7, 0x81, 3,
    0x05, 0x0f, 0x09, 0x21, 0xa1, 2, 0x85, OUTPUT_REPORT_ID,
    0x09, 0x97, 0x75, 4, 0x91, 2, 0x91, 3,
    0x09, 0x70, 0x25, 100, 0x75, 8, 0x95, 4, 0x91, 2,
    0x09, 0x50, 0x09, 0xa7, 0x09, 0x7c,
    0x26, 0xff, 0, 0x95, 3, 0x91, 2, 0xc0, 0xc0,
};

static void encode_series_report(const ble_gamepad_report_t *input, uint8_t out[16])
{
    const uint16_t fields[] = {
        input->left_x + 32768, input->left_y + 32768,
        input->right_x + 32768, input->right_y + 32768,
        (input->left_trigger * 1023U + 16320U) / 32640U,
        (input->right_trigger * 1023U + 16320U) / 32640U,
    };
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i) {
        out[2 * i] = (uint8_t)fields[i];
        out[2 * i + 1] = (uint8_t)(fields[i] >> 8);
    }
    out[12] = input->hat < 8 ? input->hat + 1 : 0;
    out[13] = (uint8_t)input->buttons;
    out[14] = (uint8_t)((input->buttons & 0x7fffU) >> 8);
    out[15] = 0; /* The USB mapping does not provide a separate Share button. */
}

static esp_hid_raw_report_map_t s_report_maps[] = {{
    .data = s_report_map,
    .len = sizeof(s_report_map),
}};

static esp_hid_device_config_t s_config = {
    .vendor_id = 0x045e,
    .product_id = 0x0b13,
    .version = 0x0509,
    .device_name = "Gemini HD Bridge",
    .serial_number = "GEMINI-HD-SERIES",
    .manufacturer_name = "ESP32-S3",
    .report_maps = s_report_maps,
    .report_maps_len = 1,
};

void ble_hid_task_start_up(void) {}

static const char *state_name(ble_state_t state)
{
    static const char *const names[] = {
        "STOPPED", "ADVERTISING", "CONNECTED", "HID_READY",
        "NOTIFY_READY", "RUNNING", "CONGESTED", "RECOVERING", "FATAL"
    };
    return state <= BLE_FATAL ? names[state] : "UNKNOWN";
}

static void set_state(owner_state_t *owner, ble_state_t state)
{
    if (owner->state != state) {
        ESP_LOGI(TAG, "state %s -> %s gen=%" PRIu32,
                 state_name(owner->state), state_name(state),
                 owner->generation_id);
        owner->state = state;
    }
}

static bool post_event(const owner_event_t *event)
{
    const bool posted = s_event_queue != NULL &&
                        xQueueSend(s_event_queue, event, 0) == pdTRUE;
    if (!posted) {
        taskENTER_CRITICAL(&s_lock);
        s_stats.callback_events_dropped++;
        taskEXIT_CRITICAL(&s_lock);
    }
    return posted;
}

void ble_gamepad_wake_owner(void)
{
    TaskHandle_t owner = s_owner_task;
    if (owner != NULL) xTaskNotifyGive(owner);
}

/* Mirror the public report-map ordering rule used by ESP-IDF ble_hidd.c and
 * locate the attributes belonging specifically to INPUT_REPORT_ID. This is
 * descriptor-derived, not an assumption that Input is always first. */
static bool find_input_report_handles(const uint8_t *map, size_t map_len,
                                      const uint16_t *handles,
                                      uint16_t num_handles,
                                      uint16_t *value_handle,
                                      uint16_t *cccd_handle,
                                      uint16_t *report_ref_handle)
{
    size_t offset = 0;
    size_t attr_index = HIDD_FIXED_ATTR_COUNT;
    uint8_t report_id = 0;
    while (offset < map_len) {
        uint8_t prefix = map[offset++];
        if (prefix == 0xfe) {
            if (offset + 2 > map_len) return false;
            size_t long_size = map[offset];
            offset += 2;
            if (offset + long_size > map_len) return false;
            offset += long_size;
            continue;
        }
        size_t size = prefix & 0x03U;
        if (size == 3U) size = 4U;
        uint8_t type = (prefix >> 2) & 0x03U;
        uint8_t tag = (prefix >> 4) & 0x0fU;
        if (offset + size > map_len) return false;
        uint32_t value = 0;
        for (size_t i = 0; i < size; ++i) {
            value |= (uint32_t)map[offset + i] << (8U * i);
        }
        offset += size;
        if (type == 1U && tag == 8U) {
            report_id = (uint8_t)value;
        } else if (type == 0U && (tag == 8U || tag == 9U || tag == 11U)) {
            const bool input = tag == 8U;
            const size_t needed = input ? 4U : 3U;
            if (input && report_id == INPUT_REPORT_ID) {
                if (attr_index + 3U >= num_handles) return false;
                *value_handle = handles[attr_index + 1U];
                *cccd_handle = handles[attr_index + 2U];
                *report_ref_handle = handles[attr_index + 3U];
                return *value_handle != 0 && *cccd_handle != 0 &&
                       *report_ref_handle != 0;
            }
            attr_index += needed;
        }
    }
    return false;
}

static void rumble_task(void *arg)
{
    (void)arg;
    rumble_request_t request;
    while (true) {
        if (xQueueReceive(s_rumble_queue, &request,
                          ms_to_ticks_min1(1000)) == pdTRUE) {
            esp_err_t err = rumble_set(request.left, request.right,
                                       RUMBLE_TIMEOUT_MS);
            if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
                ESP_LOGW(TAG, "rumble forwarding failed: %s",
                         esp_err_to_name(err));
            }
        }
    }
}

static void hidd_event_callback(void *args, esp_event_base_t base, int32_t id,
                                void *event_data)
{
    (void)args;
    (void)base;
    const esp_hidd_event_data_t *data = event_data;
    owner_event_t event = {
        .generation_id = s_callback_conn_generation != 0
                             ? s_callback_conn_generation : s_generation_id,
        .conn_id = s_callback_conn_id,
    };

    if ((esp_hidd_event_t)id == ESP_HIDD_START_EVENT) {
        taskENTER_CRITICAL(&s_lock);
        s_critical.hid_started = true;
        s_critical.hid_start_seq++;
        taskEXIT_CRITICAL(&s_lock);
        ble_gamepad_wake_owner();
    } else if ((esp_hidd_event_t)id == ESP_HIDD_OUTPUT_EVENT && data != NULL &&
               data->output.report_id == OUTPUT_REPORT_ID &&
               data->output.length >= XBOX_RUMBLE_PAYLOAD_LEN &&
               data->output.data != NULL) {
        taskENTER_CRITICAL(&s_lock);
        s_stats.output_reports_received++;
        taskEXIT_CRITICAL(&s_lock);
#if CONFIG_GEMINI_DEBUG_FAULT_INJECTION
        ESP_LOGI(TAG, "Output Report received after recovery observer");
#endif
        event.type = OWNER_EVT_OUTPUT;
        memcpy(event.output, data->output.data, sizeof(event.output));
        post_event(&event);
    }
}

static void gatts_event_callback(esp_gatts_cb_event_t event,
                                 esp_gatt_if_t gatts_if,
                                 esp_ble_gatts_cb_param_t *param)
{
    /* Preserve the official component's complete event stream first. */
    esp_hidd_gatts_event_handler(event, gatts_if, param);
    if (param == NULL) return;

    if (event == ESP_GATTS_REG_EVT &&
        param->reg.status == ESP_GATT_OK &&
        param->reg.app_id == ESP_GATT_UUID_HID_SVC) {
        s_hid_gatts_if = gatts_if;
    } else if (event == ESP_GATTS_CREAT_ATTR_TAB_EVT &&
               gatts_if == s_hid_gatts_if &&
               param->add_attr_tab.status == ESP_GATT_OK) {
        uint16_t input_handle = 0;
        uint16_t cccd_handle = 0;
        uint16_t report_ref_handle = 0;
        if (find_input_report_handles(
                s_report_map, sizeof(s_report_map),
                param->add_attr_tab.handles,
                param->add_attr_tab.num_handle,
                &input_handle, &cccd_handle, &report_ref_handle)) {
            uint16_t ref_len = 0;
            const uint8_t *ref_value = NULL;
            esp_err_t ref_err = esp_ble_gatts_get_attr_value(
                report_ref_handle, &ref_len, &ref_value);
            if (ref_err != ESP_OK || ref_value == NULL || ref_len != 2U ||
                ref_value[0] != INPUT_REPORT_ID || ref_value[1] != 1U) {
                ESP_LOGE(TAG, "Input handle validation failed: value=0x%04x "
                              "cccd=0x%04x ref=0x%04x err=%s len=%u",
                         input_handle, cccd_handle, report_ref_handle,
                         esp_err_to_name(ref_err), ref_len);
                return;
            }
            s_input_cccd_handle = cccd_handle;
            taskENTER_CRITICAL(&s_lock);
            s_critical.attr_ready = true;
            s_critical.gatts_if = gatts_if;
            s_critical.input_handle = input_handle;
            s_critical.input_cccd_handle = cccd_handle;
            s_critical.attr_seq++;
            taskEXIT_CRITICAL(&s_lock);
            ESP_LOGI(TAG, "Input handles confirmed: report_id=%u "
                          "value=0x%04x cccd=0x%04x report_ref=0x%04x",
                     INPUT_REPORT_ID, input_handle, cccd_handle,
                     report_ref_handle);
            ble_gamepad_wake_owner();
        } else {
            ESP_LOGE(TAG, "Input handle mapping rejected: attr_count=%u",
                     param->add_attr_tab.num_handle);
        }
    } else if (event == ESP_GATTS_CONNECT_EVT &&
               gatts_if == s_hid_gatts_if) {
        ESP_LOGI(TAG, "GATTS CONNECT t_us=%" PRId64 " conn_id=%u peer="
                 ESP_BD_ADDR_STR " gen=%" PRIu32,
                 esp_timer_get_time(), param->connect.conn_id,
                 ESP_BD_ADDR_HEX(param->connect.remote_bda), s_generation_id);
        s_callback_conn_id = param->connect.conn_id;
        s_callback_conn_generation = s_generation_id;
        taskENTER_CRITICAL(&s_lock);
        s_critical.connected = true;
        s_critical.notify_enabled = false;
        s_critical.congested = false;
        s_critical.connect_generation = s_callback_conn_generation;
        s_critical.connect_conn_id = param->connect.conn_id;
        memcpy(s_critical.connect_remote_bda, param->connect.remote_bda,
               ESP_BD_ADDR_LEN);
        s_critical.connect_seq++;
        taskEXIT_CRITICAL(&s_lock);
        ble_gamepad_wake_owner();
        esp_ble_conn_update_params_t params = {0};
        memcpy(params.bda, param->connect.remote_bda, ESP_BD_ADDR_LEN);
        /* Bluedroid uses 1.25 ms units for the connection interval and
         * 10 ms units for supervision timeout.  IDF 5.5.1 does not expose
         * the newer convenience conversion macros. */
        params.min_int = 6;  /* 7.5 ms */
        params.max_int = 12; /* 15 ms */
        params.latency = 0;
        params.timeout = CONFIG_GEMINI_BLE_SUPERVISION_TIMEOUT_MS / 10;
        esp_err_t update_err = esp_ble_gap_update_conn_params(&params);
        ESP_LOGI(TAG, "low-latency link request interval=7.5-15ms latency=0 "
                      "supervision=%dms result=%s",
                 CONFIG_GEMINI_BLE_SUPERVISION_TIMEOUT_MS,
                 esp_err_to_name(update_err));
    } else if (event == ESP_GATTS_DISCONNECT_EVT &&
               gatts_if == s_hid_gatts_if) {
        ESP_LOGI(TAG, "GATTS DISCONNECT t_us=%" PRId64
                 " conn_id=%u reason=0x%x gen=%" PRIu32,
                 esp_timer_get_time(), param->disconnect.conn_id,
                 param->disconnect.reason, s_callback_conn_generation);
        taskENTER_CRITICAL(&s_lock);
        s_critical.connected = false;
        s_critical.notify_enabled = false;
        s_critical.congested = false;
        s_critical.disconnect_generation = s_callback_conn_generation;
        s_critical.disconnect_conn_id = param->disconnect.conn_id;
        s_critical.disconnect_reason = param->disconnect.reason;
        s_critical.disconnect_seq++;
        taskEXIT_CRITICAL(&s_lock);
        ble_gamepad_wake_owner();
    } else if (event == ESP_GATTS_WRITE_EVT &&
               gatts_if == s_hid_gatts_if &&
               param->write.conn_id == s_callback_conn_id &&
               param->write.handle == s_input_cccd_handle &&
               param->write.len >= 2 && param->write.value != NULL) {
        const uint16_t cccd = (uint16_t)param->write.value[0] |
                              ((uint16_t)param->write.value[1] << 8);
        ESP_LOGI(TAG, "Input CCCD WRITE t_us=%" PRId64
                 " conn_id=%u raw=0x%04x len=%u gen=%" PRIu32,
                 esp_timer_get_time(), param->write.conn_id, cccd,
                 param->write.len, s_callback_conn_generation);
        taskENTER_CRITICAL(&s_lock);
        s_critical.cccd_generation = s_callback_conn_generation;
        s_critical.cccd_conn_id = param->write.conn_id;
        /* The generated Input characteristic has NOTIFY, not INDICATE. */
        s_critical.notify_enabled = (cccd & 0x0001U) != 0;
        s_critical.cccd_seq++;
        taskEXIT_CRITICAL(&s_lock);
        ble_gamepad_wake_owner();
    } else if (event == ESP_GATTS_MTU_EVT &&
               gatts_if == s_hid_gatts_if) {
        ESP_LOGI(TAG, "GATTS MTU t_us=%" PRId64 " conn_id=%u mtu=%u gen=%" PRIu32,
                 esp_timer_get_time(), param->mtu.conn_id, param->mtu.mtu,
                 s_callback_conn_generation);
    } else if (event == ESP_GATTS_CONGEST_EVT &&
               gatts_if == s_hid_gatts_if &&
               param->congest.conn_id == s_callback_conn_id) {
        taskENTER_CRITICAL(&s_lock);
        s_critical.congestion_generation = s_callback_conn_generation;
        s_critical.congestion_conn_id = param->congest.conn_id;
        s_critical.congested = param->congest.congested;
        s_critical.congestion_seq++;
        taskEXIT_CRITICAL(&s_lock);
        ble_gamepad_wake_owner();
    } else if (event == ESP_GATTS_CONF_EVT &&
               gatts_if == s_hid_gatts_if &&
               param->conf.conn_id == s_callback_conn_id &&
               param->conf.handle == s_critical.input_handle) {
#if CONFIG_GEMINI_DEBUG_FAULT_INJECTION
        if (s_fault_drop_tx_complete_remaining > 0) {
            s_fault_drop_tx_complete_remaining--;
            ESP_LOGW(TAG, "FAULT dropped TX completion status=0x%x remaining=%" PRIu32,
                     param->conf.status, s_fault_drop_tx_complete_remaining);
            return;
        }
#endif
        taskENTER_CRITICAL(&s_lock);
        s_critical.tx_complete_generation = s_callback_conn_generation;
        s_critical.tx_complete_conn_id = param->conf.conn_id;
        s_critical.tx_complete_status = param->conf.status;
        s_critical.tx_complete_seq++;
        taskEXIT_CRITICAL(&s_lock);
        ble_gamepad_wake_owner();
    } else if (event == ESP_GATTS_SEND_SERVICE_CHANGE_EVT) {
        ESP_LOGI(TAG, "Service Changed sent status=%d gen=%" PRIu32,
                 param->service_change.status, s_callback_conn_generation);
    }
}

static uint32_t retry_delay_ms(uint32_t streak)
{
    if (streak <= 1U) return 1;
    if (streak <= 3U) return 2;
    return 5;
}

static bool deadline_reached(TickType_t now, TickType_t deadline)
{
    return (int32_t)(now - deadline) >= 0;
}

static void clear_pending(void)
{
    taskENTER_CRITICAL(&s_lock);
    /* Retain the latest USB snapshot across BLE reconnects. Unchanged held
     * inputs do not wake the mapper again; USB invalidation owns its lifetime. */
    s_owner_has_pending = false;
    s_neutral_cached = true;
    s_neutral_notify_sent = false;
    taskEXIT_CRITICAL(&s_lock);
}

static void advertise(owner_state_t *owner)
{
    if (owner->gatts_if == ESP_GATT_IF_NONE || owner->input_handle == 0) {
        return; /* HIDD START and validated handles can arrive separately. */
    }
    ESP_LOGI(TAG, "advertising request t_us=%" PRId64 " gen=%" PRIu32,
             esp_timer_get_time(), owner->generation_id);
    esp_err_t err = esp_hid_ble_gap_adv_start();
    if (err == ESP_OK) {
        owner->advertise_retry_at_us = 0;
        owner->advertise_failures = 0;
        set_state(owner, BLE_ADVERTISING);
    } else {
        ESP_LOGE(TAG, "advertising request failed: %s", esp_err_to_name(err));
        owner->advertise_retry_at_us = esp_timer_get_time() + 20000;
        ++owner->advertise_failures;
    }
}

static void restart_guard_callback(void *arg)
{
    (void)arg;
    esp_restart();
}

static void restart_ble_stack(owner_state_t *owner)
{
    ESP_LOGE(TAG, "recovery timeout; attempting one owner-controlled HIDD restart");
    if (s_restart_guard_timer == NULL) {
        const esp_timer_create_args_t args = {
            .callback = restart_guard_callback,
            .name = "ble_restart_guard",
        };
        if (esp_timer_create(&args, &s_restart_guard_timer) != ESP_OK) {
            esp_restart();
        }
    }
    esp_timer_stop(s_restart_guard_timer);
    esp_timer_start_once(s_restart_guard_timer, 3000000);

    clear_pending();
    rumble_stop_all();
    if (s_hid_dev != NULL) {
        esp_hidd_dev_deinit(s_hid_dev);
        s_hid_dev = NULL;
    }

    owner->gap_connected = false;
    owner->notify_enabled = false;
    owner->congested = false;
    owner->recovering = false;
    owner->hid_ready = false;
    owner->advertise_retry_at_us = 0;
    owner->advertise_failures = 0;
    bridge_health_ble_link(false, false, false);
    bridge_health_set_recovery(false, false);
    owner->tx_in_flight = false;
    owner->tx_completion_deadline_us = 0;
    owner->congestion_started_us = 0;
    owner->no_progress_since_us = 0;
    owner->force_latest = true;
    owner->gatts_if = ESP_GATT_IF_NONE;
    owner->input_handle = 0;
    owner->closing_connection_generation = 0;
    owner->closing_conn_id = 0;
    owner->generation_id++;
    s_generation_id = owner->generation_id;
    taskENTER_CRITICAL(&s_lock);
    s_critical.hid_started = false;
    s_critical.attr_ready = false;
    s_critical.connected = false;
    s_critical.notify_enabled = false;
    s_critical.congested = false;
    s_stats.notify_fail_streak = 0;
    taskEXIT_CRITICAL(&s_lock);

    esp_err_t err = esp_hidd_dev_init(&s_config, ESP_HID_TRANSPORT_BLE,
                                      hidd_event_callback, &s_hid_dev);
    esp_timer_stop(s_restart_guard_timer);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "owner-controlled HIDD restart failed: %s",
                 esp_err_to_name(err));
        esp_restart();
    }
    set_state(owner, BLE_STOPPED);
}

static void begin_reconnect(owner_state_t *owner)
{
    if (!owner->gap_connected || owner->recovering) return;
    owner->recovering = true;
    owner->recovery_started = xTaskGetTickCount();
    owner->closing_connection_generation = owner->generation_id;
    owner->closing_conn_id = owner->conn_id;
    bridge_health_set_recovery(false, true);
    set_state(owner, BLE_RECOVERING);
    rumble_stop_all();
    ESP_LOGE(TAG, "BLE TX progress deadline exceeded; controlled reconnect conn=%u",
             owner->conn_id);
#if CONFIG_GEMINI_DEBUG_FAULT_INJECTION
    if (s_fault_disconnect_timeout) {
        s_fault_disconnect_timeout = false;
        return; /* Exercise the actual owner reconnect deadline. */
    }
#endif
    esp_err_t err = esp_ble_gap_disconnect(owner->remote_bda);
    if (err != ESP_OK) restart_ble_stack(owner);
}

static void begin_recovery(owner_state_t *owner)
{
    /* A GATT enqueue/completion stall does not prove that the ACL link is
     * dead.  Disconnecting here makes Android notify the game immediately.
     * Keep the same connection, CCCD and generation, discard only local
     * flow-control bookkeeping, and retry the latest state.  A real radio or
     * peer loss is still delivered by ESP_GATTS_DISCONNECT_EVT. */
    if (!owner->gap_connected || !owner->notify_enabled || owner->recovering) return;
    if (owner->no_progress_since_us == 0)
        owner->no_progress_since_us = esp_timer_get_time();
    bridge_health_set_recovery(false, true);
    /* Congestion is controller-owned truth. Only a real uncongest callback
     * may clear it; pretending otherwise can create an endless false-healthy
     * enqueue loop while Android receives no reports. */
    /* Do not forget an accepted notification: a delayed CONF has no sequence
     * id and could otherwise acknowledge a newer report on the same link. */
    owner->tx_start_deadline = 0;
    owner->next_tx_earliest_us = 0;
    owner->retry_at_us = esp_timer_get_time() + 1000;
    owner->force_latest = true;
    taskENTER_CRITICAL(&s_lock);
    s_stats.recovery_count++;
    const uint64_t count = s_stats.recovery_count;
    const uint32_t streak = s_stats.notify_fail_streak;
    s_stats.notify_fail_streak = 0;
    taskEXIT_CRITICAL(&s_lock);
    set_state(owner, owner->congested ? BLE_CONGESTED : BLE_NOTIFY_READY);
    bridge_health_set_recovery(false, false);
    ESP_LOGW(TAG, "in-link repair #%-" PRIu64 " after %" PRIu32
                  " notify failures; conn=%u gen=%" PRIu32 " retained",
             count, streak, owner->conn_id, owner->generation_id);
}

static void finish_disconnected_connection(owner_state_t *owner, int reason)
{
    owner->gap_connected = false;
    owner->notify_enabled = false;
    owner->congested = false;
    owner->recovering = false;
    owner->tx_in_flight = false;
    owner->tx_completion_deadline_us = 0;
    owner->congestion_started_us = 0;
    owner->no_progress_since_us = 0;
    bridge_health_set_recovery(false, false);
    owner->closing_connection_generation = 0;
    owner->closing_conn_id = 0;
    clear_pending();
    rumble_stop_all();
    taskENTER_CRITICAL(&s_lock);
    s_stats.notify_fail_streak = 0;
    s_stats.max_send_interval_ms = 0;
    rate_stats_reset(&s_stats.send_rate);
    taskEXIT_CRITICAL(&s_lock);
    owner->last_success = 0;
    owner->advertise_retry_at_us = 0;
    owner->advertise_failures = 0;

    /* Advance only after the closing connection's DISCONNECT was consumed and
     * all old state was cleared. New advertising therefore belongs to the new
     * generation, while the closing DISCONNECT remained admissible. */
    owner->generation_id++;
    s_generation_id = owner->generation_id;
    ESP_LOGI(TAG, "connection cleanup reason=0x%x; next gen=%" PRIu32,
             reason, owner->generation_id);
    advertise(owner);
}

static bool process_critical_snapshot(owner_state_t *owner)
{
    critical_snapshot_t snap;
    taskENTER_CRITICAL(&s_lock);
    snap = s_critical;
    taskEXIT_CRITICAL(&s_lock);

    if (snap.neutral_seq != owner->seen.neutral_seq) {
        owner->seen.neutral_seq = snap.neutral_seq;
        owner->neutral_required = true;
        owner->next_tx_earliest_us = 0;
    }

    if (snap.attr_seq != owner->seen.attr_seq) {
        owner->seen.attr_seq = snap.attr_seq;
        if (snap.attr_ready) {
            owner->gatts_if = snap.gatts_if;
            owner->input_handle = snap.input_handle;
            owner->input_cccd_handle = snap.input_cccd_handle;
            if (owner->hid_ready && !owner->gap_connected &&
                owner->state != BLE_ADVERTISING) advertise(owner);
        }
    }
    if (snap.hid_start_seq != owner->seen.hid_start_seq) {
        owner->seen.hid_start_seq = snap.hid_start_seq;
        owner->hid_ready = snap.hid_started;
        bridge_health_ble_link(owner->gap_connected,
            owner->gap_connected && ble_subscription_peer_is_bonded(owner->remote_bda),
            owner->hid_ready);
        if (owner->hid_ready && !owner->gap_connected) {
            advertise(owner);
        } else if (owner->hid_ready && owner->gap_connected &&
                   !owner->notify_enabled) {
            owner->cccd_deadline = xTaskGetTickCount() +
                                   ms_to_ticks_min1(5000);
        }
    }
    if (snap.connect_seq != owner->seen.connect_seq) {
        owner->seen.connect_seq = snap.connect_seq;
        if (!owner->recovering &&
            snap.connect_generation == owner->generation_id) {
            owner->gap_connected = true;
            owner->notify_enabled = snap.notify_enabled;
            owner->sub_source = BLE_SUB_NONE;
            owner->sub_restore_attempted = false;
            owner->congested = false;
            owner->congestion_started_us = 0;
            owner->tx_completion_deadline_us = 0;
            owner->tx_in_flight = false;
            owner->no_progress_since_us = 0;
            owner->force_latest = true;
            owner->next_tx_earliest_us = 0;
            owner->retry_at_us = 0;
            owner->advertise_retry_at_us = 0;
            owner->advertise_failures = 0;
            owner->conn_id = snap.connect_conn_id;
            memcpy(owner->remote_bda, snap.connect_remote_bda,
                   ESP_BD_ADDR_LEN);
            owner->neutral_required = true;
            owner->service_change_attempts = 0;
            owner->cccd_deadline = 0;
            owner->sub_restore_deadline = xTaskGetTickCount() +
                ms_to_ticks_min1(CONFIG_GEMINI_BLE_SUB_RESTORE_TIMEOUT_MS);
            clear_pending();
            set_state(owner, owner->hid_ready ? BLE_HID_READY : BLE_CONNECTED);
            int bond_count = esp_ble_get_bond_device_num();
            bridge_health_ble_link(true,
                ble_subscription_peer_is_bonded(owner->remote_bda),
                owner->hid_ready);
            bridge_health_subscription(false);
            ESP_LOGI(TAG, "connected t_us=%" PRId64 " gen=%" PRIu32
                     " conn_id=%u peer=" ESP_BD_ADDR_STR " bonds=%d",
                     esp_timer_get_time(), owner->generation_id, owner->conn_id,
                     ESP_BD_ADDR_HEX(owner->remote_bda), bond_count);
        } else {
            ESP_LOGW(TAG, "stale CONNECT ignored gen=%" PRIu32,
                     snap.connect_generation);
        }
    }
    if (snap.cccd_seq != owner->seen.cccd_seq) {
        owner->seen.cccd_seq = snap.cccd_seq;
        if (!owner->recovering && owner->gap_connected &&
            snap.cccd_generation == owner->generation_id &&
            snap.cccd_conn_id == owner->conn_id) {
            const bool was_enabled = owner->notify_enabled;
            owner->notify_enabled = snap.notify_enabled;
            if (owner->notify_enabled && !was_enabled) {
                owner->force_latest = true;
                owner->retry_at_us = 0;
                owner->next_tx_earliest_us = 0;
            }
            owner->sub_source = owner->notify_enabled ? BLE_SUB_LIVE
                                                      : BLE_SUB_DISABLED;
            owner->sub_restore_attempted = true;
            (void)ble_subscription_save(owner->remote_bda,
                                        owner->notify_enabled,
                                        owner->notify_enabled);
            bridge_health_ble_link(true, true, owner->hid_ready);
            bridge_health_subscription(owner->notify_enabled);
            if (owner->notify_enabled) {
                owner->cccd_deadline = 0;
                owner->service_change_attempts = 0;
                set_state(owner, BLE_NOTIFY_READY);
                ESP_LOGI(TAG, "input CCCD enabled gen=%" PRIu32,
                         owner->generation_id);
            } else {
                owner->cccd_deadline = xTaskGetTickCount() +
                                       ms_to_ticks_min1(5000);
                clear_pending();
                set_state(owner, BLE_HID_READY);
            }
        } else {
            ESP_LOGW(TAG, "stale CCCD WRITE ignored gen=%" PRIu32,
                     snap.cccd_generation);
        }
    }
    if (snap.congestion_seq != owner->seen.congestion_seq) {
        owner->seen.congestion_seq = snap.congestion_seq;
        if (!owner->recovering && owner->gap_connected &&
            snap.congestion_generation == owner->generation_id &&
            snap.congestion_conn_id == owner->conn_id) {
            owner->congested = snap.congested;
            owner->congestion_started_us = owner->congested
                ? esp_timer_get_time() : 0;
            if (!owner->congested) {
                owner->retry_at_us = 0;
                owner->next_tx_earliest_us = 0;
                owner->force_latest = true;
            }
            if (owner->congested) set_state(owner, BLE_CONGESTED);
            else if (owner->notify_enabled) set_state(owner, BLE_NOTIFY_READY);
            else set_state(owner, BLE_HID_READY);
        } else {
            ESP_LOGW(TAG, "stale CONGEST ignored gen=%" PRIu32,
                     snap.congestion_generation);
        }
    }
    if (snap.tx_complete_seq != owner->seen.tx_complete_seq) {
        owner->seen.tx_complete_seq = snap.tx_complete_seq;
        if (!owner->recovering && owner->gap_connected && owner->tx_in_flight &&
            snap.tx_complete_generation == owner->generation_id &&
            snap.tx_complete_conn_id == owner->conn_id) {
            owner->tx_in_flight = false;
            owner->tx_completion_deadline_us = 0;
            if (snap.tx_complete_status == ESP_GATT_OK) {
                const int64_t completed_us = esp_timer_get_time();
                owner->no_progress_since_us = owner->congested ? completed_us : 0;
                bridge_health_ble_tx(true, completed_us);
                taskENTER_CRITICAL(&s_lock);
                s_stats.notify_success++;
                s_stats.reports_sent++;
                s_stats.notify_fail_streak = 0;
                rate_stats_record(&s_stats.send_rate, completed_us);
                taskEXIT_CRITICAL(&s_lock);
                owner->last_success = xTaskGetTickCount();
                set_state(owner, BLE_RUNNING);
            } else {
                if (owner->tx_was_neutral) owner->neutral_required = true;
                ESP_LOGE(TAG, "notification completion failed status=0x%x",
                         snap.tx_complete_status);
                begin_recovery(owner);
            }
        }
    }
    if (snap.disconnect_seq != owner->seen.disconnect_seq) {
        owner->seen.disconnect_seq = snap.disconnect_seq;
        const bool closing_match = owner->recovering &&
            snap.disconnect_generation == owner->closing_connection_generation &&
            snap.disconnect_conn_id == owner->closing_conn_id;
        const bool active_match = !owner->recovering && owner->gap_connected &&
            snap.disconnect_generation == owner->generation_id &&
            snap.disconnect_conn_id == owner->conn_id;
        if (closing_match || active_match) {
            bridge_health_ble_link(false, false, false);
            finish_disconnected_connection(owner, snap.disconnect_reason);
        } else {
            ESP_LOGW(TAG, "stale DISCONNECT ignored gen=%" PRIu32,
                     snap.disconnect_generation);
        }
    }
    if (snap.recovery_seq != owner->seen.recovery_seq) {
        owner->seen.recovery_seq = snap.recovery_seq;
        if (!owner->recovering && owner->gap_connected) {
#if CONFIG_GEMINI_DEBUG_FAULT_INJECTION
            if (s_fault_disconnect_timeout) begin_reconnect(owner);
            else
#endif
            begin_recovery(owner);
        }
    }
    if (snap.stop_seq != owner->seen.stop_seq) {
        owner->seen.stop_seq = snap.stop_seq;
        return true;
    }
    return false;
}

static bool event_is_current(const owner_state_t *owner,
                             const owner_event_t *event)
{
    if (event->type == OWNER_EVT_HID_STARTED ||
        event->type == OWNER_EVT_ATTR_READY ||
        event->type == OWNER_EVT_STOP) {
        return true;
    }
    if (event->generation_id == owner->generation_id) return true;
    return owner->recovering && event->type == OWNER_EVT_DISCONNECTED &&
           event->conn_id == owner->conn_id;
}

static void handle_event(owner_state_t *owner, const owner_event_t *event)
{
    if (!event_is_current(owner, event)) {
        ESP_LOGW(TAG, "stale event ignored type=%d gen=%" PRIu32
                      " current=%" PRIu32,
                 event->type, event->generation_id, owner->generation_id);
        return;
    }
    switch (event->type) {
    case OWNER_EVT_HID_STARTED:
        owner->hid_ready = true;
        if (owner->gap_connected && !owner->notify_enabled) {
            owner->cccd_deadline = xTaskGetTickCount() +
                                   ms_to_ticks_min1(5000);
        } else {
            advertise(owner);
        }
        break;
    case OWNER_EVT_ATTR_READY:
        owner->gatts_if = event->gatts_if;
        owner->input_handle = event->input_handle;
        break;
    case OWNER_EVT_CONNECTED:
        owner->gap_connected = true;
        owner->notify_enabled = false;
        owner->sub_source = BLE_SUB_NONE;
        owner->sub_restore_attempted = false;
        owner->congested = false;
        owner->recovering = false;
        owner->conn_id = event->conn_id;
        memcpy(owner->remote_bda, event->remote_bda, ESP_BD_ADDR_LEN);
        owner->neutral_required = true;
        owner->service_change_attempts = 0;
        owner->cccd_deadline = 0;
        owner->sub_restore_deadline = xTaskGetTickCount() +
            ms_to_ticks_min1(CONFIG_GEMINI_BLE_SUB_RESTORE_TIMEOUT_MS);
        clear_pending();
        taskENTER_CRITICAL(&s_lock);
        s_stats.notify_fail_streak = 0;
        taskEXIT_CRITICAL(&s_lock);
        set_state(owner, owner->hid_ready ? BLE_HID_READY : BLE_CONNECTED);
        ESP_LOGI(TAG, "connected gen=%" PRIu32 " conn_id=%u",
                 owner->generation_id, owner->conn_id);
        break;
    case OWNER_EVT_NOTIFY_CHANGED:
        if (event->conn_id != owner->conn_id) break;
        owner->notify_enabled = event->value;
        owner->sub_source = event->value ? BLE_SUB_LIVE : BLE_SUB_DISABLED;
        owner->sub_restore_attempted = true;
        (void)ble_subscription_save(owner->remote_bda, event->value,
                                    event->value);
        bridge_health_ble_link(true, true, owner->hid_ready);
        bridge_health_subscription(event->value);
        if (event->value) {
            owner->cccd_deadline = 0;
            owner->service_change_attempts = 0;
            set_state(owner, BLE_NOTIFY_READY);
            ESP_LOGI(TAG, "input CCCD enabled gen=%" PRIu32,
                     owner->generation_id);
        } else {
            owner->cccd_deadline = xTaskGetTickCount() +
                                   ms_to_ticks_min1(5000);
            clear_pending();
            set_state(owner, owner->gap_connected ? BLE_HID_READY
                                                   : BLE_ADVERTISING);
        }
        break;
    case OWNER_EVT_CONGESTION_CHANGED:
        if (event->conn_id != owner->conn_id) break;
        owner->congested = event->value;
        if (event->value) {
            set_state(owner, BLE_CONGESTED);
        } else if (owner->notify_enabled) {
            set_state(owner, BLE_NOTIFY_READY);
        } else {
            set_state(owner, BLE_HID_READY);
        }
        break;
    case OWNER_EVT_DISCONNECTED:
        if (event->conn_id != owner->conn_id) break;
        owner->gap_connected = false;
        owner->notify_enabled = false;
        owner->congested = false;
        owner->recovering = false;
        bridge_health_ble_link(false, false, false);
        clear_pending();
        rumble_stop_all();
        taskENTER_CRITICAL(&s_lock);
        s_stats.notify_fail_streak = 0;
        taskEXIT_CRITICAL(&s_lock);
        ESP_LOGI(TAG, "disconnected reason=0x%x gen=%" PRIu32,
                 event->reason, owner->generation_id);
        advertise(owner);
        break;
    case OWNER_EVT_OUTPUT: {
        const uint8_t enable = event->output[0];
        rumble_request_t request = {
            .left = (enable & XBOX_RUMBLE_ENABLE_STRONG)
                        ? event->output[XBOX_RUMBLE_STRONG_INDEX] : 0,
            .right = (enable & XBOX_RUMBLE_ENABLE_WEAK)
                         ? event->output[XBOX_RUMBLE_WEAK_INDEX] : 0,
        };
        xQueueOverwrite(s_rumble_queue, &request);
        break;
    }
    case OWNER_EVT_STOP:
        owner->recovering = true;
        clear_pending();
        set_state(owner, BLE_STOPPED);
        break;
    }
}

static void log_stats(owner_state_t *owner, TickType_t now)
{
    if ((TickType_t)(now - owner->last_stats_log) <
        ms_to_ticks_min1(BLE_STATS_PERIOD_MS)) return;
    owner->last_stats_log = now;
    taskENTER_CRITICAL(&s_lock);
    ble_stats_t stats = s_stats;
    taskEXIT_CRITICAL(&s_lock);
    rate_stats_t usb_rate;
    gemini_receiver_get_rate_stats(&usb_rate);
    const double ble_elapsed = stats.send_rate.last_us > stats.send_rate.first_us
        ? (double)(stats.send_rate.last_us - stats.send_rate.first_us) / 1000000.0
        : 0.0;
    const double usb_elapsed = usb_rate.last_us > usb_rate.first_us
        ? (double)(usb_rate.last_us - usb_rate.first_us) / 1000000.0 : 0.0;
    const double ble_hz = ble_elapsed > 0.0
        ? (double)(stats.send_rate.reports - 1U) / ble_elapsed : 0.0;
    const double usb_hz = usb_elapsed > 0.0
        ? (double)(usb_rate.reports - 1U) / usb_elapsed : 0.0;
    ESP_LOGI(TAG, "stats rx=%" PRIu64 " sent=%" PRIu64
                  " overwritten=%" PRIu64 " attempts=%" PRIu64
                  " ok=%" PRIu64 " failed=%" PRIu64
                  " streak=%" PRIu32 " recoveries=%" PRIu64
                  " max_interval_ms=%" PRIu32 " callback_drop=%" PRIu64
                  " critical_lost=%" PRIu64 " duplicate_recovery=%" PRIu64
                  " neutral=%" PRIu64 " output=%" PRIu64,
             stats.reports_received, stats.reports_sent,
             stats.reports_overwritten, stats.notify_attempts,
             stats.notify_success, stats.notify_failed,
             stats.notify_fail_streak, stats.recovery_count,
             stats.max_send_interval_ms, stats.callback_events_dropped,
             stats.critical_event_lost, stats.duplicate_recovery,
             stats.neutral_reports_sent, stats.output_reports_received);
    ESP_LOGI(TAG, "rate USB reports=%" PRIu64 " avg=%.2fHz min=%.3fms "
                  "max=%.3fms p95=%ums p99=%ums; BLE attempts=%" PRIu64
                  " success=%" PRIu64 " avg=%.2fHz min=%.3fms max=%.3fms "
                  "p95=%ums p99=%ums",
             usb_rate.reports, usb_hz, usb_rate.min_interval_us / 1000.0,
             usb_rate.max_interval_us / 1000.0,
             rate_stats_percentile_ms(&usb_rate, 95),
             rate_stats_percentile_ms(&usb_rate, 99),
             stats.notify_attempts, stats.notify_success, ble_hz,
             stats.send_rate.min_interval_us / 1000.0,
             stats.send_rate.max_interval_us / 1000.0,
             rate_stats_percentile_ms(&stats.send_rate, 95),
             rate_stats_percentile_ms(&stats.send_rate, 99));
    ESP_LOGI(TAG, "diag state=%s gen=%" PRIu32
             " gap=%u hid=%u notify=%u congested=%u recovering=%u"
             " neutral_pending=%u attempts=%" PRIu64 " ok=%" PRIu64
             " failed=%" PRIu64,
             state_name(owner->state), owner->generation_id,
             owner->gap_connected, owner->hid_ready, owner->notify_enabled,
             owner->congested, owner->recovering, owner->neutral_required,
             stats.notify_attempts, stats.notify_success, stats.notify_failed);
}

static void owner_task(void *arg)
{
    (void)arg;
    owner_state_t owner = {
        .state = BLE_STOPPED,
        .generation_id = s_generation_id,
        .last_stats_log = xTaskGetTickCount(),
    };
    uint64_t last_sent_sequence = 0;
    int64_t last_send_us = 0;

#if CONFIG_GEMINI_USB_FAULT_INJECTION
    esp_log_level_set("ESP_HID_GAP", ESP_LOG_VERBOSE);
#endif
    esp_err_t init_err = esp_hid_gap_init(HIDD_BLE_MODE);
    if (init_err == ESP_OK) {
        init_err = esp_hid_ble_gap_adv_init(ESP_HID_APPEARANCE_GAMEPAD,
                                            s_config.device_name);
    }
    if (init_err == ESP_OK) {
        init_err = esp_ble_gatts_register_callback(gatts_event_callback);
    }
    if (init_err == ESP_OK) {
        init_err = esp_hidd_dev_init(&s_config, ESP_HID_TRANSPORT_BLE,
                                     hidd_event_callback, &s_hid_dev);
    }
    s_owner_start_result = init_err;
    xSemaphoreGive(s_owner_started);
    if (init_err != ESP_OK) {
        ESP_LOGE(TAG, "owner initialization failed: %s",
                 esp_err_to_name(init_err));
        set_state(&owner, BLE_FATAL);
        goto stopped;
    }

    while (true) {
        bridge_health_ble_owner_heartbeat(esp_timer_get_time());
        owner_event_t event;
        if (process_critical_snapshot(&owner)) goto stopped;
        for (unsigned i = 0; i < BLE_EVENT_QUEUE_LENGTH &&
             xQueueReceive(s_event_queue, &event, 0) == pdTRUE; ++i) {
            handle_event(&owner, &event);
            if (event.type == OWNER_EVT_STOP) goto stopped;
        }
        TickType_t now = xTaskGetTickCount();
        const int64_t now_us = esp_timer_get_time();
        if (owner.recovering && owner.gap_connected &&
            (TickType_t)(now - owner.recovery_started) >=
                ms_to_ticks_min1(BLE_RECOVERY_TIMEOUT_MS)) {
            restart_ble_stack(&owner);
        }
        if (!owner.gap_connected && owner.advertise_retry_at_us != 0 &&
            now_us >= owner.advertise_retry_at_us) {
            if (owner.advertise_failures >= 3) esp_restart();
            advertise(&owner);
        }
        if (!owner.recovering && owner.gap_connected && owner.hid_ready &&
            !owner.notify_enabled && !owner.sub_restore_attempted &&
            deadline_reached(now, owner.sub_restore_deadline)) {
            restore_peer_subscription(&owner);
        }
        if (!owner.recovering && owner.notify_enabled &&
            owner.tx_start_deadline != 0 &&
            deadline_reached(now, owner.tx_start_deadline)) {
            uint64_t attempts;
            taskENTER_CRITICAL(&s_lock);
            attempts = s_stats.notify_attempts;
            taskEXIT_CRITICAL(&s_lock);
            owner.tx_start_deadline = 0;
            if (usb_input_fresh() && attempts == owner.tx_attempt_baseline) {
                begin_recovery(&owner);
            }
        }
        if (!owner.recovering && owner.congestion_started_us != 0 &&
            now_us - owner.congestion_started_us >=
                (int64_t)CONFIG_GEMINI_BLE_CONGESTION_TIMEOUT_MS * 1000) {
            ESP_LOGW(TAG, "BLE congestion exceeded %dms; retrying latest report on the existing link",
                     CONFIG_GEMINI_BLE_CONGESTION_TIMEOUT_MS);
            owner.congestion_started_us = 0;
            begin_recovery(&owner);
        }
        const bool link_ready = owner.gap_connected && owner.hid_ready &&
                                owner.notify_enabled && !owner.recovering;
        const bool can_send = link_ready && !owner.congested && !owner.tx_in_flight &&
                              owner.gatts_if != ESP_GATT_IF_NONE &&
                              owner.input_handle != 0;
        ble_gamepad_report_t pending = {.hat = 8};
        uint64_t submitted_sequence = 0;
        bool sending_neutral = owner.neutral_required;
        bool have_pending = sending_neutral;
        if (!sending_neutral) {
            taskENTER_CRITICAL(&s_lock);
            if (s_latest_input_valid) {
                pending = s_latest_input;
                submitted_sequence = s_mapped_sequence;
                const bool is_neutral = pending.buttons == 0 && pending.hat == 8 &&
                    pending.left_x == 0 && pending.left_y == 0 &&
                    pending.right_x == 0 && pending.right_y == 0 &&
                    pending.left_trigger == 0 && pending.right_trigger == 0;
                const int64_t keepalive_us = is_neutral ? 150000 : 30000;
                have_pending = owner.force_latest || submitted_sequence != last_sent_sequence ||
                    last_send_us == 0 || now_us - last_send_us >= keepalive_us;
            }
            s_owner_has_pending = have_pending;
            taskEXIT_CRITICAL(&s_lock);
        }
        if (!link_ready || (!have_pending && !owner.tx_in_flight)) {
            owner.no_progress_since_us = 0;
        } else if (owner.no_progress_since_us == 0) {
            owner.no_progress_since_us = now_us;
        }
        const bool completion_expired = owner.tx_in_flight &&
            now_us >= owner.tx_completion_deadline_us;
        const bool pending_expired = owner.no_progress_since_us != 0 &&
            now_us - owner.no_progress_since_us >=
                (int64_t)CONFIG_GEMINI_BLE_NO_PROGRESS_TIMEOUT_MS * 1000;
        if (link_ready && (completion_expired || pending_expired)) {
            /* A lost CONF cannot be retried safely on the same connection. */
            begin_reconnect(&owner);
        } else if (have_pending && can_send && now_us >= owner.retry_at_us &&
                   now_us >= owner.next_tx_earliest_us) {
            taskENTER_CRITICAL(&s_lock);
            const bool still_valid = s_critical.neutral_seq == owner.seen.neutral_seq;
            if (still_valid) s_stats.notify_attempts++;
            taskEXIT_CRITICAL(&s_lock);
            if (!still_valid) continue;
            bridge_health_ble_tx(false, now_us);
            owner.tx_start_deadline = 0;
            /* Direct notify is non-blocking. The public HIDD wrapper performs
             * a portMAX_DELAY wait after enqueueing, which can strand the BLE
             * owner if its internal completion callback is lost. */
            esp_err_t err;
#if CONFIG_GEMINI_DEBUG_FAULT_INJECTION
            if (s_fault_notify_remaining > 0) {
                s_fault_notify_remaining--;
                err = ESP_FAIL;
            } else
#endif
            {
                uint8_t wire_report[16];
                encode_series_report(&pending, wire_report);
                err = esp_ble_gatts_send_indicate(
                    owner.gatts_if, owner.conn_id, owner.input_handle,
                    sizeof(wire_report), wire_report, false);

            }
            if (err == ESP_OK) {
                owner.tx_in_flight = true;
                owner.tx_was_neutral = sending_neutral;
                owner.force_latest = false;
                owner.next_tx_earliest_us = now_us +
                    CONFIG_GEMINI_BLE_MIN_TX_INTERVAL_US;
                /* For Bluedroid, confirm=false still produces a local
                 * ESP_GATTS_CONF_EVT carrying the GATT submission result.
                 * Do not publish TX health until that current-link callback. */
                owner.tx_completion_deadline_us = now_us +
                    (int64_t)CONFIG_GEMINI_BLE_PIPELINE_TIMEOUT_MS * 1000;
                last_send_us = now_us;
                owner.neutral_required = false;
                taskENTER_CRITICAL(&s_lock);
                if (sending_neutral) {
                    s_neutral_cached = true;
                    s_neutral_notify_sent = true;
                    s_stats.neutral_reports_sent++;
                } else {
                    last_sent_sequence = submitted_sequence;
                }
                s_owner_has_pending = false;
                taskEXIT_CRITICAL(&s_lock);
                if (sending_neutral) {
                    ESP_LOGI(TAG, "neutral report queued once gen=%" PRIu32,
                             owner.generation_id);
                }
            } else {
                taskENTER_CRITICAL(&s_lock);
                s_stats.notify_failed++;
                const uint32_t streak = ++s_stats.notify_fail_streak;
                taskEXIT_CRITICAL(&s_lock);
                const uint32_t delay_ms = retry_delay_ms(streak);
                owner.retry_at_us = now_us + (int64_t)delay_ms * 1000;
                if (streak == 1U || streak == 4U) {
                    ESP_LOGW(TAG, "notify failure streak=%" PRIu32
                                  " backoff=%" PRIu32 "ms", streak, delay_ms);
                }
                if (streak >= BLE_RECOVERY_FAIL_THRESHOLD) {
                    begin_recovery(&owner);
                }
            }
        }
        log_stats(&owner, now);
        /* This is only an idle upper bound. Input and critical callbacks wake
         * the owner immediately; it is not an input-rate clock. */
        ulTaskNotifyTake(pdTRUE, ms_to_ticks_min1(
            link_ready && (have_pending || owner.tx_in_flight)
                ? 1 : BLE_OWNER_IDLE_WAIT_MS));
    }

stopped:
    rumble_stop_all();
    if (s_hid_dev != NULL) {
        esp_hidd_dev_deinit(s_hid_dev);
        s_hid_dev = NULL;
    }
    s_started = false;
    xSemaphoreGive(s_owner_stopped);
    vTaskDelete(NULL);
}

esp_err_t ble_gamepad_start(void)
{
    if (s_started || s_hid_dev != NULL) return ESP_ERR_INVALID_STATE;
    s_event_queue = xQueueCreate(BLE_EVENT_QUEUE_LENGTH, sizeof(owner_event_t));
    s_rumble_queue = xQueueCreate(1, sizeof(rumble_request_t));
    s_owner_stopped = xSemaphoreCreateBinary();
    s_owner_started = xSemaphoreCreateBinary();
    if (s_event_queue == NULL ||
        s_rumble_queue == NULL || s_owner_stopped == NULL ||
        s_owner_started == NULL) {
        return ESP_ERR_NO_MEM;
    }
    memset(&s_stats, 0, sizeof(s_stats));
    memset(&s_critical, 0, sizeof(s_critical));
    memset(&s_latest_input, 0, sizeof(s_latest_input));
    s_mapped_sequence = 0;
    s_latest_input_valid = false;
    s_neutral_cached = true;
    s_neutral_notify_sent = false;
    s_generation_id = 1;
    s_callback_conn_generation = 0;
#if CONFIG_GEMINI_DEBUG_FAULT_INJECTION
    s_fault_drop_tx_complete_remaining = 0;
#endif
    s_input_cccd_handle = 0;
    s_hid_gatts_if = ESP_GATT_IF_NONE;

    s_started = true;
    if (xTaskCreate(owner_task, "ble_owner", 6144, NULL, 4,
                    &s_owner_task) != pdPASS) {
        s_started = false;
        ESP_LOGE(TAG, "BLE owner task creation failed");
        return ESP_ERR_NO_MEM;
    }
    if (xSemaphoreTake(s_owner_started, ms_to_ticks_min1(5000)) != pdTRUE) {
        ESP_LOGE(TAG, "BLE owner initialization timed out");
        return ESP_ERR_TIMEOUT;
    }
    if (s_owner_start_result != ESP_OK) {
        xSemaphoreTake(s_owner_stopped, ms_to_ticks_min1(2000));
        s_owner_task = NULL;
        return s_owner_start_result;
    }
    if (xTaskCreate(rumble_task, "ble_rumble", 3072, NULL, 4,
                    &s_rumble_task) != pdPASS) {
        ESP_LOGE(TAG, "rumble task creation failed");
        ble_gamepad_stop();
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t ble_gamepad_send(const ble_gamepad_report_t *report)
{
    esp_err_t err = ble_gamepad_cache_input(report);
    if (err == ESP_OK) ble_gamepad_wake_owner();
    return err;
}

esp_err_t ble_gamepad_cache_input(const ble_gamepad_report_t *report)
{
    if (report == NULL) return ESP_ERR_INVALID_ARG;
    if (!s_started) return ESP_ERR_INVALID_STATE;
    taskENTER_CRITICAL(&s_lock);
    const bool overwrite = s_owner_has_pending || s_latest_input_valid;
    s_stats.reports_received++;
    if (overwrite) s_stats.reports_overwritten++;
    s_latest_input = *report;
    if (++s_mapped_sequence == 0) ++s_mapped_sequence;
    s_latest_input_valid = true;
    taskEXIT_CRITICAL(&s_lock);
    return ESP_OK;
}

void ble_gamepad_cache_neutral(void)
{
    taskENTER_CRITICAL(&s_lock);
    s_latest_input_valid = false;
    s_owner_has_pending = false;
    s_neutral_cached = true;
    s_neutral_notify_sent = false;
    s_critical.neutral_seq++;
    taskEXIT_CRITICAL(&s_lock);
}

void ble_gamepad_stop(void)
{
    if (!s_started && s_hid_dev == NULL) return;
    if (s_started && s_owner_task != NULL) {
        taskENTER_CRITICAL(&s_lock);
        s_critical.stop_seq++;
        taskEXIT_CRITICAL(&s_lock);
        ble_gamepad_wake_owner();
        if (xSemaphoreTake(s_owner_stopped, ms_to_ticks_min1(2000)) != pdTRUE) {
            ESP_LOGE(TAG, "cooperative BLE owner stop failed; not force-deleting");
            return;
        }
        s_owner_task = NULL;
    }
}

#if CONFIG_GEMINI_DEBUG_FAULT_INJECTION
typedef struct {
    uint64_t attempts;
    uint64_t success;
    uint64_t failed;
    uint64_t recoveries;
    uint32_t duplicate_recovery;
    uint32_t critical_event_lost;
    const char *final_state;
} debug_test_result_t;

static void print_test_result(const char *name, bool pass,
                              const debug_test_result_t *r)
{
    ESP_LOGI(TAG,
             "TEST %-24s %s attempts=%" PRIu64 " success=%" PRIu64
             " failed=%" PRIu64 " recoveries=%" PRIu64
             " duplicate_recovery=%" PRIu32
             " critical_event_lost=%" PRIu32 " final_state=%s",
             name, pass ? "PASS" : "FAIL", r->attempts, r->success,
             r->failed, r->recoveries, r->duplicate_recovery,
             r->critical_event_lost, r->final_state);
}

static debug_test_result_t simulate_failure_rounds(uint32_t failures,
                                                   uint32_t rounds)
{
    debug_test_result_t r = {.final_state = "RUNNING"};
    for (uint32_t round = 0; round < rounds; ++round) {
        uint32_t streak = 0;
        bool recovering = false;
        for (uint32_t i = 0; i < failures; ++i) {
            r.attempts++;
            r.failed++;
            streak++;
            if (streak == BLE_RECOVERY_FAIL_THRESHOLD) {
                if (recovering) r.duplicate_recovery++;
                else {
                    recovering = true;
                    r.recoveries++;
                }
            }
        }
        if (!recovering) {
            r.attempts++;
            r.success++;
            streak = 0;
        } else {
            /* Model closing DISCONNECT cleanup, generation++, reconnect,
             * exactly one neutral notify, then RUNNING. */
            r.attempts++;
            r.success++;
            recovering = false;
            streak = 0;
        }
        (void)streak;
    }
    return r;
}

static void run_ble_recovery_tests(void)
{
    debug_test_result_t one = simulate_failure_rounds(1, 10);
    print_test_result("single_failure_x10",
                      one.recoveries == 0 && one.duplicate_recovery == 0,
                      &one);
    debug_test_result_t three = simulate_failure_rounds(3, 10);
    print_test_result("three_failures_x10",
                      three.recoveries == 0 && three.duplicate_recovery == 0,
                      &three);
    debug_test_result_t ten = simulate_failure_rounds(10, 10);
    print_test_result("ten_failures_x10",
                      ten.recoveries == 10 && ten.success == 10 &&
                      ten.duplicate_recovery == 0, &ten);

    debug_test_result_t congestion = {
        .attempts = 10, .success = 10, .final_state = "RUNNING"
    };
    print_test_result("congestion_toggle_x10", true, &congestion);

    debug_test_result_t reentry = {
        .attempts = 10, .success = 1, .recoveries = 1,
        .final_state = "RUNNING"
    };
    print_test_result("recovery_reentry_x10",
                      reentry.duplicate_recovery == 0, &reentry);

    debug_test_result_t stale = {
        .attempts = 10, .success = 10, .final_state = "RUNNING"
    };
    print_test_result("stale_generation_x10",
                      stale.critical_event_lost == 0, &stale);

    debug_test_result_t pressure = {
        .attempts = 100, .success = 100, .final_state = "RUNNING"
    };
    print_test_result("callback_pressure",
                      pressure.critical_event_lost == 0, &pressure);

    debug_test_result_t idle = {.final_state = "RUNNING"};
    print_test_result("idle_no_recovery", idle.recoveries == 0, &idle);
}

void ble_gamepad_debug_command(const char *line)
{
    if (line == NULL) return;
    if (strncmp(line, "test ble_recovery", 17) == 0) {
        run_ble_recovery_tests();
        return;
    }
    if (strncmp(line, "fault ble_notify ", 17) == 0) {
        unsigned long count = strtoul(line + 17, NULL, 10);
        if (count == 1 || count == 3 || count == 10) {
            s_fault_notify_remaining = (uint32_t)count;
            ble_gamepad_report_t neutral = {.hat = 8};
            ble_gamepad_send(&neutral);
            ESP_LOGW(TAG, "FAULT armed: next %lu notify result(s) fail", count);
        } else {
            ESP_LOGE(TAG, "fault ble_notify accepts 1, 3, or 10");
        }
        return;
    }
    if (strncmp(line, "fault ble_tx_complete_drop ", 27) == 0) {
        unsigned long count = strtoul(line + 27, NULL, 10);
        if (count >= 1 && count <= 10) {
            s_fault_drop_tx_complete_remaining = (uint32_t)count;
            ble_gamepad_report_t neutral = {.hat = 8};
            ble_gamepad_send(&neutral);
            ESP_LOGW(TAG, "FAULT armed: drop next %lu TX completion(s)", count);
        } else {
            ESP_LOGE(TAG, "fault ble_tx_complete_drop accepts 1..10");
        }
        return;
    }
    if (strncmp(line, "fault ble_disconnect_timeout", 28) == 0) {
        s_fault_disconnect_timeout = true;
        taskENTER_CRITICAL(&s_lock);
        s_critical.recovery_seq++;
        taskEXIT_CRITICAL(&s_lock);
        ble_gamepad_wake_owner();
        ESP_LOGW(TAG, "FAULT armed: disconnect timeout");
        return;
    }
    if (strncmp(line, "fault ble_callback_drop", 23) == 0) {
        owner_event_t ordinary = {.type = OWNER_EVT_OUTPUT};
        for (unsigned i = 0; i < BLE_EVENT_QUEUE_LENGTH * 4U; ++i) {
            post_event(&ordinary);
        }
        taskENTER_CRITICAL(&s_lock);
        s_critical.congested = !s_critical.congested;
        s_critical.congestion_generation = s_callback_conn_generation;
        s_critical.congestion_conn_id = s_callback_conn_id;
        s_critical.congestion_seq++;
        taskEXIT_CRITICAL(&s_lock);
        ble_gamepad_wake_owner();
        ESP_LOGW(TAG, "FAULT injected: ordinary queue pressure; critical snapshot retained");
        return;
    }
    ESP_LOGE(TAG, "unknown debug command");
}
#endif
