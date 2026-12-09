/* Runs the production receiver with a deterministic USB driver substitute.
 * This checks ownership and error paths; it does not measure radio latency. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "../main/gemini_receiver.c"

static int64_t clock_us = 1000;
static int submits, releases, mapped, requests, clears;
static bool driver_pending;
static esp_err_t control_result;
static esp_err_t submit_result = ESP_OK;
static esp_err_t halt_result = ESP_OK;
static esp_err_t flush_result = ESP_OK;
int64_t esp_timer_get_time(void) { return clock_us; }
const char *esp_err_to_name(esp_err_t e) { (void)e; return "mock"; }
void bridge_health_usb_input(int64_t t) { (void)t; }
bool input_mapper_submit(const uint8_t *p, size_t n)
{ (void)p; assert(n == 20); mapped++; return false; }
void usb_owner_request_recovery(usb_recovery_reason_t reason)
{ assert(reason == USB_RECOVERY_IN_NO_PROGRESS); requests++; }
esp_err_t usb_control_request_clear_halt(uint8_t ep)
{ assert(ep == 0x81); clears++; control_result = ESP_ERR_NOT_FINISHED; return ESP_OK; }
esp_err_t usb_control_clear_halt_result(void) { return control_result; }
esp_err_t usb_host_interface_claim(void *c, void *d, uint8_t i, uint8_t a)
{ (void)c; (void)d; (void)i; (void)a; return ESP_OK; }
esp_err_t usb_host_interface_release(void *c, void *d, uint8_t i)
{ (void)c; (void)d; (void)i; return ESP_OK; }
esp_err_t usb_host_transfer_alloc(size_t n, int iso, usb_transfer_t **out)
{ (void)iso; *out = calloc(1, sizeof(**out)); (*out)->data_buffer = calloc(1,n); return ESP_OK; }
esp_err_t usb_host_transfer_free(usb_transfer_t *t)
{ assert(!driver_pending); free(t->data_buffer); free(t); releases++; return ESP_OK; }
esp_err_t usb_host_transfer_submit(usb_transfer_t *t)
{ (void)t; assert(!driver_pending); submits++; driver_pending = submit_result == ESP_OK; return submit_result; }
esp_err_t usb_host_endpoint_halt(void *d, uint8_t e)
{ (void)d; (void)e; return halt_result; }
esp_err_t usb_host_endpoint_flush(void *d, uint8_t e)
{ (void)d; (void)e; return flush_result; } /* Callback is intentionally separate. */
esp_err_t usb_host_endpoint_clear(void *d, uint8_t e)
{ (void)d; (void)e; assert(!driver_pending); return ESP_OK; }
static void complete(int status, int length)
{
    assert(driver_pending);
    driver_pending = false;
    clock_us += 1000;
    s_receiver.transfer->status = status;
    s_receiver.transfer->actual_num_bytes = length;
    s_receiver.transfer->callback(s_receiver.transfer);
}
static void start(void)
{
    assert(gemini_receiver_owner_start((void *)1, (void *)2, 0, 0,
                                      0x81, 64, 1) == ESP_OK);
}
static void stop(void)
{
    gemini_receiver_owner_request_stop();
    if (driver_pending) complete(USB_TRANSFER_STATUS_CANCELED, 0);
    gemini_receiver_owner_poll();
    assert(gemini_receiver_owner_is_stopped());
}
int main(void)
{
    start();
    complete(USB_TRANSFER_STATUS_COMPLETED, 20);
    assert(mapped == 1);
    gemini_receiver_owner_poll();
    complete(USB_TRANSFER_STATUS_ERROR, 0);
    assert(requests == 1 && mapped == 1); /* Explicit errors recover immediately. */
    assert(gemini_receiver_owner_fast_recover(2) == ESP_OK);
    gemini_receiver_owner_poll();
    assert(driver_pending);
    complete(USB_TRANSFER_STATUS_COMPLETED, 20);
    assert(mapped == 2 && s_receiver.stats.valid_input_generation == 2);
    stop();

    start();
    complete(USB_TRANSFER_STATUS_STALL, 0);
    assert(gemini_receiver_owner_fast_recover(2) == ESP_OK);
    gemini_receiver_owner_poll();
    assert(clears == 1 && !driver_pending);
    gemini_receiver_owner_poll();
    assert(clears == 1 && !driver_pending); /* Wait for actual CLEAR_FEATURE. */
    control_result = ESP_OK;
    gemini_receiver_owner_poll();
    assert(driver_pending);
    stop();

    start();
    assert(gemini_receiver_owner_fast_recover(2) == ESP_OK);
    int before = releases;
    gemini_receiver_owner_request_stop();
    gemini_receiver_owner_poll();
    assert(releases == before && driver_pending); /* No use-after-free on timeout. */
    complete(USB_TRANSFER_STATUS_CANCELED, 0); /* Old generation still drains. */
    gemini_receiver_owner_poll();
    assert(releases == before + 1 && gemini_receiver_owner_is_stopped());

    start();
    int old_mapped = mapped;
    assert(gemini_receiver_owner_fast_recover(2) == ESP_OK);
    complete(USB_TRANSFER_STATUS_COMPLETED, 20);
    assert(mapped == old_mapped); /* Late old-generation input is discarded. */
    gemini_receiver_owner_poll();
    complete(USB_TRANSFER_STATUS_COMPLETED, 19);
    assert(mapped == old_mapped); /* Malformed length cannot prove recovery. */
    stop();

    for (int fault = 0; fault < 2; ++fault) {
        start();
        halt_result = fault == 0 ? ESP_FAIL : ESP_OK;
        flush_result = fault == 1 ? ESP_FAIL : ESP_OK;
        assert(gemini_receiver_owner_fast_recover(2) == ESP_FAIL);
        before = releases;
        old_mapped = mapped;
        gemini_receiver_owner_request_stop();
        gemini_receiver_owner_poll();
        assert(releases == before && driver_pending);
        /* The previous USB request can complete after the repair failed. */
        complete(USB_TRANSFER_STATUS_COMPLETED, 20);
        gemini_receiver_owner_poll();
        assert(mapped == old_mapped && releases == before + 1);
        assert(gemini_receiver_owner_is_stopped());
    }
    halt_result = ESP_OK;
    flush_result = ESP_OK;

    submit_result = ESP_FAIL;
    start();
    int before_submit = submits;
    clock_us += 999;
    gemini_receiver_owner_poll();
    assert(submits == before_submit);
    clock_us++;
    submit_result = ESP_OK;
    gemini_receiver_owner_poll();
    assert(submits == before_submit + 1 && driver_pending);
    stop();
    puts("PASS: explicit error, STALL handshake, failed halt/flush teardown, stale generation, malformed input, bounded retry");
    return 0;
}
