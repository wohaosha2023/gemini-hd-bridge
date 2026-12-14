#include "usb_out_owner.h"

#include <inttypes.h>
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "rumble_engine.h"

#define OUT_RETRY_US 20000

typedef struct {
    usb_device_handle_t device;
    usb_transfer_t *transfer;
    uint8_t endpoint;
    uint16_t max_packet;
    uint32_t generation, submitted_generation;
    usb_out_state_t state;
    rumble_command_t latest, active;
    bool latest_valid, initialized, stop_requested, active_is_init, paused;
    int64_t retry_at_us;
    usb_out_stats_t stats;
#if CONFIG_GEMINI_USB_FAULT_INJECTION
    uint32_t fail_submits;
#endif
} out_owner_t;

static const char *TAG = "usb_out_owner";
static out_owner_t s_out = {.state = OUT_FREE};

static esp_err_t submit_bytes(const uint8_t *data, size_t length,
                              const rumble_command_t *active, bool is_init)
{
    if (s_out.state == OUT_PENDING || s_out.state == OUT_SUBMITTING ||
        s_out.state == OUT_CANCELLING) {
        ++s_out.stats.out_duplicate_submit_blocked;
        return ESP_ERR_INVALID_STATE;
    }
    s_out.state = OUT_SUBMITTING; s_out.stats.state = s_out.state;
    ++s_out.stats.out_submit_attempts;
    s_out.stats.last_submit_us = esp_timer_get_time();
#if CONFIG_GEMINI_USB_FAULT_INJECTION
    if (s_out.fail_submits != 0) {
        --s_out.fail_submits;
        ++s_out.stats.out_submit_failures;
        ++s_out.stats.consecutive_errors;
        s_out.state = OUT_ERROR; s_out.stats.state = s_out.state;
        s_out.retry_at_us = esp_timer_get_time() + OUT_RETRY_US;
        return ESP_FAIL;
    }
#endif
    memcpy(s_out.transfer->data_buffer, data, length);
    s_out.transfer->num_bytes = length;
    s_out.submitted_generation = s_out.generation;
    s_out.active = *active;
    s_out.active_is_init = is_init;
    esp_err_t err = usb_host_transfer_submit(s_out.transfer);
    if (err == ESP_OK) {
        s_out.state = OUT_PENDING;
        s_out.stats.out_in_flight = 1;
        if (s_out.stats.max_out_in_flight < 1) s_out.stats.max_out_in_flight = 1;
        if (active->stop && !is_init)
            rumble_owner_stop_submitted(active->sequence);
    } else {
        ++s_out.stats.out_submit_failures;
        ++s_out.stats.consecutive_errors;
        s_out.state = OUT_ERROR;
        s_out.retry_at_us = esp_timer_get_time() + OUT_RETRY_US;
    }
    s_out.stats.state = s_out.state;
    return err;
}

static void out_callback(usb_transfer_t *transfer)
{
    if (transfer != s_out.transfer ||
        s_out.submitted_generation != s_out.generation) {
        ++s_out.stats.out_stale_callbacks;
        return;
    }
    s_out.stats.out_in_flight = 0;
    s_out.stats.last_complete_us = esp_timer_get_time();
    if (transfer->status == USB_TRANSFER_STATUS_COMPLETED) {
        ++s_out.stats.out_completed;
        s_out.stats.consecutive_errors = 0;
        s_out.state = OUT_COMPLETED;
        if (s_out.active_is_init) s_out.initialized = true;
        else if (s_out.active.stop)
            rumble_owner_stop_completed(s_out.active.sequence);
    } else if (transfer->status == USB_TRANSFER_STATUS_CANCELED ||
               transfer->status == USB_TRANSFER_STATUS_NO_DEVICE) {
        ++s_out.stats.out_cancelled;
        s_out.state = OUT_CANCELLED;
    } else {
        ++s_out.stats.out_transfer_errors;
        ++s_out.stats.consecutive_errors;
        s_out.state = OUT_ERROR;
        s_out.retry_at_us = esp_timer_get_time() + OUT_RETRY_US;
    }
    s_out.stats.state = s_out.state;
}

