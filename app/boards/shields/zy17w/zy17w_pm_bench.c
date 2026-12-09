/*
 * Copyright (c) 2026 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * ZY-17W Power Management, USB/Battery Policy Supervisor, RTC Residency Monitor
 * & Cordless Multimeter Power Bench (Modes 0..8)
 */

#include <stdlib.h>
#include <string.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/init.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/device.h>
#include <zephyr/sys/reboot.h>

#if IS_ENABLED(CONFIG_SHELL)
#include <zephyr/shell/shell.h>
#endif

#if IS_ENABLED(CONFIG_SOC_SERIES_ESP32C3)
#include <esp_attr.h>
#include <esp_sleep.h>
#include <hal/gpio_ll.h>
#include <soc/gpio_struct.h>
#include <soc/usb_serial_jtag_struct.h>
#endif

#include <drivers/ai32c_slider.h>
#include <drivers/behavior.h>

#include <dt-bindings/zmk/radial.h>
#include <dt-bindings/zmk/zy17w_power.h>

#include <zmk/activity.h>
#include <zmk/behavior.h>
#include <zmk/ble.h>
#include <zmk/endpoints.h>
#include <zmk/event_manager.h>
#include <zmk/events/activity_state_changed.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/events/sensor_event.h>
#include <zmk/hid.h>
#include <zmk/keymap.h>
#include <zmk/pm.h>

#if IS_ENABLED(CONFIG_ZMK_STUDIO)
#include <zmk/studio/core.h>
#endif

#include "zy17w_lighting.h"

LOG_MODULE_REGISTER(zy17w_bench, CONFIG_ZMK_LOG_LEVEL);

/* =========================================================================
 * Hardware pin references (ZY-17W ESP32-C3)
 * ========================================================================= */
static const uint8_t zy17w_row_drive_pins[] = {6, 7, 8, 9, 10};
static const uint8_t zy17w_col_sense_pins[] = {0, 1, 2, 3};
static const uint8_t zy17w_touch_pins[] = {4, 5};
#define ZY17W_POW_PIN 21

#define USB_IDLE_LED_OFF_SEC 300U    /* 5 min idle LED off when on USB */
#define BATTERY_IDLE_LED_OFF_SEC 30U /* 30 s idle LED off when on Battery */
#define BATTERY_AUTO_SLEEP_SEC 1200U /* 20 min auto deep sleep on Battery */

enum zy17w_pwr_policy_mode {
    ZY_POLICY_AUTO = 0,
    ZY_POLICY_FORCE_USB = 1,
    ZY_POLICY_FORCE_BATTERY = 2,
};

/* =========================================================================
 * Cross-Deep-Sleep RTC Retained Residency Monitor
 * ========================================================================= */
#define ZY17W_RTC_MAGIC 0x5A593137U

struct zy17w_rtc_stats {
    uint32_t magic;
    uint32_t cold_boots;
    uint32_t sleep_wakes;
    uint32_t sec_usb_host;
    uint32_t sec_battery;
    uint32_t sec_rgb_on;
    uint32_t sec_dark_active;
    uint32_t sec_dark_idle;
};

#if IS_ENABLED(CONFIG_SOC_SERIES_ESP32C3)
static RTC_NOINIT_ATTR struct zy17w_rtc_stats rtc_stats;
#else
static struct zy17w_rtc_stats rtc_stats;
#endif

static uint32_t boot_cycle_stamp;
static int boot_wakeup_cause;
static uint64_t boot_wakeup_gpio_mask;

static uint8_t current_pwr_mode = ZY_PWR_ACTIVE_RGB_OFF;
static uint8_t policy_override = ZY_POLICY_AUTO;
static bool usb_host_connected;
static uint16_t last_sof_frame;
static uint8_t sof_stall_ticks;
static uint32_t last_activity_sec;
static bool boot_policy_applied;

static bool sweep_active;
static uint8_t sweep_step;
static uint16_t sweep_dwell_sec = 12;

static struct k_work_delayable sweep_work;
static struct k_work_delayable pwr_action_work;
static struct k_work_delayable pm_monitor_work;
static uint8_t pending_pwr_mode;

/* =========================================================================
 * Early Boot Hook: Release ESP32-C3 deep-sleep pad holds & record wake cause
 * ========================================================================= */
static int zy17w_early_pm_init(void) {
    boot_cycle_stamp = k_cycle_get_32();

#if IS_ENABLED(CONFIG_SOC_SERIES_ESP32C3)
    boot_wakeup_cause = (int)esp_sleep_get_wakeup_cause();
    if (boot_wakeup_cause == ESP_SLEEP_WAKEUP_GPIO) {
        boot_wakeup_gpio_mask = esp_sleep_get_gpio_wakeup_status();
    }

    gpio_ll_deep_sleep_hold_dis(&GPIO);
    for (uint32_t pin = 0; pin <= 21; pin++) {
        gpio_ll_hold_dis(&GPIO, pin);
    }

    if (rtc_stats.magic != ZY17W_RTC_MAGIC || boot_wakeup_cause == ESP_SLEEP_WAKEUP_UNDEFINED) {
        memset(&rtc_stats, 0, sizeof(rtc_stats));
        rtc_stats.magic = ZY17W_RTC_MAGIC;
        rtc_stats.cold_boots = 1;
    } else {
        rtc_stats.sleep_wakes++;
    }
#else
    if (rtc_stats.magic != ZY17W_RTC_MAGIC) {
        memset(&rtc_stats, 0, sizeof(rtc_stats));
        rtc_stats.magic = ZY17W_RTC_MAGIC;
        rtc_stats.cold_boots = 1;
    }
#endif

    return 0;
}

SYS_INIT(zy17w_early_pm_init, POST_KERNEL, 45);

static const char *wakeup_cause_str(int cause) {
#if IS_ENABLED(CONFIG_SOC_SERIES_ESP32C3)
    switch (cause) {
    case ESP_SLEEP_WAKEUP_UNDEFINED:
        return "COLD_BOOT";
    case ESP_SLEEP_WAKEUP_GPIO:
        return "DEEP_SLEEP_GPIO";
    case ESP_SLEEP_WAKEUP_TIMER:
        return "DEEP_SLEEP_TIMER";
    case ESP_SLEEP_WAKEUP_UART:
        return "DEEP_SLEEP_UART";
    default:
        return "OTHER";
    }
#else
    ARG_UNUSED(cause);
    return "N/A";
#endif
}

static uint16_t read_usb_sof_frame(void) {
#if IS_ENABLED(CONFIG_SOC_SERIES_ESP32C3)
    return (uint16_t)USB_SERIAL_JTAG.fram_num.sof_frame_index;
#else
    return 0;
#endif
}

static bool is_battery_policy_active(void) {
    if (policy_override == ZY_POLICY_FORCE_USB) {
        return false;
    }
    if (policy_override == ZY_POLICY_FORCE_BATTERY) {
        return true;
    }
    return !usb_host_connected;
}

static void note_user_activity(void) {
    last_activity_sec = (uint32_t)(k_uptime_get() / 1000LL);
    zy17w_rgb_idle_resume();
}

/* =========================================================================
 * ESP32-C3 Clean Deep Sleep Entry with Wakeup Coverage & Pad Hold
 * ========================================================================= */
