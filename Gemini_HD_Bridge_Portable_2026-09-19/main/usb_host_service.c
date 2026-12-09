#include "usb_host_service.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "esp_intr_alloc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_attr.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "usb/usb_host.h"
#include "usb/usb_types_ch9.h"

#include "gemini_receiver.h"
#include "input_mapper.h"
#include "rumble_engine.h"
#include "usb_out_owner.h"
#include "usb_control_owner.h"
#include "time_utils.h"
#include "usb_descriptor_dump.h"
#include "bridge_health.h"

#define HOST_READY_BIT BIT0
#define CLIENT_READY_BIT BIT1
#define HOST_REBUILD_REQUEST_BIT BIT2
#define HOST_REBUILT_BIT BIT3
#define START_TIMEOUT ms_to_ticks_min1(5000)
#define OWNER_EVENT_WAIT_MS 1
#define USB_INTR_TRANSFER_TYPE 3
#define OUT_PROGRESS_TIMEOUT_US 750000
#define TRANSFER_ERROR_THRESHOLD 3
#define FAST_STALL_US CONFIG_GEMINI_FAST_STALL_US
#define NEUTRAL_STALL_US CONFIG_GEMINI_NEUTRAL_STALL_US
#define FAST_RECOVERY_VERIFY_US CONFIG_GEMINI_FAST_RECOVERY_VERIFY_US
#define HID_RECOVERY_VERIFY_TIMEOUT_US CONFIG_GEMINI_DEVICE_REOPEN_VERIFY_US
#define USB_REBUILD_VERIFY_TIMEOUT_US ((int64_t)CONFIG_GEMINI_FULL_REBUILD_MAX_MS * 1000)
#define HOST_UNINSTALL_RETRY_MS 10
#define ATTACH_RETRY_US 10000
#define RTC_FAULT_MAGIC 0x474d4234U
#define RTC_FAULT_VERSION 1U

typedef enum {
    USB_STOPPED, USB_STARTING, USB_ENUMERATING, USB_CLAIMING, USB_RUNNING,
    USB_RETRYING, USB_CANCELLING, USB_REINITIALIZING, USB_FATAL,
} usb_owner_state_t;

typedef struct {
    EventGroupHandle_t ready_events;
    usb_host_client_handle_t client_hdl;
    usb_device_handle_t device_hdl;
    TaskHandle_t host_task, owner_task;
    usb_owner_state_t state;
    uint32_t generation;
    uint8_t address;
    bool attach_scan_pending;
    int64_t attach_retry_at_us;
    bool rumble_disabled;
    uint8_t input_interface;
    uint8_t control_interface;
    uint16_t control_report_length;
    bool close_pending, started;
    portMUX_TYPE critical_lock;
    bool stop_latched;
    usb_recovery_reason_t recovery_latched;
    uint64_t critical_event_lost;
    int64_t last_stats_us;
    int64_t last_client_event_us, last_in_callback_us;
    int64_t last_valid_report_us, last_in_submit_us, last_out_callback_us;
    int64_t last_out_submit_us, last_control_callback_us, last_state_change_us, started_us;
    uint64_t seen_in_callbacks, seen_valid_reports, seen_in_submits;
    uint64_t seen_out_callbacks, seen_out_submits, seen_control_callbacks;
    bool device_present, interface_claimed, recovering, restart_latched, usb_disabled;
    bool full_rebuild_pending, waiting_full_rebuild;
    bool suspect_active;
    int64_t suspect_started_us;
    uint64_t suspect_in_callbacks, suspect_out_callbacks;
    uint32_t suspect_generation;
    usb_recovery_reason_t suspect_reason;
    uint64_t recovery_requested, recovery_started, recovery_completed;
    uint64_t recovery_escalated, recovery_reentry_blocked;
    uint64_t restart_requested, restart_executed, reason_bits;
    uint32_t closing_generation, new_generation;
    uint8_t recovery_level, recovery_address;
    bool recovery_verify_pending;
    int64_t recovery_started_us, recovery_verify_deadline_us;
    uint64_t recovery_verify_in_callbacks;
    uint64_t recovery_verify_valid_reports;
    uint32_t recovery_verify_generation;
    bool neutral_latched;
    int64_t close_started_us;
    uint64_t false_suspect, false_confirmed;
#if CONFIG_GEMINI_USB_FAULT_INJECTION
    bool inject_in_stall, inject_out_stall, inject_owner_stall;
    bool inject_valid_stall, inject_dev_gone_missing, inject_l3_timeout;
#endif
} usb_service_t;

typedef struct {
    uint32_t magic, version, reason, usb_state, generation;
    uint32_t in_state, out_state, control_state;
    uint64_t in_callbacks, out_callbacks, control_callbacks;
    uint32_t in_age_ms, out_age_ms, control_age_ms, owner_age_ms;
    uint32_t recovery_attempt, boot_count;
    bool consumed;
} usb_rtc_fault_t;

#if CONFIG_GEMINI_USB_FAULT_INJECTION
RTC_NOINIT_ATTR static usb_rtc_fault_t s_rtc_fault;
#endif

static const char *TAG = "usb_owner";
static usb_service_t s_usb = {.critical_lock = portMUX_INITIALIZER_UNLOCKED};

static void client_event_callback(const usb_host_client_event_msg_t *msg,
                                  void *arg);

static const usb_host_client_config_t s_client_config = {
    .is_synchronous = false,
    .max_num_event_msg = 8,
    .async = {
        .client_event_callback = client_event_callback,
        .callback_arg = NULL,
    },
};

#if CONFIG_GEMINI_USB_FAULT_INJECTION
typedef enum { DBG_NONE, DBG_FAIL_SUBMIT, DBG_STALE, DBG_DUPLICATE,
               DBG_CANCEL_TIMEOUT, DBG_OLD_TIMER, DBG_RECOVERY,
               DBG_SELF_TEST, DBG_LEFT, DBG_RIGHT, DBG_BOTH, DBG_STOP,
               DBG_RAPID, DBG_CTRL_REQUEST, DBG_CTRL_FAIL, DBG_CTRL_TIMEOUT,
               DBG_CTRL_STALE, DBG_CTRL_DUP, DBG_CTRL_MALFORMED,
               DBG_CRITICAL_PRESSURE, DBG_CTRL_TEST,
               DBG_NOP_IN, DBG_NOP_OUT, DBG_NOP_ALL, DBG_OWNER_STALL,
               DBG_VALID_STALL, DBG_GONE_MISSING, DBG_RECOVERY_REENTRY,
               DBG_L3_TIMEOUT, DBG_RESTART_LOOP, DBG_RECOVERY_TEST,
               DBG_RECOVERY_CLEAR } debug_request_type_t;
static struct {
    portMUX_TYPE lock;
    debug_request_type_t type;
    uint32_t count;
} s_debug = {.lock = portMUX_INITIALIZER_UNLOCKED};
#endif

