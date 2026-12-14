#include "rumble_engine.h"

#include "esp_timer.h"

typedef struct {
    portMUX_TYPE lock;
    TaskHandle_t owner;
    esp_timer_handle_t timer;
    rumble_command_t latest;
    uint32_t current_generation, current_sequence, timer_sequence;
    int64_t stop_deadline_us;
    uint32_t delivered_sequence, forced_stop_sequence;
    bool initialized, latest_valid, forced_stop, stop_delivered;
    rumble_logic_stats_t stats;
} rumble_logic_t;

static rumble_logic_t s_logic = {.lock = portMUX_INITIALIZER_UNLOCKED};

static void notify_owner(TaskHandle_t owner)
{
    if (owner != NULL) xTaskNotifyGive(owner);
}

static void stop_timer_callback(void *arg)
{
    (void)arg;
    TaskHandle_t owner = NULL;
    bool due = false;
    taskENTER_CRITICAL(&s_logic.lock);
    const int64_t now = esp_timer_get_time();
    if (s_logic.stop_deadline_us != 0 && now >= s_logic.stop_deadline_us &&
        s_logic.timer_sequence == s_logic.current_sequence) {
        s_logic.forced_stop = true;
        s_logic.stop_delivered = false;
        s_logic.forced_stop_sequence = s_logic.current_sequence;
        ++s_logic.stats.stop_requested;
        s_logic.stop_deadline_us = 0;
        due = true;
    } else if (s_logic.stop_deadline_us != 0 && now >= s_logic.stop_deadline_us) {
        ++s_logic.stats.stale_timer_ignored;
        s_logic.stop_deadline_us = 0;
    }
    if (due) owner = s_logic.owner;
    taskEXIT_CRITICAL(&s_logic.lock);
    notify_owner(owner);
}

esp_err_t rumble_engine_init(void)
{
    if (s_logic.initialized) return ESP_OK;
    const esp_timer_create_args_t args = {.callback = stop_timer_callback,
                                          .name = "rumble_stop"};
    esp_err_t err = esp_timer_create(&args, &s_logic.timer);
    if (err == ESP_OK) {
        err = esp_timer_start_periodic(s_logic.timer, 5000);
        if (err == ESP_OK) s_logic.initialized = true;
    }
    return err;
}

