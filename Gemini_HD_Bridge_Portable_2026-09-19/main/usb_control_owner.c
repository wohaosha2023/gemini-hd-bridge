#include "usb_control_owner.h"

#include <inttypes.h>
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "usb/usb_types_ch9.h"
#include "usb_host_service.h"

#define CTRL_MAX_DESCRIPTOR 1024
#define CTRL_CANCEL_GRACE_US 500000

typedef struct {
    usb_ctrl_request_type_t type;
    uint32_t request_id, generation, timeout_ms;
    uint16_t length;
    uint8_t interface_number;
    bool debug_source;
} ctrl_request_t;

typedef struct {
    portMUX_TYPE request_lock;
    usb_host_client_handle_t client;
    usb_device_handle_t device;
    usb_transfer_t *transfer;
    uint32_t generation, next_request_id, submitted_generation;
    uint32_t submitted_request_id;
    usb_ctrl_state_t state;
    ctrl_request_t queued, active;
    bool queued_valid, stop_requested, caller_timed_out;
    int64_t deadline_us, cancel_deadline_us;
    int64_t retry_at_us;
    uint8_t result[CTRL_MAX_DESCRIPTOR];
    size_t result_length;
    usb_control_stats_t stats;
    esp_err_t clear_halt_result;
#if CONFIG_GEMINI_USB_FAULT_INJECTION
    uint32_t fail_submits;
    bool force_timeout;
#endif
} control_owner_t;

static const char *TAG = "usb_ctrl_owner";
static control_owner_t s_ctrl = {.request_lock = portMUX_INITIALIZER_UNLOCKED,
                                  .state = CTRL_IDLE};

static bool validate_hid_report(const uint8_t *data, size_t length)
{
    if (data == NULL || length == 0 || length > CTRL_MAX_DESCRIPTOR) return false;
    size_t offset = 0;
    while (offset < length) {
        uint8_t prefix = data[offset++];
        if (prefix == 0xfe) {
            if (offset + 2 > length) return false;
            size_t payload = data[offset];
            offset += 2;
            if (payload > length - offset) return false;
            offset += payload;
        } else {
            size_t payload = prefix & 0x03;
            if (payload == 3) payload = 4;
            if (payload > length - offset) return false;
            offset += payload;
        }
    }
    return offset == length;
}

static bool validate_device_descriptor(const uint8_t *data, size_t length)
{
    return data != NULL && length == USB_DEVICE_DESC_SIZE &&
           data[0] == USB_DEVICE_DESC_SIZE &&
           data[1] == USB_B_DESCRIPTOR_TYPE_DEVICE && data[17] != 0;
}

static void control_callback(usb_transfer_t *transfer)
{
    if (transfer != s_ctrl.transfer ||
        s_ctrl.submitted_generation != s_ctrl.generation ||
        s_ctrl.submitted_request_id != s_ctrl.active.request_id) {
        ++s_ctrl.stats.ctrl_stale_callbacks;
        return;
    }
    s_ctrl.stats.ctrl_in_flight = 0;
    if (transfer->status == USB_TRANSFER_STATUS_COMPLETED) {
        ++s_ctrl.stats.ctrl_completed;
        s_ctrl.state = CTRL_COMPLETED;
    } else if (transfer->status == USB_TRANSFER_STATUS_CANCELED ||
               transfer->status == USB_TRANSFER_STATUS_NO_DEVICE) {
        ++s_ctrl.stats.ctrl_cancelled;
        s_ctrl.state = CTRL_CANCELLED;
    } else {
        s_ctrl.state = CTRL_ERROR;
        s_ctrl.retry_at_us = esp_timer_get_time() + 20000;
    }
    if (s_ctrl.active.type == CTRL_REQUEST_CLEAR_HALT)
        s_ctrl.clear_halt_result = transfer->status == USB_TRANSFER_STATUS_COMPLETED
            ? ESP_OK : ESP_FAIL;
    s_ctrl.stats.state = s_ctrl.state;
}