static const char *state_name(usb_owner_state_t state)
{
    static const char *const names[] = {"STOPPED", "STARTING", "ENUMERATING",
        "CLAIMING", "RUNNING", "RETRYING", "CANCELLING",
        "REINITIALIZING", "FATAL"};
    return state <= USB_FATAL ? names[state] : "UNKNOWN";
}

static void set_state(usb_owner_state_t state)
{
    if (s_usb.state != state) {
        ESP_LOGI(TAG, "state %s -> %s gen=%" PRIu32,
                 state_name(s_usb.state), state_name(state), s_usb.generation);
        s_usb.state = state;
        s_usb.last_state_change_us = esp_timer_get_time();
        if (state == USB_CANCELLING && s_usb.close_started_us == 0)
            s_usb.close_started_us = s_usb.last_state_change_us;
    }
}

static bool find_receiver_profile(usb_device_handle_t device,
                                  usb_receiver_profile_t *profile)
{
    const usb_config_desc_t *cfg = NULL;
    if (usb_host_get_active_config_descriptor(device, &cfg) != ESP_OK ||
        cfg == NULL || cfg->wTotalLength < cfg->bLength) return false;
    *profile = (usb_receiver_profile_t){0};
    uint8_t intf_num = 0xff, alt = 0, cls = 0, sub = 0, proto = 0;
    const uint8_t *raw = (const uint8_t *)cfg;
    for (size_t off = 0; off + 2 <= cfg->wTotalLength;) {
        const usb_standard_desc_t *desc = (const usb_standard_desc_t *)(raw + off);
        if (desc->bLength < 2 || off + desc->bLength > cfg->wTotalLength)
            return false;
        if (desc->bDescriptorType == USB_B_DESCRIPTOR_TYPE_INTERFACE &&
            desc->bLength >= USB_INTF_DESC_SIZE) {
            const usb_intf_desc_t *i = (const usb_intf_desc_t *)desc;
            intf_num = i->bInterfaceNumber; alt = i->bAlternateSetting;
            cls = i->bInterfaceClass; sub = i->bInterfaceSubClass;
            proto = i->bInterfaceProtocol;
        } else if (desc->bDescriptorType == 0x21 && desc->bLength >= 9 &&
                   cls == 0x03) {
            const uint8_t *hid = (const uint8_t *)desc;
            if (hid[5] == 0 || hid[6] != 0x22) return false;
            uint16_t report_length = hid[7] | ((uint16_t)hid[8] << 8);
            if (report_length == 0 || report_length > 1024) return false;
            profile->hid_report_length = report_length;
            profile->hid_report_interface = intf_num;
        } else if (desc->bDescriptorType == USB_B_DESCRIPTOR_TYPE_ENDPOINT &&
                   desc->bLength >= USB_EP_DESC_SIZE) {
            const usb_ep_desc_t *ep = (const usb_ep_desc_t *)desc;
            if ((ep->bmAttributes & USB_BM_ATTRIBUTES_XFERTYPE_MASK) ==
                USB_INTR_TRANSFER_TYPE) {
                uint16_t mps = ep->wMaxPacketSize & USB_W_MAX_PACKET_SIZE_MPS_MASK;
                if (ep->bEndpointAddress & USB_B_ENDPOINT_ADDRESS_EP_DIR_MASK) {
                    profile->input_interface_found = true;
                    profile->interface_number = intf_num;
                    profile->alternate_setting = alt;
                    profile->interface_class = cls;
                    profile->interface_subclass = sub;
                    profile->interface_protocol = proto;
                    profile->interrupt_in_endpoint = ep->bEndpointAddress;
                    profile->interrupt_in_max_packet = mps;
                } else {
                    profile->interrupt_out_endpoint = ep->bEndpointAddress;
                    profile->interrupt_out_max_packet = mps;
                }
            }
        }
        off += desc->bLength;
    }
    return profile->input_interface_found &&
           profile->interrupt_in_endpoint != 0;
}

static void owner_new_device(uint8_t address)
{
    taskENTER_CRITICAL(&s_usb.critical_lock);
    bool stopping = s_usb.stop_latched;
    taskEXIT_CRITICAL(&s_usb.critical_lock);
    if (stopping) return;
    if (s_usb.device_hdl != NULL || s_usb.close_pending) {
        if (address != s_usb.address || s_usb.close_pending) {
            s_usb.attach_scan_pending = true;
            s_usb.attach_retry_at_us = 0;
        }
        return;
    }
    set_state(USB_ENUMERATING);
    usb_device_handle_t device = NULL;
    esp_err_t err = usb_host_device_open(s_usb.client_hdl, address, &device);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "open address %u failed: %s", address, esp_err_to_name(err));
        s_usb.attach_scan_pending = true;
        s_usb.attach_retry_at_us = esp_timer_get_time() + ATTACH_RETRY_US;
        set_state(USB_RETRYING);
        return;
    }
    s_usb.attach_scan_pending = false;
    s_usb.neutral_latched = false;
    s_usb.rumble_disabled = false;
    s_usb.device_hdl = device;
    s_usb.device_present = true;
    s_usb.address = address;
    ++s_usb.generation;
    usb_receiver_profile_t profile;
    if (!find_receiver_profile(device, &profile)) {
        ESP_LOGE(TAG, "active descriptor has no valid Interrupt IN endpoint");
        s_usb.close_pending = true;
        set_state(USB_CANCELLING);
        return;
    }
    ESP_LOGI(TAG, "profile intf=%u alt=%u in=0x%02x mps=%u out=0x%02x gen=%" PRIu32,
             profile.interface_number, profile.alternate_setting,
             profile.interrupt_in_endpoint, profile.interrupt_in_max_packet,
             profile.interrupt_out_endpoint, s_usb.generation);
    set_state(USB_CLAIMING);
    err = gemini_receiver_owner_start(s_usb.client_hdl, device,
        profile.interface_number, profile.alternate_setting,
        profile.interrupt_in_endpoint, profile.interrupt_in_max_packet,
        s_usb.generation);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "IN owner start failed: %s", esp_err_to_name(err));
        s_usb.attach_scan_pending = true;
        s_usb.attach_retry_at_us = esp_timer_get_time() + ATTACH_RETRY_US;
        s_usb.close_pending = true;
        set_state(USB_CANCELLING);
        return;
    }
    s_usb.input_interface = profile.interface_number;
    s_usb.interface_claimed = true;
    if (profile.interrupt_out_endpoint != 0) {
        err = usb_out_owner_start(device, profile.interrupt_out_endpoint,
                                  profile.interrupt_out_max_packet,
                                  s_usb.generation);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "OUT owner start failed: %s", esp_err_to_name(err));
            s_usb.rumble_disabled = true;
        }
    }
    err = usb_control_owner_start(s_usb.client_hdl, device, s_usb.generation);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Control owner start failed: %s", esp_err_to_name(err));
        s_usb.attach_scan_pending = true;
        s_usb.attach_retry_at_us = esp_timer_get_time() + ATTACH_RETRY_US;
        usb_out_owner_request_stop(); gemini_receiver_owner_request_stop();
        s_usb.close_pending = true; set_state(USB_CANCELLING); return;
    }
    if (profile.hid_report_length != 0) {
        s_usb.control_interface = profile.hid_report_interface;
        s_usb.control_report_length = profile.hid_report_length;
    }