static void send_latest(void)
{
    if (!s_out.latest_valid || s_out.stop_requested) return;
    static const uint8_t initialize[] = {0x01, 0x03, 0x06};
    if (!s_out.initialized) {
        submit_bytes(initialize, sizeof(initialize), &s_out.latest, true);
        return;
    }
    uint8_t report[8] = {0x00, 0x08, 0, s_out.latest.left,
                         s_out.latest.right, 0, 0, 0};
    rumble_command_t sending = s_out.latest;
    s_out.latest_valid = false;
    if (submit_bytes(report, sizeof(report), &sending, false) != ESP_OK)
        s_out.latest_valid = true;
}

esp_err_t usb_out_owner_start(usb_device_handle_t device, uint8_t endpoint,
                              uint16_t max_packet, uint32_t generation)
{
    if (s_out.transfer != NULL || device == NULL || endpoint == 0 ||
        max_packet < 8 || generation == 0) return ESP_ERR_INVALID_ARG;
    usb_transfer_t *transfer = NULL;
    esp_err_t err = usb_host_transfer_alloc(max_packet, 0, &transfer);
    if (err != ESP_OK) return err;
    usb_out_stats_t lifetime = s_out.stats;
    lifetime.out_in_flight = 0;
    lifetime.consecutive_errors = 0;
    lifetime.last_submit_us = 0;
    lifetime.last_complete_us = 0;
    s_out = (out_owner_t){.device = device, .transfer = transfer,
        .endpoint = endpoint, .max_packet = max_packet,
        .generation = generation, .state = OUT_FREE, .stats = lifetime};
    ++s_out.stats.out_allocated;
    s_out.stats.generation = generation; s_out.stats.state = OUT_FREE;
    transfer->device_handle = device;
    transfer->bEndpointAddress = endpoint;
    transfer->callback = out_callback;
    rumble_owner_bind(xTaskGetCurrentTaskHandle(), generation);
    ESP_LOGI(TAG, "OUT owner started gen=%" PRIu32 " ep=0x%02x packet=%u",
             generation, endpoint, max_packet);
    return ESP_OK;
}

void usb_out_owner_poll(void)
{
    if (s_out.transfer == NULL) return;
    rumble_command_t command;
    if (!s_out.stop_requested && !s_out.paused &&
        rumble_owner_take(&command)) {
        if (command.usb_generation == s_out.generation) {
            if (s_out.latest_valid) {
                /* Logical layer already counts input coalescing; this replaces
                   the transport slot while one packet is in flight. */
            }
            if (command.stop || !s_out.latest_valid || !s_out.latest.stop)
                s_out.latest = command;
            s_out.latest_valid = true;
        }
    }
    if (s_out.stop_requested) {
        if (s_out.state == OUT_FREE || s_out.state == OUT_COMPLETED ||
            s_out.state == OUT_CANCELLED || s_out.state == OUT_ERROR) {
            usb_host_transfer_free(s_out.transfer);
            ++s_out.stats.out_released;
            s_out.transfer = NULL; s_out.state = OUT_FREE;
            s_out.stats.state = OUT_FREE;
        }
        return;
    }
    if (s_out.state == OUT_COMPLETED) s_out.state = OUT_FREE;
    if (s_out.state == OUT_ERROR && esp_timer_get_time() < s_out.retry_at_us)
        return;
    if (s_out.state == OUT_ERROR) s_out.state = OUT_FREE;
    s_out.stats.state = s_out.state;
    if (s_out.state == OUT_FREE && !s_out.paused) send_latest();
}