static void zy17w_enter_deep_sleep(bool pd_xtal_auto, uint32_t wake_timer_sec) {
    LOG_INF("Entering ESP32-C3 deep sleep (xtal=%s, timer=%us)...", pd_xtal_auto ? "AUTO" : "ON",
            wake_timer_sec);

    zmk_endpoint_clear_reports();
    k_msleep(50);

    zy17w_rgb_safe_off();

#if IS_ENABLED(CONFIG_ZMK_BLE)
    struct bt_conn *conn = zmk_ble_active_profile_conn();
    if (conn) {
        bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
        bt_conn_unref(conn);
        k_msleep(50);
    }
    bt_le_adv_stop();
    bt_disable();
#endif

#if IS_ENABLED(CONFIG_ZMK_PM_DEVICE_SUSPEND_RESUME)
    zmk_pm_suspend_devices();
#endif

#if IS_ENABLED(CONFIG_SOC_SERIES_ESP32C3)
    const struct device *gpio0 = DEVICE_DT_GET(DT_NODELABEL(gpio0));

    /*
     * Configure matrix drive rows (GPIO6-10) HIGH to feed 1N4148 diodes into
     * RTC-wakeup-capable columns (GPIO0-3). Probe each row first and leave any
     * permanently shorted row (e.g., physical slide switch hw(4,1)) LOW so deep
     * sleep never self-wakes immediately.
     */
    uint64_t high_wake_mask = 0;
    for (size_t c = 0; c < ARRAY_SIZE(zy17w_col_sense_pins); c++) {
        gpio_pin_configure(gpio0, zy17w_col_sense_pins[c], GPIO_INPUT | GPIO_PULL_DOWN);
        high_wake_mask |= BIT64(zy17w_col_sense_pins[c]);
    }

    for (size_t r = 0; r < ARRAY_SIZE(zy17w_row_drive_pins); r++) {
        uint8_t rpin = zy17w_row_drive_pins[r];
        gpio_pin_configure(gpio0, rpin, GPIO_OUTPUT_HIGH);
        k_busy_wait(30);

        bool latched_high = false;
        for (size_t c = 0; c < ARRAY_SIZE(zy17w_col_sense_pins); c++) {
            if (gpio_pin_get(gpio0, zy17w_col_sense_pins[c]) > 0) {
                latched_high = true;
                LOG_WRN("Row GPIO%u shorts to Col GPIO%u (switch closed?) - leaving LOW for sleep",
                        rpin, zy17w_col_sense_pins[c]);
                break;
            }
        }

        if (latched_high) {
            gpio_pin_set(gpio0, rpin, 0);
        } else {
            gpio_ll_hold_en(&GPIO, rpin);
        }
    }

    /* Hold LED MOSFET POW_PIN (GPIO21) HIGH (OFF) throughout deep sleep */
    gpio_pin_configure(gpio0, ZY17W_POW_PIN, GPIO_OUTPUT_HIGH);
    gpio_ll_hold_en(&GPIO, ZY17W_POW_PIN);

    /* Arm matrix column HIGH wakeup (GPIO0-3) and AI32C touch LOW wakeup (GPIO4-5) */
    uint64_t low_wake_mask = 0;
    for (size_t t = 0; t < ARRAY_SIZE(zy17w_touch_pins); t++) {
        gpio_pin_configure(gpio0, zy17w_touch_pins[t], GPIO_INPUT | GPIO_PULL_UP);
        if (gpio_pin_get(gpio0, zy17w_touch_pins[t]) > 0) {
            low_wake_mask |= BIT64(zy17w_touch_pins[t]);
        }
    }

    esp_deep_sleep_enable_gpio_wakeup(high_wake_mask, ESP_GPIO_WAKEUP_GPIO_HIGH);
    if (low_wake_mask != 0) {
        esp_deep_sleep_enable_gpio_wakeup(low_wake_mask, ESP_GPIO_WAKEUP_GPIO_LOW);
    }
    if (wake_timer_sec > 0) {
        esp_sleep_enable_timer_wakeup((uint64_t)wake_timer_sec * 1000000ULL);
    }

    gpio_ll_deep_sleep_hold_en(&GPIO);

    esp_sleep_pd_config(ESP_PD_DOMAIN_XTAL, pd_xtal_auto ? ESP_PD_OPTION_AUTO : ESP_PD_OPTION_ON);

    LOG_INF("Deep sleep armed: high_wake=0x%llx low_wake=0x%llx", high_wake_mask, low_wake_mask);
    k_msleep(30); /* Flush USB serial logs */

    esp_deep_sleep_start();
#endif
}

/*
 * Controlled deep-sleep power isolation probe (timer-only wakeup for bench A/B):
 *   0: Production Mode 6 (ROW0..3 HIGH held, GPIO21 HIGH held, GPIO0..5 wake, XTAL AUTO)
 *   1: No matrix hold, no GPIO wake; ONLY GPIO21 HIGH held, XTAL OFF
 *   2: Ultra-isolated: ALL user GPIOs 0..10,12,13,20 DISCONNECTED + USB pad OFF +
 *      all ESP32-C3 sleep domains OFF/AUTO; ONLY GPIO21 HIGH held
 *   3: Same as 2, EXCEPT GPIO21 DISCONNECTED (Hi-Z float, NO hold) -> tests POW_PIN circuit
 *   4: Same as 2, EXCEPT GPIO21 LOW held (MOSFET ON, black LEDs) -> measures WS2812B sleep leak
 *   5: Same as 2, EXCEPT GPIO6..10,12,13,20 forced OUTPUT_LOW held -> tests external pull-up/LED
 * leak
 */