esp_err_t rumble_set(uint8_t left, uint8_t right, uint32_t duration_ms)
{
    if (!s_logic.initialized) {
        esp_err_t err = rumble_engine_init();
        if (err != ESP_OK) return err;
    }
    TaskHandle_t owner;
    uint32_t sequence;
    taskENTER_CRITICAL(&s_logic.lock);
    sequence = ++s_logic.current_sequence;
    if (s_logic.latest_valid) ++s_logic.stats.commands_coalesced;
    ++s_logic.stats.commands_received;
    s_logic.latest = (rumble_command_t){.left = left, .right = right,
        .duration_ms = duration_ms, .usb_generation = s_logic.current_generation,
        .sequence = sequence, .stop = left == 0 && right == 0};
    s_logic.latest_valid = true;
    if (s_logic.latest.stop) {
        s_logic.forced_stop = true;
        s_logic.stop_delivered = false;
        s_logic.forced_stop_sequence = sequence;
        ++s_logic.stats.stop_requested;
    }
    s_logic.timer_sequence = sequence;
    s_logic.stop_deadline_us =
        (duration_ms > 0 && (left != 0 || right != 0))
            ? esp_timer_get_time() + (int64_t)duration_ms * 1000
            : 0;
    owner = s_logic.owner;
    taskEXIT_CRITICAL(&s_logic.lock);
    notify_owner(owner);
    return owner != NULL ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t rumble_start(rumble_channel_t channel, uint8_t strength,
                       uint32_t duration_ms)
{
    uint8_t left = 0, right = 0;
    if (channel == RUMBLE_CHANNEL_LEFT || channel == RUMBLE_CHANNEL_BOTH)
        left = strength;
    if (channel == RUMBLE_CHANNEL_RIGHT || channel == RUMBLE_CHANNEL_BOTH)
        right = strength;
    return rumble_set(left, right, duration_ms);
}

void rumble_stop_all(void) { (void)rumble_set(0, 0, 0); }

void rumble_owner_bind(TaskHandle_t owner, uint32_t generation)
{
    taskENTER_CRITICAL(&s_logic.lock);
    s_logic.owner = owner;
    s_logic.current_generation = generation;
    s_logic.latest_valid = false;
    s_logic.forced_stop = false;
    s_logic.stop_delivered = false;
    taskEXIT_CRITICAL(&s_logic.lock);
}

void rumble_owner_unbind(uint32_t generation)
{
    taskENTER_CRITICAL(&s_logic.lock);
    if (generation == s_logic.current_generation) {
        s_logic.owner = NULL;
        s_logic.latest_valid = false;
        s_logic.forced_stop = false;
        s_logic.stop_delivered = false;
    }
    taskEXIT_CRITICAL(&s_logic.lock);
}

bool rumble_owner_take(rumble_command_t *out)
{
    bool ready = false;
    taskENTER_CRITICAL(&s_logic.lock);
    if (s_logic.forced_stop && !s_logic.stop_delivered) {
        *out = (rumble_command_t){.usb_generation = s_logic.current_generation,
            .sequence = s_logic.forced_stop_sequence, .stop = true};
        s_logic.stop_delivered = true;
        s_logic.delivered_sequence = s_logic.forced_stop_sequence;
        ready = true;
    } else if (!s_logic.forced_stop && s_logic.latest_valid &&
               s_logic.latest.sequence != s_logic.delivered_sequence) {
        *out = s_logic.latest;
        s_logic.delivered_sequence = s_logic.latest.sequence;
        ready = true;
    }
    taskEXIT_CRITICAL(&s_logic.lock);
    return ready;
}

void rumble_owner_stop_submitted(uint32_t sequence)
{
    taskENTER_CRITICAL(&s_logic.lock);
    if (s_logic.forced_stop && sequence == s_logic.forced_stop_sequence)
        ++s_logic.stats.stop_submitted;
    taskEXIT_CRITICAL(&s_logic.lock);
}

void rumble_owner_stop_completed(uint32_t sequence)
{
    TaskHandle_t owner = NULL;
    taskENTER_CRITICAL(&s_logic.lock);
    if (s_logic.forced_stop && sequence == s_logic.forced_stop_sequence) {
        s_logic.forced_stop = false;
        s_logic.stop_delivered = false;
        ++s_logic.stats.stop_completed;
        owner = s_logic.owner;
    }
    taskEXIT_CRITICAL(&s_logic.lock);
    notify_owner(owner);
}

void rumble_owner_usb_lifecycle_end(uint32_t generation)
{
    taskENTER_CRITICAL(&s_logic.lock);
    if (generation == s_logic.current_generation) {
        s_logic.latest_valid = false;
        s_logic.forced_stop = false;
        s_logic.stop_delivered = false;
        s_logic.stop_deadline_us = 0;
    }
    taskEXIT_CRITICAL(&s_logic.lock);
}

void rumble_get_logic_stats(rumble_logic_stats_t *out)
{ if (out != NULL) { taskENTER_CRITICAL(&s_logic.lock); *out = s_logic.stats;
                     taskEXIT_CRITICAL(&s_logic.lock); } }

#if CONFIG_GEMINI_USB_FAULT_INJECTION
void rumble_debug_inject_old_timer(void)
{
    taskENTER_CRITICAL(&s_logic.lock);
    s_logic.timer_sequence = s_logic.current_sequence - 1U;
    s_logic.stop_deadline_us = esp_timer_get_time();
    taskEXIT_CRITICAL(&s_logic.lock);
    stop_timer_callback(NULL);
}
#endif