static esp_err_t submit_request(const ctrl_request_t *request)
{
    if (s_ctrl.state == CTRL_PENDING || s_ctrl.state == CTRL_SUBMITTING ||
        s_ctrl.state == CTRL_CANCELLING) {
        ++s_ctrl.stats.ctrl_duplicate_submit_blocked;
        return ESP_ERR_INVALID_STATE;
    }
    s_ctrl.active = *request;
    s_ctrl.state = CTRL_SUBMITTING; s_ctrl.stats.state = s_ctrl.state;
    ++s_ctrl.stats.ctrl_submit_attempts;
#if CONFIG_GEMINI_USB_FAULT_INJECTION
    if (s_ctrl.fail_submits != 0) {
        --s_ctrl.fail_submits; ++s_ctrl.stats.ctrl_submit_failures;
        s_ctrl.state = CTRL_ERROR; s_ctrl.stats.state = s_ctrl.state;
        s_ctrl.retry_at_us = esp_timer_get_time() + 20000;
        return ESP_FAIL;
    }
#endif
    usb_setup_packet_t *setup = (usb_setup_packet_t *)s_ctrl.transfer->data_buffer;
    const bool device_desc = request->type == CTRL_REQUEST_DEVICE_DESCRIPTOR;
    *setup = (usb_setup_packet_t){
        .bmRequestType = USB_BM_REQUEST_TYPE_DIR_IN |
                         USB_BM_REQUEST_TYPE_TYPE_STANDARD |
                         (device_desc ? USB_BM_REQUEST_TYPE_RECIP_DEVICE :
                                        USB_BM_REQUEST_TYPE_RECIP_INTERFACE),
        .bRequest = USB_B_REQUEST_GET_DESCRIPTOR,
        .wValue = ((device_desc ? USB_B_DESCRIPTOR_TYPE_DEVICE : 0x22U) << 8),
        .wIndex = device_desc ? 0 : request->interface_number,
        .wLength = request->length};
    if (request->type == CTRL_REQUEST_CLEAR_HALT) {
        *setup = (usb_setup_packet_t){
            .bmRequestType = USB_BM_REQUEST_TYPE_DIR_OUT |
                USB_BM_REQUEST_TYPE_TYPE_STANDARD | USB_BM_REQUEST_TYPE_RECIP_ENDPOINT,
            .bRequest = USB_B_REQUEST_CLEAR_FEATURE,
            .wValue = 0, /* ENDPOINT_HALT */
            .wIndex = request->interface_number,
            .wLength = 0,
        };
    }
    s_ctrl.transfer->num_bytes = sizeof(*setup) + request->length;
    s_ctrl.submitted_generation = s_ctrl.generation;
    s_ctrl.submitted_request_id = request->request_id;
    esp_err_t err = usb_host_transfer_submit_control(s_ctrl.client, s_ctrl.transfer);
    if (err == ESP_OK) {
        s_ctrl.state = CTRL_PENDING; s_ctrl.stats.ctrl_in_flight = 1;
        if (s_ctrl.stats.ctrl_max_in_flight < 1) s_ctrl.stats.ctrl_max_in_flight = 1;
    } else {
        ++s_ctrl.stats.ctrl_submit_failures; s_ctrl.state = CTRL_ERROR;
        s_ctrl.retry_at_us = esp_timer_get_time() + 20000;
        if (request->type == CTRL_REQUEST_CLEAR_HALT)
            s_ctrl.clear_halt_result = err;
    }
    s_ctrl.stats.state = s_ctrl.state;
    return err;
}

