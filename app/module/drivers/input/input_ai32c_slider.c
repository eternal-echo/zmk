/*
 * Copyright (c) 2026 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * AI32C 3-Zone Capacitive Touch Slider Zephyr Input Driver (Simplified 4-Gesture Edition)
 *
 * Hardware encoding (TO1 = GPIO5, TO2 = GPIO4, active-low with pull-up):
 *   (TO1=LOW,  TO2=LOW)  -> Zone 1 (Top, near DIP switch)
 *   (TO1=LOW,  TO2=HIGH) -> Zone 2 (Middle)
 *   (TO1=HIGH, TO2=LOW)  -> Zone 3 (Bottom)
 *   (TO1=HIGH, TO2=HIGH) -> Zone 0 (Idle / Released)
 *
 * Clean, zero-ambiguity gesture set:
 *   1. Swipe Up   (last_zone < start_zone)        -> swipe_up_code   (Brightness +)
 *   2. Swipe Down (last_zone > start_zone)        -> swipe_down_code (Brightness -)
 *   3. Double Tap (two quick taps <= double_tap_ms)-> tap_code       (Cycle Lighting Mode)
 *   4. Long Press Top (>= long_press_ms on Zone 1)-> Lock / Unlock slider
 *   Single accidental tap is intentionally ignored.
 */

#define DT_DRV_COMPAT ai32c_touch_slider

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/device.h>

#include <drivers/ai32c_slider.h>

LOG_MODULE_REGISTER(ai32c_slider, CONFIG_INPUT_LOG_LEVEL);

enum slider_fsm_state {
    SLIDER_IDLE = 0,
    SLIDER_ACTIVE,
    SLIDER_CONSUMED,
};

struct ai32c_slider_config {
    struct gpio_dt_spec to1;
    struct gpio_dt_spec to2;
    uint16_t debounce_ms;
    uint16_t long_press_ms;
    uint16_t hold_repeat_delay_ms;
    uint16_t repeat_period_ms;
    uint16_t tap_ms;
    uint16_t double_tap_ms;
    bool top_long_press_toggles_lock;
    uint16_t tap_code;
    uint16_t swipe_up_code;
    uint16_t swipe_down_code;
    uint16_t hold_up_code;
    uint16_t hold_down_code;
    uint16_t long_top_code;
    uint16_t long_mid_code;
    uint16_t long_bot_code;
};

struct ai32c_slider_data {
    const struct device *dev;
    struct gpio_callback cb_to1;
    struct gpio_callback cb_to2;
    struct k_work_delayable debounce_work;
    struct k_work_delayable hold_work;
    struct k_work_delayable release_work;

    enum slider_fsm_state fsm;
    uint8_t current_zone;
    uint8_t start_zone;
    uint8_t last_zone;
    bool moved;
    bool enabled;
    bool suspended;
    int64_t last_tap_ms;
    uint16_t active_key_code;
    bool key_pressed;
    uint32_t event_count;

    /* Runtime-tunable timings */
    uint16_t debounce_ms;
    uint16_t long_press_ms;
    uint16_t hold_repeat_delay_ms;
    uint16_t repeat_period_ms;
    uint16_t double_tap_ms;
};

static uint8_t read_raw_zone(const struct ai32c_slider_config *cfg) {
    int t1 = gpio_pin_get_dt(&cfg->to1);
    int t2 = gpio_pin_get_dt(&cfg->to2);

    if (t1 < 0 || t2 < 0) {
        return AI32C_ZONE_NONE;
    }

    /* With GPIO_ACTIVE_LOW in DT, get_dt() == 1 means pin is physically LOW */
    if (t1 && t2) {
        return AI32C_ZONE_TOP;
    } else if (t1 && !t2) {
        return AI32C_ZONE_MID;
    } else if (!t1 && t2) {
        return AI32C_ZONE_BOT;
    }
    return AI32C_ZONE_NONE;
}

static void release_active_key(struct ai32c_slider_data *data) {
    if (data->key_pressed) {
        data->key_pressed = false;
        input_report_key(data->dev, data->active_key_code, 0, true, K_NO_WAIT);
    }
}

static void emit_gesture_tap(struct ai32c_slider_data *data, uint16_t code) {
    const struct ai32c_slider_config *cfg = data->dev->config;

    k_work_cancel_delayable(&data->release_work);
    release_active_key(data);

    data->active_key_code = code;
    data->key_pressed = true;
    data->event_count++;

    LOG_INF("AI32C slider gesture -> key_code=%u (count=%u)", code, data->event_count);
    input_report_key(data->dev, code, 1, true, K_NO_WAIT);
    k_work_reschedule(&data->release_work, K_MSEC(cfg->tap_ms));
}

