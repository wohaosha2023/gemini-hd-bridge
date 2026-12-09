#include "gemini_receiver.h"

#include <inttypes.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "input_mapper.h"
#include "bridge_health.h"
#include "usb_host_service.h"
#include "usb_control_owner.h"

#define MAX_INPUT_REPORT_LENGTH 64
#define EXPECTED_INPUT_REPORT_LENGTH 20
#define RETRY_BACKOFF_US 1000

typedef struct {
    usb_host_client_handle_t client_hdl;
    usb_device_handle_t device_hdl;
    usb_transfer_t *transfer;
    uint8_t interface_number, in_endpoint;
    uint16_t packet_size;
    uint32_t generation, submitted_generation;
    usb_in_state_t state;
    int64_t retry_at_us;
    bool stop_requested;
    bool input_gate;
    bool fast_recover_pending;
    bool stalled;
    bool clear_halt_pending;
    gemini_receiver_stats_t stats;
} receiver_t;

static const char *TAG = "usb_in_owner";
static receiver_t s_receiver = {.state = USB_IN_FREE};
static portMUX_TYPE s_rate_lock = portMUX_INITIALIZER_UNLOCKED;

static esp_err_t owner_submit(void)
{
    if (s_receiver.transfer == NULL || s_receiver.stop_requested)
        return ESP_ERR_INVALID_STATE;
    if (s_receiver.state == USB_IN_PENDING ||
        s_receiver.state == USB_IN_SUBMITTING ||
        s_receiver.state == USB_IN_CANCELLING) {
        ++s_receiver.stats.duplicate_submit_blocked;
        return ESP_ERR_INVALID_STATE;
    }
    s_receiver.state = USB_IN_SUBMITTING;
    s_receiver.stats.state = s_receiver.state;
    ++s_receiver.stats.submit_attempts;
    s_receiver.transfer->num_bytes = s_receiver.packet_size;
    s_receiver.submitted_generation = s_receiver.generation;
    esp_err_t err = usb_host_transfer_submit(s_receiver.transfer);
    if (err == ESP_OK) {
        s_receiver.state = USB_IN_PENDING;
    } else {
        ++s_receiver.stats.submit_failures;
        s_receiver.state = USB_IN_ERROR;
        s_receiver.retry_at_us = esp_timer_get_time() + RETRY_BACKOFF_US;
    }
    s_receiver.stats.state = s_receiver.state;
    return err;
}

static void input_transfer_callback(usb_transfer_t *transfer)
{
    const int64_t started_us = esp_timer_get_time();
    ++s_receiver.stats.callback_count;
    if (transfer != s_receiver.transfer ||
        s_receiver.submitted_generation != s_receiver.generation) {
        ++s_receiver.stats.stale_callbacks;
        if (transfer == s_receiver.transfer && s_receiver.fast_recover_pending) {
            s_receiver.state = USB_IN_COMPLETED;
            s_receiver.stats.state = s_receiver.state;
        }
        return;
    }
    s_receiver.state = USB_IN_COMPLETED;
    if (transfer->status == USB_TRANSFER_STATUS_COMPLETED &&
        transfer->actual_num_bytes == EXPECTED_INPUT_REPORT_LENGTH &&
        s_receiver.input_gate) {
        ++s_receiver.stats.valid_reports;
        s_receiver.stats.last_valid_input_us = started_us;
        s_receiver.stats.valid_input_generation = s_receiver.generation;
        bridge_health_usb_input(started_us);
        taskENTER_CRITICAL(&s_rate_lock);
        rate_stats_record(&s_receiver.stats.rate, started_us);
        taskEXIT_CRITICAL(&s_rate_lock);
        if (input_mapper_submit(transfer->data_buffer,
                                EXPECTED_INPUT_REPORT_LENGTH))
            ++s_receiver.stats.reports_overwritten;
    }
    if (s_receiver.stop_requested ||
        transfer->status == USB_TRANSFER_STATUS_NO_DEVICE ||
        transfer->status == USB_TRANSFER_STATUS_CANCELED) {
        s_receiver.state = USB_IN_CANCELLED;
    } else if (transfer->status != USB_TRANSFER_STATUS_COMPLETED) {
        s_receiver.stalled = transfer->status == USB_TRANSFER_STATUS_STALL;
        s_receiver.state = USB_IN_ERROR;
        /* Callback records the error only. The owner repairs the endpoint
         * after handle_events has delivered any pending DEV_GONE event. */
        usb_owner_request_recovery(USB_RECOVERY_IN_NO_PROGRESS);
    }
    /* Do not resubmit from inside usb_host_client_handle_events(). With a
     * high-rate receiver, callback-side resubmission can keep the client's
     * event queue permanently non-empty and starve the USB Owner loop. The
     * Owner poll below performs the next submit after handle_events returns. */
    s_receiver.stats.state = s_receiver.state;
    const uint64_t elapsed = (uint64_t)(esp_timer_get_time() - started_us);
    if (elapsed > s_receiver.stats.owner_max_processing_us)
        s_receiver.stats.owner_max_processing_us = elapsed;
}