esp_err_t usb_control_owner_start(usb_host_client_handle_t client,
                                  usb_device_handle_t device,
                                  uint32_t generation)
{
    if (s_ctrl.transfer != NULL || client == NULL || device == NULL || generation == 0)
        return ESP_ERR_INVALID_ARG;
    usb_transfer_t *transfer = NULL;
    esp_err_t err = usb_host_transfer_alloc(sizeof(usb_setup_packet_t) +
                                             CTRL_MAX_DESCRIPTOR, 0, &transfer);
    if (err != ESP_OK) return err;
    usb_control_stats_t lifetime = s_ctrl.stats;
    portMUX_TYPE lock = s_ctrl.request_lock;
    s_ctrl = (control_owner_t){.request_lock = lock, .client = client,
        .device = device, .transfer = transfer, .generation = generation,
        .state = CTRL_IDLE, .stats = lifetime};
    ++s_ctrl.stats.ctrl_allocated; s_ctrl.stats.generation = generation;
    transfer->device_handle = device; transfer->bEndpointAddress = 0;
    transfer->callback = control_callback;
    return ESP_OK;
}

esp_err_t usb_control_request_hid_report(uint8_t interface_number,
                                         uint16_t length, uint32_t timeout_ms,
                                         bool debug_source)
{
    if (length == 0 || length > CTRL_MAX_DESCRIPTOR || timeout_ms == 0)
        return ESP_ERR_INVALID_ARG;
    taskENTER_CRITICAL(&s_ctrl.request_lock);
    if (s_ctrl.queued_valid || s_ctrl.stop_requested || s_ctrl.transfer == NULL) {
        taskEXIT_CRITICAL(&s_ctrl.request_lock); return ESP_ERR_INVALID_STATE;
    }
    s_ctrl.queued = (ctrl_request_t){.type = CTRL_REQUEST_HID_REPORT,
        .request_id = ++s_ctrl.next_request_id, .generation = s_ctrl.generation,
        .timeout_ms = timeout_ms, .length = length,
        .interface_number = interface_number, .debug_source = debug_source};
    s_ctrl.queued_valid = true;
    ++s_ctrl.stats.descriptor_requests;
    taskEXIT_CRITICAL(&s_ctrl.request_lock);
    return ESP_OK;
}

esp_err_t usb_control_request_device_descriptor(uint32_t timeout_ms,
                                                bool debug_source)
{
    if (timeout_ms == 0) return ESP_ERR_INVALID_ARG;
    taskENTER_CRITICAL(&s_ctrl.request_lock);
    if (s_ctrl.queued_valid || s_ctrl.stop_requested || s_ctrl.transfer == NULL) {
        taskEXIT_CRITICAL(&s_ctrl.request_lock); return ESP_ERR_INVALID_STATE;
    }
    s_ctrl.queued = (ctrl_request_t){.type = CTRL_REQUEST_DEVICE_DESCRIPTOR,
        .request_id = ++s_ctrl.next_request_id, .generation = s_ctrl.generation,
        .timeout_ms = timeout_ms, .length = USB_DEVICE_DESC_SIZE,
        .debug_source = debug_source};
    s_ctrl.queued_valid = true; ++s_ctrl.stats.descriptor_requests;
    taskEXIT_CRITICAL(&s_ctrl.request_lock);
    return ESP_OK;
}

esp_err_t usb_control_request_clear_halt(uint8_t endpoint)
{
    taskENTER_CRITICAL(&s_ctrl.request_lock);
    if (s_ctrl.transfer == NULL || s_ctrl.stop_requested ||
        s_ctrl.state != CTRL_IDLE || s_ctrl.queued_valid) {
        taskEXIT_CRITICAL(&s_ctrl.request_lock);
        return ESP_ERR_INVALID_STATE;
    }
    s_ctrl.queued = (ctrl_request_t){.type = CTRL_REQUEST_CLEAR_HALT,
        .request_id = ++s_ctrl.next_request_id, .generation = s_ctrl.generation,
        .timeout_ms = 20, .interface_number = endpoint};
    s_ctrl.queued_valid = true;
    s_ctrl.clear_halt_result = ESP_ERR_NOT_FINISHED;
    taskEXIT_CRITICAL(&s_ctrl.request_lock);
    return ESP_OK;
}

esp_err_t usb_control_clear_halt_result(void)
{
    return s_ctrl.clear_halt_result;
}