static void release_work_handler(struct k_work *work) {
    struct k_work_delayable *dwork = k_work_delayable_from_work(work);
    struct ai32c_slider_data *data = CONTAINER_OF(dwork, struct ai32c_slider_data, release_work);

    release_active_key(data);
}

static void hold_work_handler(struct k_work *work) {
    struct k_work_delayable *dwork = k_work_delayable_from_work(work);
    struct ai32c_slider_data *data = CONTAINER_OF(dwork, struct ai32c_slider_data, hold_work);
    const struct ai32c_slider_config *cfg = data->dev->config;

    if (data->fsm != SLIDER_ACTIVE) {
        return;
    }

    if (data->current_zone == AI32C_ZONE_TOP && !data->moved && cfg->top_long_press_toggles_lock) {
        data->enabled = !data->enabled;
        data->fsm = SLIDER_CONSUMED;
        data->last_tap_ms = 0;
        LOG_INF("AI32C touch slider %s (top long press)", data->enabled ? "UNLOCKED" : "LOCKED");
    }
}

static void process_zone_transition(struct ai32c_slider_data *data, uint8_t zone) {
    const struct ai32c_slider_config *cfg = data->dev->config;

    if (zone == data->current_zone) {
        return;
    }

    LOG_DBG("Slider zone %u -> %u (fsm=%d, start=%u, last=%u)", data->current_zone, zone,
            data->fsm, data->start_zone, data->last_zone);
    data->current_zone = zone;

    if (zone == AI32C_ZONE_NONE) {
        k_work_cancel_delayable(&data->hold_work);

        if (data->enabled && data->fsm == SLIDER_ACTIVE) {
            if (data->last_zone < data->start_zone) {
                /* Swipe Up: 3->2, 3->1, or 2->1 */
                data->last_tap_ms = 0;
                emit_gesture_tap(data, cfg->swipe_up_code);
            } else if (data->last_zone > data->start_zone) {
                /* Swipe Down: 1->2, 1->3, or 2->3 */
                data->last_tap_ms = 0;
                emit_gesture_tap(data, cfg->swipe_down_code);
            } else {
                /* Stationary tap: require double-tap within double_tap_ms to prevent misfires */
                int64_t now = k_uptime_get();
                if (data->last_tap_ms > 0 && (now - data->last_tap_ms) <= data->double_tap_ms) {
                    data->last_tap_ms = 0;
                    emit_gesture_tap(data, cfg->tap_code);
                } else {
                    data->last_tap_ms = now;
                }
            }
        }

        data->fsm = SLIDER_IDLE;
        data->start_zone = AI32C_ZONE_NONE;
        data->last_zone = AI32C_ZONE_NONE;
        data->moved = false;
        return;
    }

    if (data->fsm == SLIDER_IDLE) {
        data->fsm = SLIDER_ACTIVE;
        data->start_zone = zone;
        data->last_zone = zone;
        data->moved = false;

        if (zone == AI32C_ZONE_TOP && cfg->top_long_press_toggles_lock) {
            k_work_reschedule(&data->hold_work, K_MSEC(data->long_press_ms));
        }
        return;
    }

    /* Finger moved across zones */
    if (zone != data->start_zone) {
        data->moved = true;
        k_work_cancel_delayable(&data->hold_work);
    }
    data->last_zone = zone;
}

static void debounce_work_handler(struct k_work *work) {
    struct k_work_delayable *dwork = k_work_delayable_from_work(work);
    struct ai32c_slider_data *data = CONTAINER_OF(dwork, struct ai32c_slider_data, debounce_work);
    const struct ai32c_slider_config *cfg = data->dev->config;

    if (data->suspended) {
        return;
    }

    uint8_t zone = read_raw_zone(cfg);
    process_zone_transition(data, zone);
}

static void slider_to1_isr(const struct device *port, struct gpio_callback *cb, uint32_t pins) {
    ARG_UNUSED(port);
    ARG_UNUSED(pins);
    struct ai32c_slider_data *data = CONTAINER_OF(cb, struct ai32c_slider_data, cb_to1);

    k_work_reschedule(&data->debounce_work, K_MSEC(data->debounce_ms));
}