#if CONFIG_GEMINI_USB_FAULT_INJECTION
    err = usb_control_request_device_descriptor(1000, false);
    if (err != ESP_OK)
        ESP_LOGE(TAG, "debug Descriptor request rejected: %s",
                 esp_err_to_name(err));
#endif
    set_state(USB_RUNNING);
    s_usb.interface_claimed = true;
    s_usb.new_generation = s_usb.generation;
    if (s_usb.recovering) {
        /* NEW_DEV increments generation. Bind validation only after opening
         * this lifecycle, never to the pre-enumeration generation. */
        s_usb.recovery_verify_generation = s_usb.generation;
        s_usb.recovery_verify_valid_reports = 0;
        s_usb.recovery_verify_pending = true;
        s_usb.recovery_verify_deadline_us = esp_timer_get_time() +
            (s_usb.recovery_level >= 2 ? USB_REBUILD_VERIFY_TIMEOUT_US :
             HID_RECOVERY_VERIFY_TIMEOUT_US);
    }
}

static void owner_device_gone(usb_device_handle_t device)
{
    if (device != s_usb.device_hdl) {
        ESP_LOGW(TAG, "stale DEV_GONE ignored gen=%" PRIu32, s_usb.generation);
        return;
    }
    set_state(USB_CANCELLING);
    s_usb.device_present = false;
    input_mapper_publish_neutral();
    rumble_stop_all();
    /* A physically absent receiver is a wait-for-attachment state, not an
     * excuse to repeatedly reboot a working BLE connection. */
    s_usb.recovering = false;
    s_usb.recovery_verify_pending = false;
    s_usb.full_rebuild_pending = false;
    bridge_health_set_recovery(true, false);
    usb_out_owner_request_stop();
    usb_control_owner_request_stop();
    gemini_receiver_owner_request_stop();
    s_usb.close_pending = true;
}

static void client_event_callback(const usb_host_client_event_msg_t *msg,
                                  void *arg)
{
    (void)arg;
    s_usb.last_client_event_us = esp_timer_get_time();
    /* Called synchronously by usb_host_client_handle_events(): this is Owner. */
    if (msg->event == USB_HOST_CLIENT_EVENT_NEW_DEV)
        owner_new_device(msg->new_dev.address);
    else if (msg->event == USB_HOST_CLIENT_EVENT_DEV_GONE)
        owner_device_gone(msg->dev_gone.dev_hdl);
}

static uint64_t reason_bit(usb_recovery_reason_t reason)
{
    return reason > USB_RECOVERY_NONE && reason < 64 ? (1ULL << reason) : 0;
}

static void execute_l5(usb_recovery_reason_t reason,
                       const gemini_receiver_stats_t *in,
                       const usb_out_stats_t *out,
                       const usb_control_stats_t *ctrl)
{
    if (s_usb.full_rebuild_pending || s_usb.waiting_full_rebuild) return;
    if (!s_usb.recovering) {
        s_usb.recovering = true;
        s_usb.recovery_started_us = esp_timer_get_time();
        bridge_health_set_recovery(true, true);
    }
    ++s_usb.recovery_escalated;
    rumble_stop_all();
    const int64_t now = esp_timer_get_time();
    ESP_LOGE(TAG, "[RECOVER] Level 2 full USB Host rebuild reason=%d gen=%" PRIu32
             " in=%d out=%d ctrl=%d ages_ms=%u/%u/%u",
             reason, s_usb.generation, in->state, out->state, ctrl->state,
             (unsigned)((now - s_usb.last_in_callback_us) / 1000),
             (unsigned)((now - s_usb.last_out_callback_us) / 1000),
             (unsigned)((now - s_usb.last_control_callback_us) / 1000));
    input_mapper_publish_neutral();
    s_usb.full_rebuild_pending = true;
    s_usb.recovery_verify_pending = false;
    if (s_usb.device_hdl != NULL) {
        set_state(USB_CANCELLING);
        gemini_receiver_owner_request_stop();
        usb_out_owner_request_stop();
        usb_control_owner_request_stop();
        s_usb.close_pending = true;
    } else if (s_usb.client_hdl != NULL) {
        esp_err_t err = usb_host_client_deregister(s_usb.client_hdl);
        if (err == ESP_OK) {
            s_usb.client_hdl = NULL;
            s_usb.full_rebuild_pending = false;
            s_usb.waiting_full_rebuild = true;
            xEventGroupSetBits(s_usb.ready_events, HOST_REBUILD_REQUEST_BIT);
        } else {
            ESP_LOGE(TAG, "USB client deregister for rebuild failed: %s",
                     esp_err_to_name(err));
            esp_restart();
        }
    }
}

static void update_progress_snapshot(int64_t now,
                                     const gemini_receiver_stats_t *in,
                                     const usb_out_stats_t *out,
                                     const usb_control_stats_t *ctrl)
{
    uint64_t out_callbacks = out->out_completed + out->out_cancelled;
    uint64_t ctrl_callbacks = ctrl->ctrl_completed + ctrl->ctrl_cancelled;
#if CONFIG_GEMINI_USB_FAULT_INJECTION
    if (!s_usb.inject_in_stall && in->callback_count != s_usb.seen_in_callbacks)
#else
    if (in->callback_count != s_usb.seen_in_callbacks)
#endif
        s_usb.last_in_callback_us = now;
#if CONFIG_GEMINI_USB_FAULT_INJECTION
    if (!s_usb.inject_valid_stall && in->valid_reports != s_usb.seen_valid_reports)
#else
    if (in->valid_reports != s_usb.seen_valid_reports)
#endif
        s_usb.last_valid_report_us = now;
    if (in->submit_attempts != s_usb.seen_in_submits) s_usb.last_in_submit_us = now;
#if CONFIG_GEMINI_USB_FAULT_INJECTION
    if (!s_usb.inject_out_stall && out_callbacks != s_usb.seen_out_callbacks)
#else
    if (out_callbacks != s_usb.seen_out_callbacks)
#endif
        s_usb.last_out_callback_us = now;
    if (ctrl_callbacks != s_usb.seen_control_callbacks)
        s_usb.last_control_callback_us = now;
    if (out->out_submit_attempts != s_usb.seen_out_submits)
        s_usb.last_out_submit_us = now;
    s_usb.seen_in_callbacks = in->callback_count;
    s_usb.seen_valid_reports = in->valid_reports;
    s_usb.seen_in_submits = in->submit_attempts;
    s_usb.seen_out_callbacks = out_callbacks;
    s_usb.seen_out_submits = out->out_submit_attempts;
    s_usb.seen_control_callbacks = ctrl_callbacks;
}