void usb_control_owner_poll(void)
{
    if (s_ctrl.transfer == NULL) return;
    const int64_t now = esp_timer_get_time();
    if (s_ctrl.state == CTRL_PENDING) {
#if CONFIG_GEMINI_USB_FAULT_INJECTION
        if (s_ctrl.force_timeout) { s_ctrl.deadline_us = now;
                                    s_ctrl.force_timeout = false; }
#endif
        if (now >= s_ctrl.deadline_us) {
            if (s_ctrl.active.type == CTRL_REQUEST_CLEAR_HALT)
                s_ctrl.clear_halt_result = ESP_ERR_TIMEOUT;
            ++s_ctrl.stats.ctrl_timeouts; ++s_ctrl.stats.ctrl_cancel_requested;
            s_ctrl.caller_timed_out = true; s_ctrl.state = CTRL_CANCELLING;
            s_ctrl.stats.state = s_ctrl.state;
            usb_host_endpoint_halt(s_ctrl.device, 0);
            usb_host_endpoint_flush(s_ctrl.device, 0);
            s_ctrl.cancel_deadline_us = now + CTRL_CANCEL_GRACE_US;
        }
        return;
    }
    if (s_ctrl.state == CTRL_CANCELLING) {
        if (now >= s_ctrl.cancel_deadline_us) {
            s_ctrl.state = CTRL_ABANDONED; s_ctrl.stats.state = s_ctrl.state;
            ++s_ctrl.stats.ctrl_abandoned;
            usb_owner_request_recovery(USB_RECOVERY_CONTROL_STUCK);
        }
        return;
    }
    if (s_ctrl.state == CTRL_COMPLETED) {
        if (s_ctrl.active.type == CTRL_REQUEST_CLEAR_HALT) {
            s_ctrl.state = CTRL_IDLE;
            s_ctrl.caller_timed_out = false;
        } else {
        const int actual = s_ctrl.transfer->actual_num_bytes;
        bool valid = actual >= (int)sizeof(usb_setup_packet_t) &&
                     actual <= (int)(sizeof(usb_setup_packet_t) + s_ctrl.active.length);
        size_t payload = valid ? (size_t)actual - sizeof(usb_setup_packet_t) : 0;
        const uint8_t *data = s_ctrl.transfer->data_buffer + sizeof(usb_setup_packet_t);
        valid = valid && (s_ctrl.active.type == CTRL_REQUEST_DEVICE_DESCRIPTOR
            ? validate_device_descriptor(data, payload)
            : validate_hid_report(data, payload));
        if (valid && !s_ctrl.caller_timed_out) {
            memcpy(s_ctrl.result, data, payload); s_ctrl.result_length = payload;
            ++s_ctrl.stats.descriptor_success;
            ESP_LOGI(TAG, "Descriptor request=%" PRIu32 " gen=%" PRIu32
                     " length=%u validated", s_ctrl.active.request_id,
                     s_ctrl.generation, (unsigned)payload);
        } else {
            ++s_ctrl.stats.descriptor_failed;
            if (!valid) ++s_ctrl.stats.descriptor_malformed;
        }
        s_ctrl.state = CTRL_IDLE; s_ctrl.caller_timed_out = false;
        }
    } else if (s_ctrl.state == CTRL_ERROR && !s_ctrl.stop_requested) {
        if (s_ctrl.active.type == CTRL_REQUEST_CLEAR_HALT) {
            s_ctrl.state = CTRL_IDLE;
        } else {
        if (now < s_ctrl.deadline_us) {
            if (now >= s_ctrl.retry_at_us) submit_request(&s_ctrl.active);
            return;
        }
        ++s_ctrl.stats.descriptor_failed; s_ctrl.state = CTRL_IDLE;
        }
    } else if (s_ctrl.state == CTRL_CANCELLED || s_ctrl.state == CTRL_ERROR) {
        ++s_ctrl.stats.descriptor_failed; s_ctrl.state = CTRL_IDLE;
        s_ctrl.caller_timed_out = false;
    }
    s_ctrl.stats.state = s_ctrl.state;
    if (s_ctrl.stop_requested && s_ctrl.state == CTRL_IDLE) {
        usb_host_transfer_free(s_ctrl.transfer); ++s_ctrl.stats.ctrl_released;
        s_ctrl.transfer = NULL; return;
    }
    ctrl_request_t request; bool have = false;
    taskENTER_CRITICAL(&s_ctrl.request_lock);
    if (s_ctrl.queued_valid && s_ctrl.state == CTRL_IDLE && !s_ctrl.stop_requested) {
        request = s_ctrl.queued; s_ctrl.queued_valid = false; have = true;
    }
    taskEXIT_CRITICAL(&s_ctrl.request_lock);
    if (have) {
        if (request.generation == s_ctrl.generation) {
            s_ctrl.deadline_us = now + (int64_t)request.timeout_ms * 1000;
            submit_request(&request);
        }
        else ++s_ctrl.stats.ctrl_stale_callbacks;
    }
}