static void slider_to2_isr(const struct device *port, struct gpio_callback *cb, uint32_t pins) {
    ARG_UNUSED(port);
    ARG_UNUSED(pins);
    struct ai32c_slider_data *data = CONTAINER_OF(cb, struct ai32c_slider_data, cb_to2);

    k_work_reschedule(&data->debounce_work, K_MSEC(data->debounce_ms));
}

static int slider_configure_interrupts(const struct device *dev, bool enable) {
    const struct ai32c_slider_config *cfg = dev->config;
    gpio_flags_t flags = enable ? GPIO_INT_EDGE_BOTH : GPIO_INT_DISABLE;
    int ret;

    ret = gpio_pin_interrupt_configure_dt(&cfg->to1, flags);
    if (ret < 0) {
        return ret;
    }
    return gpio_pin_interrupt_configure_dt(&cfg->to2, flags);
}

/* Public control & diagnostic API */

int ai32c_slider_set_enabled(const struct device *dev, bool enabled) {
    if (!dev || !device_is_ready(dev)) {
        return -ENODEV;
    }
    struct ai32c_slider_data *data = dev->data;
    data->enabled = enabled;
    return 0;
}

bool ai32c_slider_is_enabled(const struct device *dev) {
    if (!dev || !device_is_ready(dev)) {
        return false;
    }
    struct ai32c_slider_data *data = dev->data;
    return data->enabled;
}

int ai32c_slider_get_status(const struct device *dev, struct ai32c_slider_status *status) {
    if (!dev || !device_is_ready(dev) || !status) {
        return -EINVAL;
    }
    struct ai32c_slider_data *data = dev->data;
    const struct ai32c_slider_config *cfg = dev->config;

    status->enabled = data->enabled;
    status->current_zone = read_raw_zone(cfg);
    status->state = (uint8_t)data->fsm;
    status->event_count = data->event_count;
    status->debounce_ms = data->debounce_ms;
    status->long_press_ms = data->long_press_ms;
    status->hold_repeat_delay_ms = data->double_tap_ms;
    status->repeat_period_ms = data->repeat_period_ms;
    return 0;
}

int ai32c_slider_set_timings(const struct device *dev, uint16_t debounce_ms,
                             uint16_t long_press_ms, uint16_t hold_repeat_delay_ms,
                             uint16_t repeat_period_ms) {
    if (!dev || !device_is_ready(dev)) {
        return -ENODEV;
    }
    struct ai32c_slider_data *data = dev->data;

    if (debounce_ms > 0) {
        data->debounce_ms = debounce_ms;
    }
    if (long_press_ms > 0) {
        data->long_press_ms = long_press_ms;
    }
    if (hold_repeat_delay_ms > 0) {
        data->double_tap_ms = hold_repeat_delay_ms;
    }
    if (repeat_period_ms > 0) {
        data->repeat_period_ms = repeat_period_ms;
    }
    return 0;
}

int ai32c_slider_inject_code(const struct device *dev, uint16_t key_code) {
    if (!dev || !device_is_ready(dev)) {
        return -ENODEV;
    }
    struct ai32c_slider_data *data = dev->data;
    emit_gesture_tap(data, key_code);
    return 0;
}

#ifdef CONFIG_PM_DEVICE
static int ai32c_slider_pm_action(const struct device *dev, enum pm_device_action action) {
    struct ai32c_slider_data *data = dev->data;

    switch (action) {
    case PM_DEVICE_ACTION_SUSPEND:
        data->suspended = true;
        k_work_cancel_delayable(&data->debounce_work);
        k_work_cancel_delayable(&data->hold_work);
        k_work_cancel_delayable(&data->release_work);
        release_active_key(data);
        return slider_configure_interrupts(dev, false);

    case PM_DEVICE_ACTION_RESUME:
        data->suspended = false;
        data->fsm = SLIDER_IDLE;
        data->current_zone = AI32C_ZONE_NONE;
        data->start_zone = AI32C_ZONE_NONE;
        data->last_zone = AI32C_ZONE_NONE;
        data->moved = false;
        data->last_tap_ms = 0;
        return slider_configure_interrupts(dev, true);

    default:
        return -ENOTSUP;
    }
}
#endif