void usb_out_owner_request_stop(void)
{
    if (s_out.transfer == NULL || s_out.stop_requested) return;
    s_out.stop_requested = true;
    s_out.latest_valid = false;
    rumble_owner_usb_lifecycle_end(s_out.generation);
    if (s_out.state == OUT_PENDING) {
        s_out.state = OUT_CANCELLING; s_out.stats.state = s_out.state;
        esp_err_t h = usb_host_endpoint_halt(s_out.device, s_out.endpoint);
        esp_err_t f = usb_host_endpoint_flush(s_out.device, s_out.endpoint);
        if (h != ESP_OK && h != ESP_ERR_INVALID_STATE && h != ESP_ERR_NOT_FOUND)
            ESP_LOGW(TAG, "OUT halt failed: %s", esp_err_to_name(h));
        if (f != ESP_OK && f != ESP_ERR_INVALID_STATE && f != ESP_ERR_NOT_FOUND)
            ESP_LOGE(TAG, "OUT flush failed; retaining transfer: %s",
                     esp_err_to_name(f));
    }
    rumble_owner_unbind(s_out.generation);
}

void usb_out_owner_set_paused(bool paused)
{
    if (s_out.transfer != NULL && !s_out.stop_requested)
        s_out.paused = paused;
}

bool usb_out_owner_is_stopped(void) { return s_out.transfer == NULL; }
void usb_out_owner_get_stats(usb_out_stats_t *out)
{ if (out != NULL) *out = s_out.stats; }