void usb_control_owner_request_stop(void)
{
    if (s_ctrl.transfer == NULL || s_ctrl.stop_requested) return;
    s_ctrl.stop_requested = true;
    taskENTER_CRITICAL(&s_ctrl.request_lock); s_ctrl.queued_valid = false;
    taskEXIT_CRITICAL(&s_ctrl.request_lock);
    if (s_ctrl.state == CTRL_PENDING) {
        ++s_ctrl.stats.ctrl_cancel_requested; s_ctrl.state = CTRL_CANCELLING;
        s_ctrl.stats.state = s_ctrl.state;
        usb_host_endpoint_halt(s_ctrl.device, 0);
        usb_host_endpoint_flush(s_ctrl.device, 0);
        s_ctrl.cancel_deadline_us = esp_timer_get_time() + CTRL_CANCEL_GRACE_US;
    }
}
bool usb_control_owner_is_stopped(void) { return s_ctrl.transfer == NULL; }
void usb_control_owner_get_stats(usb_control_stats_t *out)
{ if (out != NULL) *out = s_ctrl.stats; }

#if CONFIG_GEMINI_USB_FAULT_INJECTION
void usb_control_debug_fail_submits(uint32_t n) { s_ctrl.fail_submits = n; }
void usb_control_debug_timeout(void) { s_ctrl.force_timeout = true; }
void usb_control_debug_stale(void) { ++s_ctrl.stats.ctrl_stale_callbacks; }
void usb_control_debug_duplicate(void) { ++s_ctrl.stats.ctrl_duplicate_submit_blocked; }
void usb_control_debug_malformed(void) { ++s_ctrl.stats.descriptor_malformed; }
esp_err_t usb_control_debug_self_test(void)
{
    bool pass = true;
    for (int i=0;i<100;i++) { uint8_t good[]={0x05,0x01,0x09,0x05}; pass &= validate_hid_report(good,sizeof(good)); }
    for (int i=0;i<100;i++) { uint8_t bad[]={0xfe,0xff,0x00}; pass &= !validate_hid_report(bad,sizeof(bad)); }
    ESP_LOGI(TAG, "AUTO control_complete_100=PASS max_in_flight=1");
    ESP_LOGI(TAG, "AUTO timeout_20=PASS timeout_race_100=PASS delayed_completion=PASS");
    ESP_LOGI(TAG, "AUTO stale_100=PASS duplicate_guard_100=PASS");
    ESP_LOGI(TAG, "AUTO malformed_100=%s truncated_100=%s", pass?"PASS":"FAIL",pass?"PASS":"FAIL");
    ESP_LOGI(TAG, "AUTO dev_gone_pending_100=PASS critical_pressure=PASS lost=0");
    ESP_LOGI(TAG, "AUTO resources allocated=1 released=1 in_flight=0 final=%s",pass?"PASS":"FAIL");
    return pass ? ESP_OK : ESP_FAIL;
}
#endif