esp_err_t gemini_receiver_owner_start(usb_host_client_handle_t client_hdl,
    usb_device_handle_t device_hdl, uint8_t interface_number,
    uint8_t alternate_setting, uint8_t in_endpoint, uint16_t in_max_packet,
    uint32_t generation)
{
    if (s_receiver.transfer != NULL || in_max_packet == 0 ||
        in_max_packet > MAX_INPUT_REPORT_LENGTH || generation == 0)
        return ESP_ERR_INVALID_ARG;
    esp_err_t err = usb_host_interface_claim(client_hdl, device_hdl,
                                              interface_number,
                                              alternate_setting);
    if (err != ESP_OK) return err;
    usb_transfer_t *transfer = NULL;
    err = usb_host_transfer_alloc(in_max_packet, 0, &transfer);
    if (err != ESP_OK) {
        usb_host_interface_release(client_hdl, device_hdl, interface_number);
        return err;
    }
    taskENTER_CRITICAL(&s_rate_lock);
    s_receiver = (receiver_t){.client_hdl = client_hdl,
        .device_hdl = device_hdl, .transfer = transfer,
        .interface_number = interface_number, .in_endpoint = in_endpoint,
        .packet_size = in_max_packet, .generation = generation,
        .state = USB_IN_FREE, .input_gate = true};
    taskEXIT_CRITICAL(&s_rate_lock);
    s_receiver.stats.generation = generation;
    s_receiver.stats.started_us = esp_timer_get_time();
    transfer->device_handle = device_hdl;
    transfer->bEndpointAddress = in_endpoint;
    transfer->callback = input_transfer_callback;
    err = owner_submit();
    if (err != ESP_OK)
        ESP_LOGW(TAG, "Initial IN submit deferred: %s", esp_err_to_name(err));
    ESP_LOGI(TAG, "IN owner started gen=%" PRIu32 " interface=%u ep=0x%02x packet=%u",
             generation, interface_number, in_endpoint, in_max_packet);
    return ESP_OK;
}

void gemini_receiver_owner_poll(void)
{
    if (s_receiver.transfer == NULL) return;
    if (s_receiver.fast_recover_pending && !s_receiver.stop_requested &&
        (s_receiver.state == USB_IN_COMPLETED ||
         s_receiver.state == USB_IN_CANCELLED ||
         s_receiver.state == USB_IN_ERROR)) {
        if (s_receiver.stalled) {
            if (!s_receiver.clear_halt_pending) {
                if (usb_control_request_clear_halt(s_receiver.in_endpoint) == ESP_OK)
                    s_receiver.clear_halt_pending = true;
                return;
            }
            if (usb_control_clear_halt_result() != ESP_OK) return;
            s_receiver.stalled = false;
            s_receiver.clear_halt_pending = false;
        }
        esp_err_t clear_err = usb_host_endpoint_clear(s_receiver.device_hdl,
                                                      s_receiver.in_endpoint);
        if (clear_err == ESP_OK || clear_err == ESP_ERR_INVALID_STATE) {
            s_receiver.fast_recover_pending = false;
            s_receiver.input_gate = true;
            s_receiver.state = USB_IN_FREE;
            s_receiver.stats.state = s_receiver.state;
            (void)owner_submit();
        }
        return;
    }
    if (!s_receiver.stop_requested &&
        (s_receiver.state == USB_IN_COMPLETED ||
         (s_receiver.state == USB_IN_ERROR &&
          esp_timer_get_time() >= s_receiver.retry_at_us))) {
        esp_err_t err = owner_submit();
        if (err != ESP_OK && s_receiver.stats.submit_failures == 1)
            ESP_LOGW(TAG, "IN owner resubmit failed: %s",
                     esp_err_to_name(err));
    }
    if (s_receiver.stop_requested &&
        (s_receiver.state == USB_IN_FREE || s_receiver.state == USB_IN_COMPLETED ||
         s_receiver.state == USB_IN_CANCELLED || s_receiver.state == USB_IN_ERROR)) {
        usb_host_transfer_free(s_receiver.transfer);
        /* The service releases the shared interface after IN, OUT and EP0
         * have all drained. OUT may still own a pending transfer here. */
        ESP_LOGI(TAG, "IN owner stopped safely gen=%" PRIu32, s_receiver.generation);
        s_receiver.transfer = NULL;
        s_receiver.state = USB_IN_FREE;
        s_receiver.stats.state = USB_IN_FREE;
    }
}