static int ai32c_slider_init(const struct device *dev) {
    const struct ai32c_slider_config *cfg = dev->config;
    struct ai32c_slider_data *data = dev->data;
    int ret;

    if (!gpio_is_ready_dt(&cfg->to1) || !gpio_is_ready_dt(&cfg->to2)) {
        LOG_ERR("AI32C slider GPIO ports not ready");
        return -ENODEV;
    }

    data->dev = dev;
    data->enabled = true;
    data->fsm = SLIDER_IDLE;
    data->current_zone = AI32C_ZONE_NONE;
    data->start_zone = AI32C_ZONE_NONE;
    data->last_zone = AI32C_ZONE_NONE;
    data->moved = false;
    data->last_tap_ms = 0;
    data->debounce_ms = cfg->debounce_ms;
    data->long_press_ms = cfg->long_press_ms;
    data->hold_repeat_delay_ms = cfg->hold_repeat_delay_ms;
    data->repeat_period_ms = cfg->repeat_period_ms;
    data->double_tap_ms = cfg->double_tap_ms;

    k_work_init_delayable(&data->debounce_work, debounce_work_handler);
    k_work_init_delayable(&data->hold_work, hold_work_handler);
    k_work_init_delayable(&data->release_work, release_work_handler);

    ret = gpio_pin_configure_dt(&cfg->to1, GPIO_INPUT);
    if (ret < 0) {
        LOG_ERR("Failed to configure to1 GPIO (%d)", ret);
        return ret;
    }

    ret = gpio_pin_configure_dt(&cfg->to2, GPIO_INPUT);
    if (ret < 0) {
        LOG_ERR("Failed to configure to2 GPIO (%d)", ret);
        return ret;
    }

    gpio_init_callback(&data->cb_to1, slider_to1_isr, BIT(cfg->to1.pin));
    ret = gpio_add_callback_dt(&cfg->to1, &data->cb_to1);
    if (ret < 0) {
        LOG_ERR("Failed to add to1 callback (%d)", ret);
        return ret;
    }

    gpio_init_callback(&data->cb_to2, slider_to2_isr, BIT(cfg->to2.pin));
    ret = gpio_add_callback_dt(&cfg->to2, &data->cb_to2);
    if (ret < 0) {
        LOG_ERR("Failed to add to2 callback (%d)", ret);
        return ret;
    }

    ret = slider_configure_interrupts(dev, true);
    if (ret < 0) {
        LOG_ERR("Failed to configure AI32C slider interrupts (%d)", ret);
        return ret;
    }

    LOG_INF("AI32C slider ready (to1=GPIO%u, to2=GPIO%u, debounce=%ums, dtap=%ums, lock=%ums)",
            cfg->to1.pin, cfg->to2.pin, data->debounce_ms, data->double_tap_ms,
            data->long_press_ms);
    return 0;
}

#define AI32C_SLIDER_INIT(n)                                                                       \
    static struct ai32c_slider_data ai32c_slider_data_##n;                                         \
    static const struct ai32c_slider_config ai32c_slider_cfg_##n = {                               \
        .to1 = GPIO_DT_SPEC_INST_GET(n, to1_gpios),                                                \
        .to2 = GPIO_DT_SPEC_INST_GET(n, to2_gpios),                                                \
        .debounce_ms = DT_INST_PROP(n, debounce_ms),                                               \
        .long_press_ms = DT_INST_PROP(n, long_press_ms),                                           \
        .hold_repeat_delay_ms = DT_INST_PROP(n, hold_repeat_delay_ms),                             \
        .repeat_period_ms = DT_INST_PROP(n, repeat_period_ms),                                     \
        .tap_ms = DT_INST_PROP(n, tap_ms),                                                         \
        .double_tap_ms = DT_INST_PROP(n, double_tap_ms),                                           \
        .top_long_press_toggles_lock = DT_INST_PROP(n, top_long_press_toggles_lock),               \
        .tap_code = DT_INST_PROP(n, tap_code),                                                     \
        .swipe_up_code = DT_INST_PROP(n, swipe_up_code),                                           \
        .swipe_down_code = DT_INST_PROP(n, swipe_down_code),                                       \
        .hold_up_code = DT_INST_PROP(n, hold_up_code),                                             \
        .hold_down_code = DT_INST_PROP(n, hold_down_code),                                         \
        .long_top_code = DT_INST_PROP(n, long_top_code),                                           \
        .long_mid_code = DT_INST_PROP(n, long_mid_code),                                           \
        .long_bot_code = DT_INST_PROP(n, long_bot_code),                                           \
    };                                                                                             \
    PM_DEVICE_DT_INST_DEFINE(n, ai32c_slider_pm_action);                                           \
    DEVICE_DT_INST_DEFINE(n, ai32c_slider_init, PM_DEVICE_DT_INST_GET(n),                          \
                          &ai32c_slider_data_##n, &ai32c_slider_cfg_##n, POST_KERNEL,              \
                          CONFIG_INPUT_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(AI32C_SLIDER_INIT)