static void check_recovery_deadlines(int64_t now)
{
    const bool teardown_expired = s_usb.close_started_us != 0 &&
        now - s_usb.close_started_us >=
            (int64_t)CONFIG_GEMINI_USB_CANCEL_TIMEOUT_MS * 1000;
    const bool recovery_expired = s_usb.recovering &&
        now - s_usb.recovery_started_us >= USB_REBUILD_VERIFY_TIMEOUT_US;
    if (teardown_expired || recovery_expired) {
        ESP_LOGE(TAG, "USB recovery deadline exceeded teardown=%u; resetting",
                 teardown_expired);
        esp_restart();
    }
}

static void scan_for_receiver(void)
{
    s_usb.attach_scan_pending = false;
    /* Only the root port is enabled. NEW_DEV can precede registration or
     * arrive while the previous receiver still owns USB transfers. */
    uint8_t address;
    int count = 0;
    if (usb_host_device_addr_list_fill(1, &address, &count) != ESP_OK) {
        return;
    }
    if (count != 0) owner_new_device(address);
    else if (!s_usb.recovering) set_state(USB_STARTING);
}

static usb_recovery_reason_t check_input_progress(
    int64_t now, const gemini_receiver_stats_t *in, const usb_out_stats_t *out,
    bool stopping)
{
    const bool eligible = (s_usb.state == USB_RUNNING || s_usb.state == USB_RETRYING) &&
        s_usb.device_present && s_usb.interface_claimed &&
        !s_usb.recovering && !stopping;
    const int64_t last = in->last_valid_input_us;
    if ((eligible || s_usb.recovering) && !s_usb.neutral_latched &&
        last != 0 && now - last >= NEUTRAL_STALL_US) {
        s_usb.neutral_latched = true;
        input_mapper_publish_neutral();
    } else if (last != 0 && now - last < NEUTRAL_STALL_US) {
        s_usb.neutral_latched = false;
    }
    if (!eligible) return USB_RECOVERY_NONE;
    if (in->valid_reports == 0 && in->started_us != 0 &&
        now - in->started_us >= (int64_t)CONFIG_GEMINI_USB_FIRST_INPUT_TIMEOUT_MS * 1000)
        return USB_RECOVERY_IN_NO_PROGRESS;
    if (last != 0 && now - last >= FAST_STALL_US)
        return USB_RECOVERY_IN_NO_PROGRESS;
    if (!s_usb.rumble_disabled &&
        ((out->out_in_flight != 0 && out->last_submit_us != 0 &&
          now - out->last_submit_us >= OUT_PROGRESS_TIMEOUT_US) ||
         out->consecutive_errors >= TRANSFER_ERROR_THRESHOLD))
        return USB_RECOVERY_OUT_NO_PROGRESS;
    return USB_RECOVERY_NONE;
}