static void zy17w_deep_sleep_iso(uint8_t variant, uint32_t wake_timer_sec) {
    if (wake_timer_sec < 4 || wake_timer_sec > 60) {
        wake_timer_sec = 10;
    }
    if (variant == 0) {
        zy17w_enter_deep_sleep(true, wake_timer_sec);
        return;
    }

    LOG_INF("Entering deep-sleep isolation probe variant=%u (timer=%us)...", variant,
            wake_timer_sec);

    zmk_endpoint_clear_reports();
    k_msleep(30);
    zy17w_rgb_safe_off();

#if IS_ENABLED(CONFIG_ZMK_BLE)
    struct bt_conn *conn = zmk_ble_active_profile_conn();
    if (conn) {
        bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
        bt_conn_unref(conn);
        k_msleep(50);
    }
    bt_le_adv_stop();
    bt_disable();
#endif

#if IS_ENABLED(CONFIG_ZMK_PM_DEVICE_SUSPEND_RESUME)
    zmk_pm_suspend_devices();
#endif

#if IS_ENABLED(CONFIG_SOC_SERIES_ESP32C3)
    const struct device *gpio0 = DEVICE_DT_GET(DT_NODELABEL(gpio0));
    static const uint8_t safe_user_pins[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 12, 13, 20};
    static const uint8_t low_drive_pins[] = {6, 7, 8, 9, 10, 12, 13, 20};

    /* Clear any prior wakeup triggers; arm timer-only wakeup */
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    esp_sleep_enable_timer_wakeup((uint64_t)wake_timer_sec * 1000000ULL);

    if (variant == 1) {
        for (size_t i = 0; i < ARRAY_SIZE(zy17w_row_drive_pins); i++) {
            gpio_pin_configure(gpio0, zy17w_row_drive_pins[i], GPIO_DISCONNECTED);
        }
        for (size_t i = 0; i < ARRAY_SIZE(zy17w_col_sense_pins); i++) {
            gpio_pin_configure(gpio0, zy17w_col_sense_pins[i], GPIO_DISCONNECTED);
        }
        for (size_t i = 0; i < ARRAY_SIZE(zy17w_touch_pins); i++) {
            gpio_pin_configure(gpio0, zy17w_touch_pins[i], GPIO_DISCONNECTED);
        }
        gpio_pin_configure(gpio0, ZY17W_POW_PIN, GPIO_OUTPUT_HIGH);
        gpio_ll_hold_en(&GPIO, ZY17W_POW_PIN);
        gpio_ll_deep_sleep_hold_en(&GPIO);
    } else {
        /* Variants 2..5: strip ALL safe user GPIOs first */
        for (size_t i = 0; i < ARRAY_SIZE(safe_user_pins); i++) {
            uint8_t p = safe_user_pins[i];
            gpio_pin_configure(gpio0, p, GPIO_DISCONNECTED);
            gpio_ll_pullup_dis(&GPIO, p);
            gpio_ll_pulldown_dis(&GPIO, p);
            gpio_ll_input_disable(&GPIO, p);
            gpio_ll_output_disable(&GPIO, p);
        }

        if (variant == 5) {
            for (size_t i = 0; i < ARRAY_SIZE(low_drive_pins); i++) {
                uint8_t p = low_drive_pins[i];
                gpio_pin_configure(gpio0, p, GPIO_OUTPUT_LOW);
                gpio_ll_hold_en(&GPIO, p);
            }
        }

        if (variant == 3) {
            gpio_pin_configure(gpio0, ZY17W_POW_PIN, GPIO_DISCONNECTED);
            gpio_ll_pullup_dis(&GPIO, ZY17W_POW_PIN);
            gpio_ll_pulldown_dis(&GPIO, ZY17W_POW_PIN);
            gpio_ll_input_disable(&GPIO, ZY17W_POW_PIN);
            gpio_ll_output_disable(&GPIO, ZY17W_POW_PIN);
            gpio_ll_hold_dis(&GPIO, ZY17W_POW_PIN);
            gpio_ll_deep_sleep_hold_dis(&GPIO);
        } else if (variant == 4) {
            /* Turn MOSFET ON with LEDs black to measure exact WS2812B sleep leak */
            gpio_pin_configure(gpio0, ZY17W_POW_PIN, GPIO_OUTPUT_LOW);
            gpio_ll_hold_en(&GPIO, ZY17W_POW_PIN);
            gpio_ll_deep_sleep_hold_en(&GPIO);
        } else {
            /* Variants 2 & 5: Hold POW_PIN HIGH (MOSFET OFF) */
            gpio_pin_configure(gpio0, ZY17W_POW_PIN, GPIO_OUTPUT_HIGH);
            gpio_ll_hold_en(&GPIO, ZY17W_POW_PIN);
            gpio_ll_deep_sleep_hold_en(&GPIO);
        }
    }

    for (int d = 0; d < ESP_PD_DOMAIN_MAX; d++) {
        esp_sleep_pd_config((esp_sleep_pd_domain_t)d, ESP_PD_OPTION_AUTO);
    }

    k_msleep(30); /* Flush USB serial logs before killing USB PHY */

    if (variant >= 2) {
        USB_SERIAL_JTAG.conf0.dp_pullup = 0;
        USB_SERIAL_JTAG.conf0.usb_pad_enable = 0;
    }

    esp_deep_sleep_start();
#endif
}

/* =========================================================================
 * Standardized Power Profiling Mode Execution (Modes 0..8)
 * ========================================================================= */
static void apply_power_mode(uint8_t mode, bool show_cue) {
    current_pwr_mode = mode;

    switch (mode) {
    case ZY_PWR_ACTIVE_RGB_HIGH:
        LOG_INF("[PWR Mode 0] ACTIVE + RGB 100%% Pure White (Peak Load)");
        zy17w_rgb_force_solid_rgb(255, 255, 255, 100);
        break;

    case ZY_PWR_ACTIVE_RGB_LOW:
        LOG_INF("[PWR Mode 1] ACTIVE + RGB 20%% Pure White (Typical Backlit)");
        zy17w_rgb_force_solid_rgb(255, 255, 255, 20);
        break;

    case ZY_PWR_ACTIVE_RGB_OFF:
        LOG_INF("[PWR Mode 2] ACTIVE + RGB OFF (POW_PIN MOSFET cut)");
        if (show_cue) {
            zy17w_rgb_flash_cue(2, 0, 32, 0);
        }
        zy17w_rgb_set_on(false, false);
        zy17w_rgb_safe_off();
        break;

    case ZY_PWR_BLE_IDLE:
        LOG_INF("[PWR Mode 3] BLE Connected IDLE (latency=30, RGB OFF)");
        if (show_cue) {
            zy17w_rgb_flash_cue(3, 0, 16, 32);
        }
        zy17w_rgb_set_on(false, false);
        zy17w_rgb_safe_off();
#if IS_ENABLED(CONFIG_ZMK_BLE)
        {
            struct bt_conn *conn = zmk_ble_active_profile_conn();
            if (conn) {
                struct bt_le_conn_param param = BT_LE_CONN_PARAM_INIT(6, 12, 30, 400);
                int err = bt_conn_le_param_update(conn, &param);
                LOG_INF("Requested low-power conn params (err=%d)", err);
                bt_conn_unref(conn);
            } else {
                LOG_WRN("Mode 3 requested but no active BLE connection");
            }
        }
#endif
        break;

    case ZY_PWR_BLE_ADV:
        LOG_INF("[PWR Mode 4] BLE Advertising (Disconnected, RGB OFF)");
        if (show_cue) {
            zy17w_rgb_flash_cue(4, 32, 16, 0);
        }
        zy17w_rgb_set_on(false, false);
        zy17w_rgb_safe_off();
#if IS_ENABLED(CONFIG_ZMK_BLE)
        {
            struct bt_conn *conn = zmk_ble_active_profile_conn();
            if (conn) {
                bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
                bt_conn_unref(conn);
            }
        }
#endif
        break;

    case ZY_PWR_RADIO_OFF:
        LOG_INF("[PWR Mode 5] BLE Radio OFF + RGB OFF (MCU/PCB Baseline)");
        if (show_cue) {
            zy17w_rgb_flash_cue(5, 32, 0, 32);
        }
        zy17w_rgb_set_on(false, false);
        zy17w_rgb_safe_off();
#if IS_ENABLED(CONFIG_ZMK_BLE)
        {
            struct bt_conn *conn = zmk_ble_active_profile_conn();
            if (conn) {
                bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
                bt_conn_unref(conn);
                k_msleep(50);
            }
            bt_le_adv_stop();
            int err = bt_disable();
            LOG_INF("BLE controller disabled (err=%d). Reboot or wake to re-enable.", err);
        }
#endif
        break;

    case ZY_PWR_DEEP_SLEEP_OPT:
        LOG_INF("[PWR Mode 6] Deep Sleep (XTAL AUTO + Pad Hold + GPIO0-5 Wakeup)");
        if (show_cue) {
            zy17w_rgb_flash_cue(1, 0, 0, 40);
        }
        zy17w_enter_deep_sleep(true, 0);
        break;

    case ZY_PWR_DEEP_SLEEP_STOCK:
        LOG_INF("[PWR Mode 7] Deep Sleep (XTAL ON - Zephyr Stock Reference)");
        if (show_cue) {
            zy17w_rgb_flash_cue(2, 40, 0, 0);
        }
        zy17w_enter_deep_sleep(false, 0);
        break;

    case ZY_PWR_SWEEP:
        LOG_INF("[PWR Mode 8] Starting automated power sweep (%u s/mode, modes 0..6)",
                sweep_dwell_sec);
        sweep_active = true;
        sweep_step = 0;
        k_work_reschedule(&sweep_work, K_NO_WAIT);
        break;

    default:
        LOG_WRN("Unknown ZY-17W power mode %u", mode);
        break;
    }
}

