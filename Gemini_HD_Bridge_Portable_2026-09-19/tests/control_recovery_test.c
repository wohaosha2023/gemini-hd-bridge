#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "../main/usb_control_owner.c"

static int64_t clock_us = 1000;
static bool pending;
static int freed, stuck_requests;
int64_t esp_timer_get_time(void) { return clock_us; }
const char *esp_err_to_name(esp_err_t e) { (void)e; return "mock"; }
void usb_owner_request_recovery(usb_recovery_reason_t reason)
{ assert(reason == USB_RECOVERY_CONTROL_STUCK); stuck_requests++; }
esp_err_t usb_host_transfer_alloc(size_t n, int iso, usb_transfer_t **out)
{ (void)iso; *out = calloc(1,sizeof(**out)); (*out)->data_buffer = calloc(1,n); return ESP_OK; }
esp_err_t usb_host_transfer_free(usb_transfer_t *t)
{ assert(!pending); free(t->data_buffer); free(t); freed++; return ESP_OK; }
esp_err_t usb_host_transfer_submit_control(void *client, usb_transfer_t *t)
{
    (void)client;
    assert(!pending);
    usb_setup_packet_t *setup = (void *)t->data_buffer;
    assert(setup->bmRequestType == 0x02 && setup->bRequest == 1);
    assert(setup->wValue == 0 && setup->wIndex == 0x81 && setup->wLength == 0);
    assert(t->num_bytes == sizeof(*setup));
    pending = true;
    return ESP_OK;
}
esp_err_t usb_host_endpoint_halt(void *d, uint8_t e)
{ (void)d; assert(e == 0); return ESP_OK; }
esp_err_t usb_host_endpoint_flush(void *d, uint8_t e)
{ (void)d; assert(e == 0); return ESP_OK; }
static void complete(int status)
{
    assert(pending);
    pending = false;
    s_ctrl.transfer->status = status;
    s_ctrl.transfer->actual_num_bytes = sizeof(usb_setup_packet_t);
    s_ctrl.transfer->callback(s_ctrl.transfer);
}
int main(void)
{
    assert(usb_control_owner_start((void *)1,(void *)2,1) == ESP_OK);
    assert(usb_control_request_clear_halt(0x81) == ESP_OK);
    assert(usb_control_clear_halt_result() == ESP_ERR_NOT_FINISHED);
    usb_control_owner_poll();
    assert(pending);
    assert(usb_control_request_clear_halt(0x81) == ESP_ERR_INVALID_STATE);
    complete(USB_TRANSFER_STATUS_COMPLETED);
    usb_control_owner_poll();
    assert(usb_control_clear_halt_result() == ESP_OK);
    assert(s_ctrl.stats.descriptor_failed == 0); /* Zero payload is valid for CLEAR_FEATURE. */

    assert(usb_control_request_clear_halt(0x81) == ESP_OK);
    usb_control_owner_poll();
    clock_us += 20000;
    usb_control_owner_poll();
    assert(usb_control_clear_halt_result() == ESP_ERR_TIMEOUT && pending);
    usb_control_owner_request_stop();
    clock_us += CTRL_CANCEL_GRACE_US;
    usb_control_owner_poll();
    assert(stuck_requests == 1 && freed == 0 && pending);
    complete(USB_TRANSFER_STATUS_CANCELED);
    usb_control_owner_poll();
    assert(freed == 1 && usb_control_owner_is_stopped());
    puts("PASS: CLEAR_FEATURE packet, exclusive EP0, zero-payload completion, cancel deadline retains memory");
}