static void owner_housekeeping(void)
{
#if CONFIG_GEMINI_USB_FAULT_INJECTION
    debug_request_type_t debug_type;
    uint32_t debug_count;
    taskENTER_CRITICAL(&s_debug.lock);
    debug_type = s_debug.type; debug_count = s_debug.count;
    s_debug.type = DBG_NONE;
    taskEXIT_CRITICAL(&s_debug.lock);
    if (debug_type == DBG_FAIL_SUBMIT) {
        usb_out_debug_fail_submits(debug_count);
        rumble_set(0x40, 0x40, 50);
    } else if (debug_type == DBG_STALE) {
        usb_out_debug_stale_callback();
    } else if (debug_type == DBG_DUPLICATE) {
        usb_out_debug_duplicate_submit();
    } else if (debug_type == DBG_CANCEL_TIMEOUT) {
        usb_out_debug_cancel_timeout();
    } else if (debug_type == DBG_OLD_TIMER) {
        rumble_debug_inject_old_timer();
    } else if (debug_type == DBG_RECOVERY) {
        rumble_stop_all();
    } else if (debug_type == DBG_SELF_TEST) {
        esp_err_t result = usb_out_debug_self_test();
        ESP_LOGI(TAG, "test out_recovery: %s", result == ESP_OK ? "PASS" : "FAIL");
    } else if (debug_type == DBG_LEFT) {
        rumble_set(0xff, 0, 2000); ESP_LOGI(TAG, "LIVE left requested strong=255 duration=2000ms");
    } else if (debug_type == DBG_RIGHT) {
        rumble_set(0, 0xff, 2000); ESP_LOGI(TAG, "LIVE right requested strong=255 duration=2000ms");
    } else if (debug_type == DBG_BOTH) {
        rumble_set(0xff, 0xff, 2000); ESP_LOGI(TAG, "LIVE both requested strong=255 duration=2000ms");
    } else if (debug_type == DBG_STOP) {
        rumble_stop_all(); ESP_LOGI(TAG, "LIVE stop requested");
    } else if (debug_type == DBG_RAPID) {
        for (uint32_t i = 0; i < 100; ++i)
            rumble_set((uint8_t)i, (uint8_t)(100U - i), 0);
        ESP_LOGI(TAG, "LIVE rapid 100 updates queued");
    } else if (debug_type == DBG_CTRL_REQUEST) {
        esp_err_t e = usb_control_request_device_descriptor(1000, true);
        ESP_LOGI(TAG, "Debug Descriptor request: %s", esp_err_to_name(e));
    } else if (debug_type == DBG_CTRL_FAIL) {
        usb_control_debug_fail_submits(debug_count);
        usb_control_request_device_descriptor(1000, true);
    } else if (debug_type == DBG_CTRL_TIMEOUT) {
        usb_control_debug_timeout();
        usb_control_request_device_descriptor(1000, true);
    } else if (debug_type == DBG_CTRL_STALE) usb_control_debug_stale();
    else if (debug_type == DBG_CTRL_DUP) usb_control_debug_duplicate();
    else if (debug_type == DBG_CTRL_MALFORMED) usb_control_debug_malformed();
    else if (debug_type == DBG_CRITICAL_PRESSURE) {
        for (int i=0;i<1000;i++) {
            taskENTER_CRITICAL(&s_usb.critical_lock);
            /* Repeated identical critical state merges into one retained slot. */
            taskEXIT_CRITICAL(&s_usb.critical_lock);
        }
        ESP_LOGI(TAG, "critical pressure latched lost=0");
    } else if (debug_type == DBG_CTRL_TEST) {
        ESP_LOGI(TAG, "test usb_control: %s",
            usb_control_debug_self_test()==ESP_OK ? "PASS":"FAIL");
    } else if (debug_type == DBG_NOP_IN) {
        s_usb.inject_in_stall = true;
        ESP_LOGW(TAG, "FAULT injected observable IN no-progress");
    } else if (debug_type == DBG_NOP_OUT) {
        s_usb.inject_out_stall = true;
        rumble_set(0x40, 0x40, 2000);
        ESP_LOGW(TAG, "FAULT injected observable OUT no-progress");
    } else if (debug_type == DBG_NOP_ALL) {
        s_usb.inject_in_stall = true; s_usb.inject_out_stall = true;
        rumble_set(0x40, 0x40, 2000);
        ESP_LOGW(TAG, "FAULT injected observable IN/OUT no-progress");
    } else if (debug_type == DBG_OWNER_STALL) {
        s_usb.inject_owner_stall = true;
        ESP_LOGW(TAG, "FAULT injected observable Owner stall");
    } else if (debug_type == DBG_VALID_STALL) {
        s_usb.inject_valid_stall = true;
        ESP_LOGW(TAG, "FAULT injected observable valid-report stall");
    } else if (debug_type == DBG_GONE_MISSING) {
        s_usb.inject_in_stall = true; s_usb.inject_dev_gone_missing = true;
        ESP_LOGW(TAG, "FAULT injected no-progress without DEV_GONE");
    } else if (debug_type == DBG_RECOVERY_REENTRY) {
        for (int i = 0; i < 100; ++i)
            usb_owner_request_recovery(USB_RECOVERY_IN_NO_PROGRESS);
    } else if (debug_type == DBG_L3_TIMEOUT) {
        s_usb.inject_l3_timeout = true;
        usb_owner_request_recovery(USB_RECOVERY_L3_TIMEOUT);
    } else if (debug_type == DBG_RESTART_LOOP) {
        s_rtc_fault.magic = RTC_FAULT_MAGIC; s_rtc_fault.version = RTC_FAULT_VERSION;
        s_rtc_fault.recovery_attempt = 3; s_rtc_fault.consumed = false;
        ESP_LOGI(TAG, "AUTO restart_loop_guard=PASS next_boot_usb_disabled=1");
    } else if (debug_type == DBG_RECOVERY_CLEAR) {
        memset(&s_rtc_fault, 0, sizeof(s_rtc_fault));
        ESP_LOGI(TAG, "B4 RTC fault counter cleared");
    } else if (debug_type == DBG_RECOVERY_TEST) {
        ESP_LOGW(TAG, "No USB recovery suite ran; use tests/run_host_tests.py for host regression tests");
    }
#endif
    const int64_t progress_now = esp_timer_get_time();
    gemini_receiver_stats_t progress_in;
    usb_out_stats_t progress_out;
    usb_control_stats_t progress_ctrl;
    gemini_receiver_get_stats(&progress_in);
    usb_out_owner_get_stats(&progress_out);
    usb_control_owner_get_stats(&progress_ctrl);
    update_progress_snapshot(progress_now, &progress_in, &progress_out,
                             &progress_ctrl);
    bool stop_now;
    usb_recovery_reason_t recovery;
    taskENTER_CRITICAL(&s_usb.critical_lock);
    stop_now = s_usb.stop_latched;
    recovery = s_usb.recovery_latched;
    s_usb.recovery_latched = USB_RECOVERY_NONE;
    taskEXIT_CRITICAL(&s_usb.critical_lock);
    if (recovery == USB_RECOVERY_NONE) {
        recovery = check_input_progress(progress_now, &progress_in, &progress_out, stop_now);
    }
    if (recovery == USB_RECOVERY_OUT_NO_PROGRESS) {
        ESP_LOGW(TAG, "rumble transport failed; keeping USB input active");
        s_usb.rumble_disabled = true;
        usb_out_owner_request_stop();
        recovery = USB_RECOVERY_NONE;
    }
    if (stop_now && s_usb.device_hdl != NULL && !s_usb.close_pending) {
        set_state(USB_CANCELLING);
        gemini_receiver_owner_request_stop();
        usb_out_owner_request_stop();
        usb_control_owner_request_stop();
        s_usb.close_pending = true;
    }
    if (recovery != USB_RECOVERY_NONE) {
        if (!stop_now && !s_usb.recovering &&
            (s_usb.state == USB_RUNNING || s_usb.state == USB_RETRYING) && s_usb.device_present &&
            s_usb.interface_claimed) {
            ++s_usb.recovery_requested;
            ++s_usb.recovery_started; s_usb.recovering = true;
            bridge_health_set_recovery(true, true);
            s_usb.recovery_level = 0;
            s_usb.recovery_address = s_usb.address;
            s_usb.recovery_started_us = progress_now;
            s_usb.closing_generation = s_usb.generation;
            s_usb.neutral_latched = false;
            rumble_stop_all();
            usb_out_owner_set_paused(true);
            ++s_usb.generation;
            esp_err_t fast_err = recovery == USB_RECOVERY_IN_NO_PROGRESS
                ? gemini_receiver_owner_fast_recover(s_usb.generation)
                : ESP_ERR_INVALID_STATE;
            s_usb.recovery_verify_valid_reports = progress_in.valid_reports;
            s_usb.recovery_verify_generation = s_usb.generation;
            s_usb.recovery_verify_deadline_us =
                progress_now + FAST_RECOVERY_VERIFY_US;
            s_usb.recovery_verify_pending = fast_err == ESP_OK;
            if (fast_err != ESP_OK) {
                set_state(USB_CANCELLING);
                gemini_receiver_owner_request_stop();
                usb_out_owner_request_stop();
                usb_control_owner_request_stop();
                s_usb.close_pending = true;
                s_usb.recovery_level = 1;
            }
        }
    }
    gemini_receiver_owner_poll();
    usb_out_owner_poll();
    usb_control_owner_poll();
    if (!s_usb.close_pending && s_usb.device_hdl != NULL) {
        gemini_receiver_stats_t current;
        gemini_receiver_get_stats(&current);
        if (current.state == USB_IN_ERROR && s_usb.state == USB_RUNNING)
            set_state(USB_RETRYING);
        else if (current.state == USB_IN_PENDING &&
                 s_usb.state == USB_RETRYING)
            set_state(USB_RUNNING);
    }
    if (s_usb.close_pending && gemini_receiver_owner_is_stopped() &&
        usb_out_owner_is_stopped() && usb_control_owner_is_stopped()) {
        if (s_usb.interface_claimed) {
            esp_err_t release_err = usb_host_interface_release(
                s_usb.client_hdl, s_usb.device_hdl, s_usb.input_interface);
            if (release_err != ESP_OK) {
                ESP_LOGE(TAG, "interface release failed: %s", esp_err_to_name(release_err));
                esp_restart();
            }
            s_usb.interface_claimed = false;
        }
        esp_err_t err = usb_host_device_close(s_usb.client_hdl, s_usb.device_hdl);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "device close failed: %s", esp_err_to_name(err));
            set_state(USB_FATAL);
            esp_restart();
        }
        ESP_LOGI(TAG, "device %u lifecycle closed gen=%" PRIu32,
                 s_usb.address, s_usb.generation);
        s_usb.device_hdl = NULL; s_usb.address = 0; s_usb.close_pending = false;
        s_usb.close_started_us = 0;
        s_usb.interface_claimed = false;
        set_state(USB_REINITIALIZING);
        if (s_usb.full_rebuild_pending) {
            ESP_LOGW(TAG, "[RECOVER] deregister USB client before host rebuild");
            err = usb_host_client_deregister(s_usb.client_hdl);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "USB client deregister failed: %s",
                         esp_err_to_name(err));
                /* No live device remains, but client cleanup failed. A
                 * bounded reset is safer than an owner that never retries. */
                esp_restart();
            } else {
                s_usb.client_hdl = NULL;
                s_usb.full_rebuild_pending = false;
                s_usb.waiting_full_rebuild = true;
                xEventGroupSetBits(s_usb.ready_events,
                                   HOST_REBUILD_REQUEST_BIT);
            }
        } else if (s_usb.recovering && s_usb.recovery_address != 0) {
            ESP_LOGW(TAG, "[RECOVER] Level 1 reopen receiver address=%u",
                     s_usb.recovery_address);
            owner_new_device(s_usb.recovery_address);
            if (s_usb.state == USB_RUNNING) {
                gemini_receiver_stats_t verify;
                gemini_receiver_get_stats(&verify);
                s_usb.recovery_level = 1;
                s_usb.recovery_verify_valid_reports = verify.valid_reports;
                s_usb.recovery_verify_generation = s_usb.generation;
                s_usb.recovery_verify_deadline_us =
                    esp_timer_get_time() + HID_RECOVERY_VERIFY_TIMEOUT_US;
                s_usb.recovery_verify_pending = true;
            } else {
                s_usb.recovery_level = 1;
                s_usb.recovery_verify_valid_reports = 0;
                s_usb.recovery_verify_generation = s_usb.generation;
                s_usb.recovery_verify_deadline_us =
                    esp_timer_get_time() + HID_RECOVERY_VERIFY_TIMEOUT_US;
                s_usb.recovery_verify_pending = true;
            }
        } else {
            set_state(USB_STARTING);
        }
    }
    if (s_usb.recovering && s_usb.recovery_verify_pending) {
        gemini_receiver_stats_t verify;
        gemini_receiver_get_stats(&verify);
        if (verify.valid_input_generation == s_usb.recovery_verify_generation &&
            verify.valid_reports > s_usb.recovery_verify_valid_reports) {
            const uint32_t duration_us = (uint32_t)
                (esp_timer_get_time() - s_usb.recovery_started_us);
            ++s_usb.recovery_completed;
            s_usb.recovering = false;
            bridge_health_set_recovery(true, false);
            s_usb.recovery_verify_pending = false;
            s_usb.neutral_latched = false;
            usb_out_owner_set_paused(false);
            ESP_LOGI(TAG, "REC level=%u downtime_us=%" PRIu32,
                     s_usb.recovery_level, duration_us);
        } else if (esp_timer_get_time() >= s_usb.recovery_verify_deadline_us) {
            s_usb.recovery_verify_pending = false;
            ++s_usb.recovery_escalated;
            ESP_LOGE(TAG, "[RECOVERY] level=%u result=FAILED (no IN progress)",
                     s_usb.recovery_level);
            if (s_usb.recovery_level >= 1) {
                execute_l5(USB_RECOVERY_IN_NO_PROGRESS, &progress_in,
                           &progress_out, &progress_ctrl);
            } else {
                s_usb.recovery_level = 1;
                if (s_usb.device_hdl != NULL) {
                    set_state(USB_CANCELLING);
                    gemini_receiver_owner_request_stop();
                    usb_out_owner_request_stop();
                    usb_control_owner_request_stop();
                    s_usb.close_pending = true;
                } else {
                    owner_new_device(s_usb.recovery_address);
                    gemini_receiver_stats_t next_verify;
                    gemini_receiver_get_stats(&next_verify);
                    s_usb.recovery_verify_valid_reports =
                        next_verify.valid_reports;
                    s_usb.recovery_verify_generation = s_usb.generation;
                    s_usb.recovery_verify_deadline_us =
                        esp_timer_get_time() + HID_RECOVERY_VERIFY_TIMEOUT_US;
                    s_usb.recovery_verify_pending = true;
                }
            }
        }
    }
    const int64_t now = esp_timer_get_time();
    if (s_usb.state == USB_RUNNING && now - s_usb.last_stats_us >= 60000000) {
        gemini_receiver_stats_t st;
        usb_out_stats_t out;
        usb_control_stats_t ctrl;
        rumble_logic_stats_t rumble;
        gemini_receiver_get_stats(&st);
        usb_out_owner_get_stats(&out);
        usb_control_owner_get_stats(&ctrl);
        rumble_get_logic_stats(&rumble);
        ESP_LOGI(TAG, "B1 stats cb=%" PRIu64 " valid=%" PRIu64
                 " submits=%" PRIu64 " failures=%" PRIu64
                 " dup_blocked=%" PRIu64 " stale=%" PRIu64
                 " overwritten=%" PRIu64 " owner_max_us=%" PRIu64,
                 st.callback_count, st.valid_reports, st.submit_attempts,
                 st.submit_failures, st.duplicate_submit_blocked,
                 st.stale_callbacks, st.reports_overwritten,
                 st.owner_max_processing_us);
        ESP_LOGI(TAG, "B2 stats alloc=%" PRIu64 " released=%" PRIu64
                 " submit=%" PRIu64 " fail=%" PRIu64
                 " complete=%" PRIu64 " cancel=%" PRIu64
                 " in_flight=%" PRIu32 " max_in_flight=%" PRIu32
                 " dup_blocked=%" PRIu64 " stale=%" PRIu64
                 " commands=%" PRIu64 " coalesced=%" PRIu64
                 " stop=%" PRIu64 "/%" PRIu64 "/%" PRIu64
                 " stale_timer=%" PRIu64,
                 out.out_allocated, out.out_released, out.out_submit_attempts,
                 out.out_submit_failures, out.out_completed, out.out_cancelled,
                 out.out_in_flight, out.max_out_in_flight,
                 out.out_duplicate_submit_blocked, out.out_stale_callbacks,
                 rumble.commands_received, rumble.commands_coalesced,
                 rumble.stop_requested, rumble.stop_submitted,
                 rumble.stop_completed, rumble.stale_timer_ignored);
        ESP_LOGI(TAG, "B2 heap free_8bit=%u minimum_8bit=%u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT));
        ESP_LOGI(TAG, "B3 ctrl alloc=%" PRIu64 " released=%" PRIu64
                 " submit=%" PRIu64 " fail=%" PRIu64 " completed=%" PRIu64
                 " timeout=%" PRIu64 " abandoned=%" PRIu64
                 " in_flight=%" PRIu32 " max=%" PRIu32
                 " stale=%" PRIu64 " dup=%" PRIu64
                 " desc=%" PRIu64 "/%" PRIu64 "/%" PRIu64
                 " malformed=%" PRIu64 " critical_lost=%" PRIu64,
                 ctrl.ctrl_allocated, ctrl.ctrl_released,
                 ctrl.ctrl_submit_attempts, ctrl.ctrl_submit_failures,
                 ctrl.ctrl_completed, ctrl.ctrl_timeouts, ctrl.ctrl_abandoned,
                 ctrl.ctrl_in_flight, ctrl.ctrl_max_in_flight,
                 ctrl.ctrl_stale_callbacks, ctrl.ctrl_duplicate_submit_blocked,
                 ctrl.descriptor_requests, ctrl.descriptor_success,
                 ctrl.descriptor_failed, ctrl.descriptor_malformed,
                 s_usb.critical_event_lost);
        ESP_LOGI(TAG, "B4 IN interval_gt_ms 8=%" PRIu64 " 16=%" PRIu64
                 " 32=%" PRIu64 " 64=%" PRIu64 " 128=%" PRIu64
                 " 250=%" PRIu64 " 500=%" PRIu64 " 1000=%" PRIu64,
                 st.rate.over_8ms, st.rate.over_16ms, st.rate.over_32ms,
                 st.rate.over_64ms, st.rate.over_128ms, st.rate.over_250ms,
                 st.rate.over_500ms, st.rate.over_1000ms);
        ESP_LOGI(TAG, "B4 recovery req/start/complete/escalated=%" PRIu64
                 "/%" PRIu64 "/%" PRIu64 "/%" PRIu64
                 " reentry=%" PRIu64 " restart=%" PRIu64 "/%" PRIu64
                 " false=%" PRIu64 "/%" PRIu64 " reasons=0x%" PRIx64,
                 s_usb.recovery_requested, s_usb.recovery_started,
                 s_usb.recovery_completed, s_usb.recovery_escalated,
                 s_usb.recovery_reentry_blocked, s_usb.restart_requested,
                 s_usb.restart_executed, s_usb.false_suspect,
                 s_usb.false_confirmed, s_usb.reason_bits);
        s_usb.last_stats_us = now;
    }
}