static void sweep_work_handler(struct k_work *work) {
    ARG_UNUSED(work);

    if (!sweep_active) {
        return;
    }

    uint8_t mode = sweep_step++;
    LOG_INF("=== POWER SWEEP STEP %u / 6 (hold %u s) ===", mode, sweep_dwell_sec);
    apply_power_mode(mode, true);

    if (mode < ZY_PWR_DEEP_SLEEP_OPT) {
        k_work_reschedule(&sweep_work, K_SECONDS(sweep_dwell_sec));
    } else {
        sweep_active = false;
    }
}

static void pwr_action_work_handler(struct k_work *work) {
    ARG_UNUSED(work);
    sweep_active = false;
    k_work_cancel_delayable(&sweep_work);
    apply_power_mode(pending_pwr_mode, true);
}

/* =========================================================================
 * 1 Hz Power Policy Supervisor (USB SOF Detection + Battery Auto-Sleep + RTC)
 * ========================================================================= */
static void pm_monitor_work_handler(struct k_work *work) {
    ARG_UNUSED(work);

    uint16_t sof = read_usb_sof_frame();
    bool prev_usb = usb_host_connected;

    if (sof != last_sof_frame) {
        last_sof_frame = sof;
        sof_stall_ticks = 0;
        usb_host_connected = true;
    } else {
        if (sof_stall_ticks < 2) {
            sof_stall_ticks++;
        }
        if (sof_stall_ticks >= 2) {
            usb_host_connected = false;
        }
    }

    bool bat_policy = is_battery_policy_active();
    zy17w_rgb_set_battery_cap(bat_policy);

    /* First run after boot (~400 ms): apply initial lighting policy */
    if (!boot_policy_applied) {
        boot_policy_applied = true;
        struct zy17w_rgb_status st;
        zy17w_rgb_get_status(&st);

        if (!bat_policy) {
            /* Plugged into USB Desk PC: turn on Pure White (or saved mode) cleanly */
            zy17w_rgb_set_on(true, false);
            LOG_INF("Power Policy: USB_DESK (SOF active) -> Lighting ON (%s, %u%%)",
                    zy17w_rgb_mode_name(st.mode), st.brightness);
        } else {
            /* Running on Battery: respect saved state, ensure MOSFET cut if OFF */
            if (!st.on) {
                zy17w_rgb_safe_off();
            } else {
                zy17w_rgb_set_on(true, false);
            }
            LOG_INF("Power Policy: BATTERY_ECO (no USB SOF) -> max_bri=%u%%, auto_sleep=%us",
                    st.max_brightness, BATTERY_AUTO_SLEEP_SEC);
        }
    } else if (prev_usb != usb_host_connected) {
        LOG_INF("Power source changed: %s -> Policy=%s",
                usb_host_connected ? "USB_HOST (SOF active)" : "BATTERY (no SOF)",
                bat_policy ? "BATTERY_ECO" : "USB_DESK");
    }

    /* Update RTC state-residency accounting */
    struct zy17w_rgb_status rst;
    zy17w_rgb_get_status(&rst);
    if (usb_host_connected) {
        rtc_stats.sec_usb_host++;
    } else {
        rtc_stats.sec_battery++;
    }
    if (rst.mosfet_on) {
        rtc_stats.sec_rgb_on++;
    } else if (zmk_activity_get_state() == ZMK_ACTIVITY_ACTIVE) {
        rtc_stats.sec_dark_active++;
    } else {
        rtc_stats.sec_dark_idle++;
    }

    /* Power-source-aware idle LED shutoff and auto deep sleep */
    if (!sweep_active) {
        uint32_t now_sec = (uint32_t)(k_uptime_get() / 1000LL);
        uint32_t inactive_sec = (now_sec >= last_activity_sec) ? (now_sec - last_activity_sec) : 0;
        uint32_t led_idle_limit = bat_policy ? BATTERY_IDLE_LED_OFF_SEC : USB_IDLE_LED_OFF_SEC;

        if (inactive_sec >= led_idle_limit && rst.mosfet_on) {
            LOG_INF("Idle %us >= %us (%s) -> auto LED off & MOSFET cut", inactive_sec,
                    led_idle_limit, bat_policy ? "BATTERY" : "USB");
            zy17w_rgb_idle_suspend();
        }

        if (bat_policy && inactive_sec >= BATTERY_AUTO_SLEEP_SEC) {
            LOG_INF("Battery inactive %us -> entering automatic deep sleep", inactive_sec);
            zy17w_enter_deep_sleep(true, 0);
        }
    }

    k_work_reschedule(&pm_monitor_work, K_SECONDS(1));
}