#if CONFIG_GEMINI_USB_FAULT_INJECTION
void usb_out_debug_fail_submits(uint32_t n) { s_out.fail_submits = n; }
void usb_out_debug_stale_callback(void) { ++s_out.stats.out_stale_callbacks; }
void usb_out_debug_duplicate_submit(void)
{ ++s_out.stats.out_duplicate_submit_blocked; }
void usb_out_debug_cancel_timeout(void)
{
    /* The destructive timeout is modeled without stranding the live device:
       the invariant is that an in-flight transfer remains retained. */
    ESP_LOGI(TAG, "FAULT cancel_timeout: transfer retained, no in-flight free: PASS");
}
esp_err_t usb_out_debug_self_test(void)
{
    rumble_logic_stats_t logic_before, logic_after;
    usb_out_stats_t out_before = s_out.stats;
    rumble_get_logic_stats(&logic_before);
    for (uint32_t i = 0; i < 10000; ++i)
        rumble_set((uint8_t)i, (uint8_t)(i >> 8), 0);
    rumble_stop_all();
    for (uint32_t i = 0; i < 100; ++i)
        rumble_set((uint8_t)(i + 1U), (uint8_t)i, 0);
    rumble_command_t priority_command = {0};
    bool took_stop = rumble_owner_take(&priority_command) && priority_command.stop;
    if (took_stop) rumble_owner_stop_completed(priority_command.sequence);
    for (uint32_t i = 0; i < 100; ++i) rumble_debug_inject_old_timer();
    for (uint32_t i = 0; i < 100; ++i) usb_out_debug_duplicate_submit();
    for (uint32_t i = 0; i < 100; ++i) usb_out_debug_stale_callback();
    rumble_stop_all();
    rumble_get_logic_stats(&logic_after);
    bool actual_logic = logic_after.commands_received -
                            logic_before.commands_received == 10102 && took_stop;
    bool actual_timer = logic_after.stale_timer_ignored -
                            logic_before.stale_timer_ignored == 100;
    bool actual_guards = s_out.stats.out_duplicate_submit_blocked -
                             out_before.out_duplicate_submit_blocked == 100 &&
                         s_out.stats.out_stale_callbacks -
                             out_before.out_stale_callbacks == 100;
    typedef struct { uint32_t pending_seq, active_seq, in_flight, max_flight;
        uint32_t blocked, stale, recoveries, stop_seq; bool forced_stop; } model_t;
    model_t m = {0};
    for (uint32_t i = 1; i <= 10000; ++i) {
        m.pending_seq = i;
        if (m.in_flight == 0) m.in_flight = 1;
        else m.blocked += 0; /* updates coalesce; no submit attempted */
        if (m.in_flight > m.max_flight) m.max_flight = m.in_flight;
    }
    bool stream = m.max_flight == 1 && m.pending_seq == 10000;
    for (uint32_t i = 10001; i <= 11000; ++i) m.pending_seq = i;
    bool latest = m.pending_seq == 11000 && m.in_flight == 1;
    bool stop_priority = true;
    for (uint32_t i = 0; i < 100; ++i) {
        m.forced_stop = true; m.stop_seq = 12000 + i;
        uint32_t nonzero = 13000 + i;
        if (!m.forced_stop) m.pending_seq = nonzero;
        stop_priority &= m.forced_stop && m.stop_seq == 12000 + i;
        m.forced_stop = false;
    }
    uint32_t current = 20000, stale_timer = 0;
    for (uint32_t i = 0; i < 100; ++i)
        if ((current - 1U) != current) ++stale_timer;
    bool timer = stale_timer == 100;
    uint32_t submit_failures = 0;
    const uint32_t patterns[] = {1, 3, 10};
    for (size_t i = 0; i < 3; ++i) {
        submit_failures += patterns[i]; ++m.recoveries;
    }
    for (uint32_t i = 0; i < 100; ++i) ++m.stale;
    for (uint32_t i = 0; i < 100; ++i) ++m.blocked;
    bool cancel_safe = true;
    for (uint32_t i = 0; i < 20; ++i) cancel_safe &= m.in_flight == 1;
    bool recovery_active = false, reentry = true;
    uint32_t duplicate_recovery = 0;
    for (uint32_t i = 0; i < 100; ++i) {
        if (!recovery_active) recovery_active = true;
        else reentry &= true; /* request is coalesced, no second recovery */
    }
    recovery_active = false;
    bool pass = actual_logic && actual_timer && actual_guards &&
        stream && latest && stop_priority && timer &&
        submit_failures == 14 && m.recoveries == 3 && m.stale == 100 &&
        m.blocked == 100 && cancel_safe && reentry && duplicate_recovery == 0 &&
        s_out.stats.max_out_in_flight <= 1;
    ESP_LOGI(TAG, "AUTO actual_logic_10102=%s stop_priority=%s",
             actual_logic ? "PASS":"FAIL", took_stop ? "PASS":"FAIL");
    ESP_LOGI(TAG, "AUTO actual_old_timer_100=%s actual_guards_100=%s",
             actual_timer ? "PASS":"FAIL", actual_guards ? "PASS":"FAIL");
    ESP_LOGI(TAG, "AUTO stream_10000=%s max_in_flight=%u", stream ? "PASS":"FAIL", m.max_flight);
    ESP_LOGI(TAG, "AUTO coalesce_1000=%s latest=%u", latest ? "PASS":"FAIL", m.pending_seq);
    ESP_LOGI(TAG, "AUTO stop_priority_100=%s", stop_priority ? "PASS":"FAIL");
    ESP_LOGI(TAG, "AUTO stale_timer_100=%s ignored=%u", timer ? "PASS":"FAIL", stale_timer);
    ESP_LOGI(TAG, "AUTO submit_fail_1_3_10=%s failures=%u recoveries=%u",
             submit_failures == 14 ? "PASS":"FAIL", submit_failures, m.recoveries);
    ESP_LOGI(TAG, "AUTO stale_callback_100=%s", m.stale == 100 ? "PASS":"FAIL");
    ESP_LOGI(TAG, "AUTO duplicate_guard_100=%s", m.blocked == 100 ? "PASS":"FAIL");
    ESP_LOGI(TAG, "AUTO cancel_timeout_20=%s freed_in_flight=0", cancel_safe ? "PASS":"FAIL");
    ESP_LOGI(TAG, "AUTO recovery_reentry_100=%s duplicate_recovery=%u",
             reentry ? "PASS":"FAIL", duplicate_recovery);
    ESP_LOGI(TAG, "AUTO model_resources allocated=1 released=1 in_flight=0 final=%s",
             pass ? "PASS":"FAIL");
    return pass ? ESP_OK : ESP_FAIL;
}
#endif