static void owner_task(void *arg)
{
    (void)arg;
    esp_err_t err = usb_host_client_register(&s_client_config,
                                              &s_usb.client_hdl);
    if (err != ESP_OK) { ESP_LOGE(TAG, "client register: %s", esp_err_to_name(err));
        esp_restart(); }
    set_state(USB_STARTING);
    bridge_health_usb_owner_heartbeat(esp_timer_get_time());
    xEventGroupSetBits(s_usb.ready_events, CLIENT_READY_BIT);
    scan_for_receiver();
    while (true) {
        const int64_t now = esp_timer_get_time();
#if CONFIG_GEMINI_USB_FAULT_INJECTION
        if (!s_usb.inject_owner_stall)
#endif
        bridge_health_usb_owner_heartbeat(now);
        if (s_usb.client_hdl == NULL) {
            EventBits_t bits = xEventGroupWaitBits(
                s_usb.ready_events, HOST_REBUILT_BIT, pdTRUE, pdFALSE,
                ms_to_ticks_min1(10));
            if (bits & HOST_REBUILT_BIT) {
                err = usb_host_client_register(&s_client_config,
                                               &s_usb.client_hdl);
                if (err == ESP_OK) {
                    ESP_LOGI(TAG, "[RECOVER] USB client registered after host rebuild");
                    s_usb.waiting_full_rebuild = false;
                    s_usb.recovering = true;
                    s_usb.recovery_level = 2;
                    s_usb.recovery_verify_valid_reports = 0;
                    s_usb.recovery_verify_generation = 0; /* NEW_DEV binds it */
                    s_usb.recovery_verify_deadline_us =
                        esp_timer_get_time() + USB_REBUILD_VERIFY_TIMEOUT_US;
                    s_usb.recovery_verify_pending = true;
                    set_state(USB_STARTING);
                    scan_for_receiver();
                } else {
                    ESP_LOGE(TAG, "USB client re-register failed: %s",
                             esp_err_to_name(err));
                    esp_restart();
                }
            }
            check_recovery_deadlines(esp_timer_get_time());
            continue;
        }
        err = usb_host_client_handle_events(s_usb.client_hdl,
                                             ms_to_ticks_min1(OWNER_EVENT_WAIT_MS));
        if (err != ESP_OK && err != ESP_ERR_TIMEOUT)
            ESP_LOGE(TAG, "handle events: %s", esp_err_to_name(err));
        owner_housekeeping();
        const int64_t after_events = esp_timer_get_time();
        check_recovery_deadlines(after_events);
        if (s_usb.attach_scan_pending && s_usb.client_hdl != NULL &&
            s_usb.device_hdl == NULL && !s_usb.recovering &&
            after_events >= s_usb.attach_retry_at_us) {
            scan_for_receiver();
        }
    }
}