static int zy17w_activity_listener(const zmk_event_t *eh) {
    if (as_zmk_position_state_changed(eh) || as_zmk_sensor_event(eh)) {
        note_user_activity();
        return ZMK_EV_EVENT_BUBBLE;
    }

    const struct zmk_activity_state_changed *ev = as_zmk_activity_state_changed(eh);
    if (ev && ev->state == ZMK_ACTIVITY_ACTIVE) {
        note_user_activity();
    }
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(zy17w_pm_hook, zy17w_activity_listener);
ZMK_SUBSCRIPTION(zy17w_pm_hook, zmk_position_state_changed);
ZMK_SUBSCRIPTION(zy17w_pm_hook, zmk_sensor_event);
ZMK_SUBSCRIPTION(zy17w_pm_hook, zmk_activity_state_changed);

static void zy17w_input_activity_cb(struct input_event *evt, void *user_data) {
    ARG_UNUSED(evt);
    ARG_UNUSED(user_data);
    note_user_activity();
}

INPUT_CALLBACK_DEFINE(NULL, zy17w_input_activity_cb, NULL);

static int zy17w_bench_init(void) {
    k_work_init_delayable(&sweep_work, sweep_work_handler);
    k_work_init_delayable(&pwr_action_work, pwr_action_work_handler);
    k_work_init_delayable(&pm_monitor_work, pm_monitor_work_handler);

    last_sof_frame = read_usb_sof_frame();
    last_activity_sec = 0;

    /* Run first SOF sample at +350 ms so USB enumeration SOF frames are visible */
    k_work_reschedule(&pm_monitor_work, K_MSEC(350));

    LOG_INF("ZY-17W Power Bench ready: boot=%s wake_mask=0x%llx boots=%u wakes=%u",
            wakeup_cause_str(boot_wakeup_cause), boot_wakeup_gpio_mask, rtc_stats.cold_boots,
            rtc_stats.sleep_wakes);
    return 0;
}

SYS_INIT(zy17w_bench_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

/* =========================================================================
 * Cordless Keymap Behavior: zmk,behavior-zy17w-power (&zy_pwr <mode>)
 * ========================================================================= */
#define DT_DRV_COMPAT zmk_behavior_zy17w_power

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
static const struct behavior_parameter_value_metadata zy_pwr_values[] = {
    {.display_name = "M0: Active RGB High",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = ZY_PWR_ACTIVE_RGB_HIGH},
    {.display_name = "M1: Active RGB Low",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = ZY_PWR_ACTIVE_RGB_LOW},
    {.display_name = "M2: Active RGB Off",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = ZY_PWR_ACTIVE_RGB_OFF},
    {.display_name = "M3: BLE Idle",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = ZY_PWR_BLE_IDLE},
    {.display_name = "M4: BLE Advertising",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = ZY_PWR_BLE_ADV},
    {.display_name = "M5: Radio Off",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = ZY_PWR_RADIO_OFF},
    {.display_name = "M6: Deep Sleep (XTAL Auto)",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = ZY_PWR_DEEP_SLEEP_OPT},
    {.display_name = "M7: Deep Sleep (XTAL On)",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = ZY_PWR_DEEP_SLEEP_STOCK},
    {.display_name = "M8: Auto Sweep (0..6)",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = ZY_PWR_SWEEP},
};

static const struct behavior_parameter_metadata_set zy_pwr_metadata_set[] = {{
    .param1_values = zy_pwr_values,
    .param1_values_len = ARRAY_SIZE(zy_pwr_values),
}};

static const struct behavior_parameter_metadata zy_pwr_metadata = {
    .sets_len = ARRAY_SIZE(zy_pwr_metadata_set),
    .sets = zy_pwr_metadata_set,
};
#endif

static int zy_pwr_binding_pressed(struct zmk_behavior_binding *binding,
                                  struct zmk_behavior_binding_event event) {
    ARG_UNUSED(event);
    pending_pwr_mode = (uint8_t)binding->param1;
    k_work_reschedule(&pwr_action_work, K_MSEC(150));
    return ZMK_BEHAVIOR_OPAQUE;
}

static int zy_pwr_binding_released(struct zmk_behavior_binding *binding,
                                   struct zmk_behavior_binding_event event) {
    ARG_UNUSED(binding);
    ARG_UNUSED(event);
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api zy_pwr_driver_api = {
    .binding_pressed = zy_pwr_binding_pressed,
    .binding_released = zy_pwr_binding_released,
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
    .parameter_metadata = &zy_pwr_metadata,
#endif
};

#define ZY_PWR_INST(n)                                                                             \
    BEHAVIOR_DT_INST_DEFINE(n, NULL, NULL, NULL, NULL, POST_KERNEL,                                \
                            CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &zy_pwr_driver_api);

DT_INST_FOREACH_STATUS_OKAY(ZY_PWR_INST)

#endif /* DT_HAS_COMPAT_STATUS_OKAY(zmk_behavior_zy17w_power) */

/* =========================================================================
 * USB Serial Shell CLI (`zy17w ...`)
 * ========================================================================= */
#if IS_ENABLED(CONFIG_SHELL)

static int cmd_zy_status(const struct shell *sh, size_t argc, char **argv) {
    ARG_UNUSED(argc);
    ARG_UNUSED(argv);

    struct zy17w_rgb_status rst;
    zy17w_rgb_get_status(&rst);
    bool bat_pol = is_battery_policy_active();

    shell_print(sh, "=== ZY-17W ZMK System Status ===");
    shell_print(sh, "Uptime:        %lld ms", k_uptime_get());
    shell_print(sh, "Boot Cause:    %s (gpio_mask=0x%llx, boots=%u, wakes=%u)",
                wakeup_cause_str(boot_wakeup_cause), boot_wakeup_gpio_mask, rtc_stats.cold_boots,
                rtc_stats.sleep_wakes);
    shell_print(sh, "Power Source:  %s (SOF=%u) -> Policy: %s%s",
                usb_host_connected ? "USB_HOST" : "BATTERY", read_usb_sof_frame(),
                bat_pol ? "BATTERY_ECO" : "USB_DESK",
                policy_override == ZY_POLICY_AUTO ? " (auto)" : " (manual)");
    shell_print(sh, "Power Mode:    %u (sweep=%s)", current_pwr_mode,
                sweep_active ? "running" : "idle");
    shell_print(sh, "RTC Residency: usb=%us bat=%us | rgb_on=%us dark_act=%us dark_idle=%us",
                rtc_stats.sec_usb_host, rtc_stats.sec_battery, rtc_stats.sec_rgb_on,
                rtc_stats.sec_dark_active, rtc_stats.sec_dark_idle);
    shell_print(sh, "Activity:      %d (0=ACTIVE, 1=IDLE, 2=SLEEP)", zmk_activity_get_state());
    shell_print(sh, "Active Layer:  %u", zmk_keymap_highest_layer_active());

#if IS_ENABLED(CONFIG_ZMK_BLE)
    shell_print(sh, "BLE Profile:   %d (connected=%s, open=%s)", zmk_ble_active_profile_index(),
                zmk_ble_active_profile_is_connected() ? "yes" : "no",
                zmk_ble_active_profile_is_open() ? "yes" : "no");
    struct bt_conn *conn = zmk_ble_active_profile_conn();
    if (conn) {
        struct bt_conn_info info;
        if (bt_conn_get_info(conn, &info) == 0) {
            uint32_t int_ms_x100 = (uint32_t)info.le.interval * 125U;
            shell_print(sh, "BLE ConnParam: interval=%u (%u.%02u ms) latency=%u timeout=%u ms",
                        info.le.interval, int_ms_x100 / 100U, int_ms_x100 % 100U, info.le.latency,
                        info.le.timeout * 10);
        }
        bt_conn_unref(conn);
    }
#endif

#if IS_ENABLED(CONFIG_ZMK_STUDIO)
    shell_print(sh, "ZMK Studio:    %s",
                zmk_studio_core_get_lock_state() == ZMK_STUDIO_CORE_LOCK_STATE_UNLOCKED ? "UNLOCKED"
                                                                                        : "LOCKED");
#endif

    shell_print(sh, "Lighting:      %s | Mode %u (%s) | bri=%u%% (cap %u%%) | MOSFET=%s",
                rst.on ? "ON" : "OFF", rst.mode, zy17w_rgb_mode_name(rst.mode), rst.brightness,
                rst.max_brightness, rst.mosfet_on ? "ON" : "OFF");

#if DT_HAS_COMPAT_STATUS_OKAY(ai32c_touch_slider)
    const struct device *slider = DEVICE_DT_GET(DT_INST(0, ai32c_touch_slider));
    struct ai32c_slider_status st;
    if (ai32c_slider_get_status(slider, &st) == 0) {
        shell_print(sh, "AI32C Slider:  enabled=%s zone=%u fsm=%u events=%u",
                    st.enabled ? "yes" : "no", st.current_zone, st.state, st.event_count);
    }
#endif

    return 0;
}

static int cmd_zy_pwr_mode(const struct shell *sh, size_t argc, char **argv) {
    if (argc < 2) {
        shell_print(sh, "Usage: zy17w pwr mode <0..8> [wake_timer_sec]");
        shell_print(sh, "  0: Active + RGB 100%% White (Peak)");
        shell_print(sh, "  1: Active + RGB 20%% White");
        shell_print(sh, "  2: Active + RGB OFF (MOSFET cut)");
        shell_print(sh, "  3: BLE Connected IDLE (latency=30)");
        shell_print(sh, "  4: BLE Advertising (Disconnected)");
        shell_print(sh, "  5: BLE Radio OFF (Baseline)");
        shell_print(sh, "  6: Deep Sleep (XTAL AUTO, GPIO0-5 wakeup)");
        shell_print(sh, "  7: Deep Sleep (XTAL ON, Zephyr stock ref)");
        shell_print(sh, "  8: Auto Sweep (0..6)");
        return -EINVAL;
    }

    uint8_t mode = (uint8_t)strtoul(argv[1], NULL, 0);
    sweep_active = false;
    k_work_cancel_delayable(&sweep_work);
    if (argc >= 3 && (mode == ZY_PWR_DEEP_SLEEP_OPT || mode == ZY_PWR_DEEP_SLEEP_STOCK)) {
        uint32_t timer_sec = (uint32_t)strtoul(argv[2], NULL, 0);
        zy17w_enter_deep_sleep(mode == ZY_PWR_DEEP_SLEEP_OPT, timer_sec);
        return 0;
    }
    apply_power_mode(mode, false);
    return 0;
}

static int cmd_zy_pwr_policy(const struct shell *sh, size_t argc, char **argv) {
    if (argc < 2) {
        shell_print(sh, "Usage: zy17w pwr policy <auto|usb|battery>");
        return -EINVAL;
    }
    if (strcmp(argv[1], "auto") == 0) {
        policy_override = ZY_POLICY_AUTO;
    } else if (strcmp(argv[1], "usb") == 0) {
        policy_override = ZY_POLICY_FORCE_USB;
    } else if (strcmp(argv[1], "battery") == 0) {
        policy_override = ZY_POLICY_FORCE_BATTERY;
    } else {
        shell_error(sh, "Unknown policy: %s", argv[1]);
        return -EINVAL;
    }
    zy17w_rgb_set_battery_cap(is_battery_policy_active());
    shell_print(sh, "Power policy set to %s (active=%s)", argv[1],
                is_battery_policy_active() ? "BATTERY_ECO" : "USB_DESK");
    return 0;
}

static int cmd_zy_pwr_stats(const struct shell *sh, size_t argc, char **argv) {
    if (argc >= 2 && strcmp(argv[1], "reset") == 0) {
        memset(&rtc_stats, 0, sizeof(rtc_stats));
        rtc_stats.magic = ZY17W_RTC_MAGIC;
        shell_print(sh, "RTC residency counters reset");
        return 0;
    }
    shell_print(
        sh,
        "RTC Residency: boots=%u wakes=%u usb=%us bat=%us rgb_on=%us dark_act=%us dark_idle=%us",
        rtc_stats.cold_boots, rtc_stats.sleep_wakes, rtc_stats.sec_usb_host, rtc_stats.sec_battery,
        rtc_stats.sec_rgb_on, rtc_stats.sec_dark_active, rtc_stats.sec_dark_idle);
    return 0;
}

static int cmd_zy_pwr_sweep(const struct shell *sh, size_t argc, char **argv) {
    if (argc >= 2) {
        uint16_t sec = (uint16_t)strtoul(argv[1], NULL, 0);
        if (sec >= 3 && sec <= 120) {
            sweep_dwell_sec = sec;
        }
    }
    shell_print(sh, "Starting power sweep (%u s per mode, modes 0..6)...", sweep_dwell_sec);
    apply_power_mode(ZY_PWR_SWEEP, false);
    return 0;
}

static int cmd_zy_pwr_reboot(const struct shell *sh, size_t argc, char **argv) {
    ARG_UNUSED(argc);
    ARG_UNUSED(argv);
    shell_print(sh, "Rebooting ESP32-C3...");
    k_msleep(50);
    sys_reboot(SYS_REBOOT_COLD);
    return 0;
}

static int cmd_zy_diag_gpio(const struct shell *sh, size_t argc, char **argv) {
    ARG_UNUSED(argc);
    ARG_UNUSED(argv);

    const struct device *gpio0 = DEVICE_DT_GET(DT_NODELABEL(gpio0));
    if (!device_is_ready(gpio0)) {
        shell_error(sh, "gpio0 not ready");
        return -ENODEV;
    }

    gpio_port_value_t raw_in = 0;
    gpio_port_get_raw(gpio0, &raw_in);

#if IS_ENABLED(CONFIG_SOC_SERIES_ESP32C3)
    uint32_t raw_out = GPIO.out.val;
    uint32_t raw_oen = GPIO.enable.val;
    shell_print(sh, "GPIO0 registers: IN=0x%08x  OUT=0x%08x  OEN=0x%08x", raw_in, raw_out, raw_oen);
    shell_print(sh, "  Matrix Sense COL0..3 (GPIO0..3  IN):  %d %d %d %d", (raw_in >> 0) & 1,
                (raw_in >> 1) & 1, (raw_in >> 2) & 1, (raw_in >> 3) & 1);
    shell_print(sh, "  AI32C Slider TO2/TO1 (GPIO4/5   IN):  TO2=%d TO1=%d", (raw_in >> 4) & 1,
                (raw_in >> 5) & 1);
    shell_print(sh, "  Matrix Drive ROW0..4 (GPIO6..10 OUT): %d %d %d %d %d (OEN=%d%d%d%d%d)",
                (raw_out >> 6) & 1, (raw_out >> 7) & 1, (raw_out >> 8) & 1, (raw_out >> 9) & 1,
                (raw_out >> 10) & 1, (raw_oen >> 6) & 1, (raw_oen >> 7) & 1, (raw_oen >> 8) & 1,
                (raw_oen >> 9) & 1, (raw_oen >> 10) & 1);
    shell_print(sh, "  EC11 Encoder A/B     (GPIO12/13 IN):  A=%d B=%d", (raw_in >> 12) & 1,
                (raw_in >> 13) & 1);
    shell_print(sh, "  LED Data / POW_PIN   (GPIO20/21 OUT): DI=%d POW=%d (%s)",
                (raw_out >> 20) & 1, (raw_out >> 21) & 1,
                ((raw_out >> 21) & 1) ? "MOSFET OFF" : "MOSFET ON");
#else
    shell_print(sh, "GPIO0 raw bitmask: 0x%08x", raw_in);
#endif
    return 0;
}

static int cmd_zy_diag_matrix(const struct shell *sh, size_t argc, char **argv) {
    ARG_UNUSED(argc);
    ARG_UNUSED(argv);

    const struct device *gpio0 = DEVICE_DT_GET(DT_NODELABEL(gpio0));
    const struct device *kbd = DEVICE_DT_GET(DT_NODELABEL(kbd_matrix));
    if (!device_is_ready(gpio0)) {
        shell_error(sh, "gpio0 not ready");
        return -ENODEV;
    }

#if IS_ENABLED(CONFIG_PM_DEVICE)
    pm_device_action_run(kbd, PM_DEVICE_ACTION_SUSPEND);
    k_msleep(20);
#endif

    for (size_t r = 0; r < ARRAY_SIZE(zy17w_row_drive_pins); r++) {
        gpio_pin_set(gpio0, zy17w_row_drive_pins[r], 0);
    }

    shell_print(sh, "Raw 5x4 physical matrix (hw_row 0..4 x hw_col 0..3):");
    bool slide_sw = false;
    for (size_t r = 0; r < ARRAY_SIZE(zy17w_row_drive_pins); r++) {
        gpio_pin_set(gpio0, zy17w_row_drive_pins[r], 1);
        k_busy_wait(40);
        int c0 = gpio_pin_get(gpio0, zy17w_col_sense_pins[0]);
        int c1 = gpio_pin_get(gpio0, zy17w_col_sense_pins[1]);
        int c2 = gpio_pin_get(gpio0, zy17w_col_sense_pins[2]);
        int c3 = gpio_pin_get(gpio0, zy17w_col_sense_pins[3]);
        gpio_pin_set(gpio0, zy17w_row_drive_pins[r], 0);
        shell_print(sh, "  ROW%zu (GPIO%2u):  C0=%d  C1=%d  C2=%d  C3=%d", r,
                    zy17w_row_drive_pins[r], c0, c1, c2, c3);
        if (r == 4 && c1 > 0) {
            slide_sw = true;
        }
    }
    shell_print(sh, "Physical slide switch hw(4,1): %s",
                slide_sw ? "ON (closed - ROW4/GPIO10 shorted to COL1/GPIO1)" : "OFF (open)");

#if IS_ENABLED(CONFIG_PM_DEVICE)
    pm_device_action_run(kbd, PM_DEVICE_ACTION_RESUME);
#endif
    return 0;
}

static int cmd_zy_diag_dial(const struct shell *sh, size_t argc, char **argv) {
#if IS_ENABLED(CONFIG_ZMK_HID_RADIAL_CONTROLLER)
    if (argc < 2) {
        shell_print(sh, "Usage: zy17w diag dial <cw|ccw|click|press|release|deg <n>>");
        return -EINVAL;
    }

    if (strcmp(argv[1], "cw") == 0) {
        zmk_hid_radial_rotation_set(150);
        zmk_endpoint_send_radial_report();
        zmk_hid_radial_rotation_set(0);
        shell_print(sh, "Sent Surface Dial CW (+15.0 deg)");
    } else if (strcmp(argv[1], "ccw") == 0) {
        zmk_hid_radial_rotation_set(-150);
        zmk_endpoint_send_radial_report();
        zmk_hid_radial_rotation_set(0);
        shell_print(sh, "Sent Surface Dial CCW (-15.0 deg)");
    } else if (strcmp(argv[1], "press") == 0) {
        zmk_hid_radial_button_press();
        zmk_hid_radial_rotation_set(0);
        zmk_endpoint_send_radial_report();
        shell_print(sh, "Sent Surface Dial Button PRESS");
    } else if (strcmp(argv[1], "release") == 0) {
        zmk_hid_radial_button_release();
        zmk_hid_radial_rotation_set(0);
        zmk_endpoint_send_radial_report();
        shell_print(sh, "Sent Surface Dial Button RELEASE");
    } else if (strcmp(argv[1], "click") == 0) {
        zmk_hid_radial_button_press();
        zmk_hid_radial_rotation_set(0);
        zmk_endpoint_send_radial_report();
        k_msleep(50);
        zmk_hid_radial_button_release();
        zmk_endpoint_send_radial_report();
        shell_print(sh, "Sent Surface Dial CLICK");
    } else if (strcmp(argv[1], "deg") == 0 && argc >= 3) {
        int16_t deci = (int16_t)(strtol(argv[2], NULL, 0) * 10);
        zmk_hid_radial_rotation_set(deci);
        zmk_endpoint_send_radial_report();
        zmk_hid_radial_rotation_set(0);
        shell_print(sh, "Sent Surface Dial rotate %d (0.1 deg)", deci);
    } else {
        shell_error(sh, "Unknown dial command: %s", argv[1]);
        return -EINVAL;
    }
    return 0;
#else
    ARG_UNUSED(argc);
    ARG_UNUSED(argv);
    shell_error(sh, "CONFIG_ZMK_HID_RADIAL_CONTROLLER is disabled");
    return -ENOTSUP;
#endif
}

static int cmd_zy_diag_slider(const struct shell *sh, size_t argc, char **argv) {
#if DT_HAS_COMPAT_STATUS_OKAY(ai32c_touch_slider)
    const struct device *slider = DEVICE_DT_GET(DT_INST(0, ai32c_touch_slider));
    if (argc < 2 || strcmp(argv[1], "status") == 0) {
        struct ai32c_slider_status st;
        ai32c_slider_get_status(slider, &st);
        shell_print(sh, "AI32C Slider: enabled=%s zone=%u fsm=%u events=%u",
                    st.enabled ? "yes" : "no", st.current_zone, st.state, st.event_count);
        shell_print(sh, "  timings(ms): debounce=%u long_press=%u hold_delay=%u repeat=%u",
                    st.debounce_ms, st.long_press_ms, st.hold_repeat_delay_ms, st.repeat_period_ms);
        return 0;
    }
    if (strcmp(argv[1], "on") == 0) {
        ai32c_slider_set_enabled(slider, true);
        shell_print(sh, "AI32C Slider ENABLED");
    } else if (strcmp(argv[1], "off") == 0) {
        ai32c_slider_set_enabled(slider, false);
        shell_print(sh, "AI32C Slider LOCKED");
    } else if (strcmp(argv[1], "inject") == 0 && argc >= 3) {
        uint16_t code = (uint16_t)strtoul(argv[2], NULL, 0);
        ai32c_slider_inject_code(slider, code);
        shell_print(sh, "Injected slider key code %u", code);
    } else if (strcmp(argv[1], "timing") == 0 && argc >= 6) {
        ai32c_slider_set_timings(
            slider, (uint16_t)strtoul(argv[2], NULL, 0), (uint16_t)strtoul(argv[3], NULL, 0),
            (uint16_t)strtoul(argv[4], NULL, 0), (uint16_t)strtoul(argv[5], NULL, 0));
        shell_print(sh, "Updated AI32C timings");
    } else {
        shell_print(sh, "Usage: zy17w diag slider <status|on|off|inject <code>|timing d l h r>");
        return -EINVAL;
    }
    return 0;
#else
    ARG_UNUSED(argc);
    ARG_UNUSED(argv);
    shell_error(sh, "ai32c_touch_slider not enabled");
    return -ENOTSUP;
#endif
}

static int cmd_zy_diag_rgb(const struct shell *sh, size_t argc, char **argv) {
    if (argc < 2) {
        shell_print(sh, "Usage: zy17w diag rgb "
                        "<off|black|white|warm|eco|breathe|reactive|swirl|red|green|blue|bri "
                        "<5..100>|led <0..17>>");
        return -EINVAL;
    }
    if (strcmp(argv[1], "off") == 0) {
        zy17w_rgb_set_on(false, false);
    } else if (strcmp(argv[1], "black") == 0) {
        note_user_activity();
        zy17w_rgb_force_solid_rgb(0, 0, 0, 0);
    } else if (strcmp(argv[1], "white") == 0) {
        note_user_activity();
        zy17w_rgb_set_mode(ZY_LED_MODE_WHITE, true, false);
    } else if (strcmp(argv[1], "warm") == 0) {
        note_user_activity();
        zy17w_rgb_set_mode(ZY_LED_MODE_WARM, true, false);
    } else if (strcmp(argv[1], "eco") == 0) {
        note_user_activity();
        zy17w_rgb_set_mode(ZY_LED_MODE_ECO, true, false);
    } else if (strcmp(argv[1], "breathe") == 0) {
        note_user_activity();
        zy17w_rgb_set_mode(ZY_LED_MODE_BREATHE, true, false);
    } else if (strcmp(argv[1], "reactive") == 0) {
        note_user_activity();
        zy17w_rgb_set_mode(ZY_LED_MODE_REACTIVE, true, false);
    } else if (strcmp(argv[1], "swirl") == 0) {
        note_user_activity();
        zy17w_rgb_set_mode(ZY_LED_MODE_SWIRL, true, false);
    } else if (strcmp(argv[1], "red") == 0) {
        note_user_activity();
        zy17w_rgb_force_solid_rgb(255, 0, 0, 35);
    } else if (strcmp(argv[1], "green") == 0) {
        note_user_activity();
        zy17w_rgb_force_solid_rgb(0, 255, 0, 35);
    } else if (strcmp(argv[1], "blue") == 0) {
        note_user_activity();
        zy17w_rgb_force_solid_rgb(0, 0, 255, 35);
    } else if (strcmp(argv[1], "bri") == 0 && argc >= 3) {
        note_user_activity();
        uint8_t bri = (uint8_t)strtoul(argv[2], NULL, 0);
        zy17w_rgb_set_brightness(bri, true, true);
        shell_print(sh, "RGB brightness set to %u%%", bri);
        return 0;
    } else if (strcmp(argv[1], "led") == 0 && argc >= 3) {
        note_user_activity();
        uint8_t idx = (uint8_t)strtoul(argv[2], NULL, 0);
        zy17w_rgb_test_single_led(idx, 120, 120, 120);
        shell_print(sh, "Lit single LED #%u (white)", idx);
        return 0;
    } else {
        shell_error(sh, "Unknown rgb mode: %s", argv[1]);
        return -EINVAL;
    }
    shell_print(sh, "RGB set to %s", argv[1]);
    return 0;
}

static int cmd_zy_diag_sleep_iso(const struct shell *sh, size_t argc, char **argv) {
    if (argc < 2) {
        shell_print(sh, "Usage: zy17w diag sleep_iso <0..5> [wake_sec]");
        shell_print(sh, "  0: Mode 6 production (ROW0..3 HIGH held + GPIO0-5 wake + POW HIGH)");
        shell_print(sh, "  1: No matrix hold / no GPIO wake (ONLY POW HIGH held)");
        shell_print(sh,
                    "  2: Ultra-isolated (ALL GPIOs Hi-Z + USB PHY off + all PD off + POW HIGH)");
        shell_print(sh, "  3: Ultra-isolated + POW Hi-Z float (NO hold on GPIO21)");
        shell_print(sh, "  4: Ultra-isolated + POW LOW held (MOSFET ON, black WS2812B)");
        shell_print(sh, "  5: Ultra-isolated + ROW/EC11/DI LOW held + POW HIGH");
        return -EINVAL;
    }
    uint8_t variant = (uint8_t)strtoul(argv[1], NULL, 0);
    uint32_t sec = (argc >= 3) ? (uint32_t)strtoul(argv[2], NULL, 0) : 10U;
    zy17w_deep_sleep_iso(variant, sec);
    return 0;
}

static int cmd_zy_studio_unlock(const struct shell *sh, size_t argc, char **argv) {
    ARG_UNUSED(argc);
    ARG_UNUSED(argv);
#if IS_ENABLED(CONFIG_ZMK_STUDIO)
    zmk_studio_core_unlock();
    shell_print(sh, "ZMK Studio UNLOCKED");
    return 0;
#else
    shell_error(sh, "CONFIG_ZMK_STUDIO disabled");
    return -ENOTSUP;
#endif
}

SHELL_STATIC_SUBCMD_SET_CREATE(
    sub_zy_pwr,
    SHELL_CMD_ARG(mode, NULL, "Set power mode <0..8> [wake_timer_sec]", cmd_zy_pwr_mode, 1, 2),
    SHELL_CMD_ARG(policy, NULL, "Set USB/Battery policy <auto|usb|battery>", cmd_zy_pwr_policy, 1,
                  1),
    SHELL_CMD_ARG(stats, NULL, "Show or reset RTC residency stats [reset]", cmd_zy_pwr_stats, 1, 1),
    SHELL_CMD_ARG(sweep, NULL, "Run auto sweep [sec]", cmd_zy_pwr_sweep, 1, 1),
    SHELL_CMD(reboot, NULL, "Cold reboot MCU", cmd_zy_pwr_reboot), SHELL_SUBCMD_SET_END);

SHELL_STATIC_SUBCMD_SET_CREATE(
    sub_zy_diag, SHELL_CMD(gpio, NULL, "Dump raw GPIO states", cmd_zy_diag_gpio),
    SHELL_CMD(matrix, NULL, "Scan raw 5x4 matrix and slide switch", cmd_zy_diag_matrix),
    SHELL_CMD_ARG(dial, NULL, "Test Surface Dial HID <cw|ccw|click|press|release|deg n>",
                  cmd_zy_diag_dial, 1, 2),
    SHELL_CMD_ARG(slider, NULL, "Inspect/control AI32C slider", cmd_zy_diag_slider, 1, 5),
    SHELL_CMD_ARG(rgb, NULL, "Test 6 lighting modes, colors, brightness or single LED",
                  cmd_zy_diag_rgb, 1, 2),
    SHELL_CMD_ARG(sleep_iso, NULL, "Deep-sleep current isolation probe <0..5> [wake_sec]",
                  cmd_zy_diag_sleep_iso, 1, 2),
    SHELL_SUBCMD_SET_END);

SHELL_STATIC_SUBCMD_SET_CREATE(sub_zy_studio,
                               SHELL_CMD(unlock, NULL, "Unlock ZMK Studio RPC session",
                                         cmd_zy_studio_unlock),
                               SHELL_SUBCMD_SET_END);

SHELL_STATIC_SUBCMD_SET_CREATE(
    sub_zy17w,
    SHELL_CMD(status, NULL, "Show system, USB/Battery policy, RTC stats, BLE & lighting",
              cmd_zy_status),
    SHELL_CMD(pwr, &sub_zy_pwr, "Power profiling modes, policy & RTC stats", NULL),
    SHELL_CMD(diag, &sub_zy_diag, "Hardware diagnostics (gpio/matrix/dial/slider/rgb)", NULL),
    SHELL_CMD(studio, &sub_zy_studio, "ZMK Studio control", NULL), SHELL_SUBCMD_SET_END);

SHELL_CMD_REGISTER(zy17w, &sub_zy17w, "ZY-17W hardware diagnostics, lighting & power bench", NULL);

#endif /* IS_ENABLED(CONFIG_SHELL) */