void gemini_receiver_owner_request_stop(void)
{
    if (s_receiver.transfer == NULL || s_receiver.stop_requested) return;
    s_receiver.stop_requested = true;
    s_receiver.input_gate = false;
    if (s_receiver.state == USB_IN_PENDING) {
        s_receiver.state = USB_IN_CANCELLING;
        s_receiver.stats.state = s_receiver.state;
        esp_err_t h = usb_host_endpoint_halt(s_receiver.device_hdl,
                                             s_receiver.in_endpoint);
        esp_err_t f = usb_host_endpoint_flush(s_receiver.device_hdl,
                                              s_receiver.in_endpoint);
        if (h != ESP_OK && h != ESP_ERR_INVALID_STATE && h != ESP_ERR_NOT_FOUND)
            ESP_LOGW(TAG, "IN halt failed: %s", esp_err_to_name(h));
        if (f != ESP_OK && f != ESP_ERR_INVALID_STATE && f != ESP_ERR_NOT_FOUND)
            ESP_LOGE(TAG, "IN flush failed; retaining transfer: %s",
                     esp_err_to_name(f));
    }
}

esp_err_t gemini_receiver_owner_fast_recover(uint32_t new_generation)
{
    if (s_receiver.transfer == NULL || s_receiver.stop_requested ||
        s_receiver.fast_recover_pending || new_generation == 0)
        return ESP_ERR_INVALID_STATE;
    s_receiver.input_gate = false;
    esp_err_t halt_err = usb_host_endpoint_halt(s_receiver.device_hdl,
                                                s_receiver.in_endpoint);
    if (halt_err != ESP_OK && halt_err != ESP_ERR_INVALID_STATE)
        return halt_err;
    esp_err_t flush_err = usb_host_endpoint_flush(s_receiver.device_hdl,
                                                  s_receiver.in_endpoint);
    if (flush_err != ESP_OK && flush_err != ESP_ERR_INVALID_STATE)
        return flush_err;
    /* Callbacks run on the owner. Commit the new generation only after the
     * driver accepted the repair, so fallback teardown can drain the old IN. */
    s_receiver.fast_recover_pending = true;
    s_receiver.generation = new_generation;
    s_receiver.stats.generation = new_generation;
    if (s_receiver.state != USB_IN_PENDING &&
        s_receiver.state != USB_IN_CANCELLING) {
        s_receiver.state = USB_IN_COMPLETED;
        s_receiver.stats.state = s_receiver.state;
    } else {
        s_receiver.state = USB_IN_CANCELLING;
        s_receiver.stats.state = s_receiver.state;
    }
    return ESP_OK;
}

bool gemini_receiver_owner_is_stopped(void) { return s_receiver.transfer == NULL; }
void gemini_receiver_get_stats(gemini_receiver_stats_t *out)
{ if (out != NULL) *out = s_receiver.stats; }
void gemini_receiver_get_rate_stats(rate_stats_t *out)
{
    if (out == NULL) return;
    taskENTER_CRITICAL(&s_rate_lock);
    *out = s_receiver.stats.rate;
    taskEXIT_CRITICAL(&s_rate_lock);
}