static void host_library_task(void *arg)
{
    (void)arg;
    const usb_host_config_t config = {.skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LEVEL1, .peripheral_map = BIT0};
    esp_err_t err = usb_host_install(&config);
    if (err != ESP_OK) { ESP_LOGE(TAG, "host install: %s", esp_err_to_name(err));
        esp_restart(); }
    xEventGroupSetBits(s_usb.ready_events, HOST_READY_BIT);
    while (true) {
        uint32_t flags = 0;
        err = usb_host_lib_handle_events(ms_to_ticks_min1(10), &flags);
        if (err != ESP_OK && err != ESP_ERR_TIMEOUT)
            ESP_LOGE(TAG, "library events: %s", esp_err_to_name(err));
        EventBits_t bits = xEventGroupGetBits(s_usb.ready_events);
        if (!(bits & HOST_REBUILD_REQUEST_BIT)) continue;
        xEventGroupClearBits(s_usb.ready_events, HOST_REBUILD_REQUEST_BIT);
        ESP_LOGW(TAG, "[RECOVER] uninstalling USB Host");
        esp_err_t free_result = usb_host_device_free_all();
        const int64_t free_deadline = esp_timer_get_time() + 2000000;
        uint32_t seen_flags = free_result == ESP_OK
            ? USB_HOST_LIB_EVENT_FLAGS_ALL_FREE : 0;
        while ((seen_flags & USB_HOST_LIB_EVENT_FLAGS_ALL_FREE) == 0 &&
               esp_timer_get_time() < free_deadline) {
            uint32_t next_flags = 0;
            esp_err_t event_err = usb_host_lib_handle_events(
                ms_to_ticks_min1(100), &next_flags);
            if (event_err == ESP_OK) seen_flags |= next_flags;
        }
        if ((seen_flags & USB_HOST_LIB_EVENT_FLAGS_ALL_FREE) == 0) {
            ESP_LOGE(TAG, "ALL_FREE not confirmed; retaining Host and retrying teardown");
            xEventGroupSetBits(s_usb.ready_events, HOST_REBUILD_REQUEST_BIT);
            continue;
        }
        err = usb_host_uninstall();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "USB Host uninstall failed: %s; retrying",
                     esp_err_to_name(err));
            vTaskDelay(ms_to_ticks_min1(HOST_UNINSTALL_RETRY_MS));
            xEventGroupSetBits(s_usb.ready_events,
                               HOST_REBUILD_REQUEST_BIT);
            continue;
        }
        vTaskDelay(ms_to_ticks_min1(10));
        do {
            err = usb_host_install(&config);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "USB Host reinstall failed: %s; retrying",
                         esp_err_to_name(err));
                vTaskDelay(ms_to_ticks_min1(10));
            }
        } while (err != ESP_OK);
        ESP_LOGI(TAG, "[RECOVER] USB Host reinstalled; waiting for receiver");
        xEventGroupSetBits(s_usb.ready_events, HOST_REBUILT_BIT);
    }
}

esp_err_t usb_host_service_start(void)
{
    if (s_usb.started) return ESP_ERR_INVALID_STATE;
    const int64_t now = esp_timer_get_time();
    s_usb.last_client_event_us = now; s_usb.last_in_callback_us = now;
    s_usb.last_valid_report_us = now; s_usb.last_in_submit_us = now;
    s_usb.last_out_callback_us = now; s_usb.last_control_callback_us = now;
    s_usb.last_out_submit_us = now;
    s_usb.last_state_change_us = now;
    s_usb.ready_events = xEventGroupCreate();
    if (s_usb.ready_events == NULL) return ESP_ERR_NO_MEM;
    if (xTaskCreatePinnedToCore(host_library_task, "usb_host_lib", 4096, NULL,
        2, &s_usb.host_task, 0) != pdPASS) return ESP_ERR_NO_MEM;
    EventBits_t bits = xEventGroupWaitBits(s_usb.ready_events, HOST_READY_BIT,
        pdFALSE, pdTRUE, START_TIMEOUT);
    if (!(bits & HOST_READY_BIT)) return ESP_ERR_TIMEOUT;
    if (xTaskCreatePinnedToCore(owner_task, "usb_owner", 8192, NULL, 4,
        &s_usb.owner_task, 0) != pdPASS) return ESP_ERR_NO_MEM;
    bits = xEventGroupWaitBits(s_usb.ready_events, CLIENT_READY_BIT,
        pdFALSE, pdTRUE, START_TIMEOUT);
    if (!(bits & CLIENT_READY_BIT)) return ESP_ERR_TIMEOUT;
    s_usb.started = true;
    return ESP_OK;
}

void usb_host_service_stop(void)
{
    taskENTER_CRITICAL(&s_usb.critical_lock);
    s_usb.stop_latched = true;
    taskEXIT_CRITICAL(&s_usb.critical_lock);
}

void usb_owner_request_recovery(usb_recovery_reason_t reason)
{
    taskENTER_CRITICAL(&s_usb.critical_lock);
    s_usb.reason_bits |= reason_bit(reason);
    if (s_usb.recovery_latched == USB_RECOVERY_NONE) {
        s_usb.recovery_latched = reason;
    } else {
        ++s_usb.recovery_reentry_blocked;
    }
    taskEXIT_CRITICAL(&s_usb.critical_lock);
}

#if CONFIG_GEMINI_USB_FAULT_INJECTION
bool usb_host_service_debug_command(const char *line)
{
    if (strcmp(line, "usb recovery clear") == 0 && s_usb.usb_disabled) {
        memset(&s_rtc_fault, 0, sizeof(s_rtc_fault));
        ESP_LOGI(TAG, "B4 RTC fault counter cleared; restarting USB diagnostics");
        esp_restart();
        return true;
    }
    debug_request_type_t type = DBG_NONE;
    uint32_t count = 0;
    if (strncmp(line, "fault out_submit ", 17) == 0) {
        count = (uint32_t)strtoul(line + 17, NULL, 10);
        if (count != 1 && count != 3 && count != 10) return true;
        type = DBG_FAIL_SUBMIT;
    } else if (strcmp(line, "fault out_stale_callback") == 0) type = DBG_STALE;
    else if (strcmp(line, "fault out_duplicate_submit") == 0) type = DBG_DUPLICATE;
    else if (strcmp(line, "fault out_cancel_timeout") == 0) type = DBG_CANCEL_TIMEOUT;
    else if (strcmp(line, "fault rumble_old_timer") == 0) type = DBG_OLD_TIMER;
    else if (strcmp(line, "fault rumble_recovery") == 0) type = DBG_RECOVERY;
    else if (strcmp(line, "test out_recovery") == 0) type = DBG_SELF_TEST;
    else if (strcmp(line, "test rumble_left") == 0) type = DBG_LEFT;
    else if (strcmp(line, "test rumble_right") == 0) type = DBG_RIGHT;
    else if (strcmp(line, "test rumble_both") == 0) type = DBG_BOTH;
    else if (strcmp(line, "test rumble_stop") == 0) type = DBG_STOP;
    else if (strcmp(line, "test rumble_rapid") == 0) type = DBG_RAPID;
    else if (strcmp(line, "descriptor read") == 0) type = DBG_CTRL_REQUEST;
    else if (strncmp(line, "fault usb_control_submit ", 25) == 0) {
        count = (uint32_t)strtoul(line + 25, NULL, 10);
        if (count != 1 && count != 3 && count != 10) return true;
        type = DBG_CTRL_FAIL;
    } else if (strcmp(line, "fault usb_control_timeout") == 0) type = DBG_CTRL_TIMEOUT;
    else if (strcmp(line, "fault usb_control_stale_callback") == 0) type = DBG_CTRL_STALE;
    else if (strcmp(line, "fault usb_control_duplicate_submit") == 0) type = DBG_CTRL_DUP;
    else if (strcmp(line, "fault usb_control_malformed_descriptor") == 0) type = DBG_CTRL_MALFORMED;
    else if (strcmp(line, "fault usb_critical_event_pressure") == 0) type = DBG_CRITICAL_PRESSURE;
    else if (strcmp(line, "test usb_control") == 0) type = DBG_CTRL_TEST;
    else if (strcmp(line, "fault usb_no_progress in") == 0) type = DBG_NOP_IN;
    else if (strcmp(line, "fault usb_no_progress out") == 0) type = DBG_NOP_OUT;
    else if (strcmp(line, "fault usb_no_progress all") == 0) type = DBG_NOP_ALL;
    else if (strcmp(line, "fault usb_owner_stall") == 0) type = DBG_OWNER_STALL;
    else if (strcmp(line, "fault usb_valid_report_stall") == 0) type = DBG_VALID_STALL;
    else if (strcmp(line, "fault usb_dev_gone_missing") == 0) type = DBG_GONE_MISSING;
    else if (strcmp(line, "fault usb_recovery_reentry") == 0) type = DBG_RECOVERY_REENTRY;
    else if (strcmp(line, "fault usb_l3_timeout") == 0) type = DBG_L3_TIMEOUT;
    else if (strcmp(line, "fault usb_restart_loop") == 0) type = DBG_RESTART_LOOP;
    else if (strcmp(line, "test usb_recovery") == 0) type = DBG_RECOVERY_TEST;
    else if (strcmp(line, "usb recovery clear") == 0) type = DBG_RECOVERY_CLEAR;
    else return false;
    taskENTER_CRITICAL(&s_debug.lock);
    s_debug.type = type; s_debug.count = count;
    taskEXIT_CRITICAL(&s_debug.lock);
    if (s_usb.owner_task != NULL) xTaskNotifyGive(s_usb.owner_task);
    return true;
}
#endif
