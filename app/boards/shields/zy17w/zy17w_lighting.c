/*
 * Copyright (c) 2026 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * ZY-17W 6-Mode WS2812B Lighting Engine & Behavior (&zy_rgb)
 *
 * Hardware:
 *   - 18x WS2812B on SPI2 MOSI (GPIO20), GRB byte order
 *       LED #0      : Right-sidebar status indicator (Layer / BLE / Sweep cue)
 *       LED #1..17  : 17 per-key RGB LEDs
 *   - POW_PIN (GPIO21) active-low MOSFET gate via zmk,ext-power-generic
 *
 * Key engineering improvements over stock rgb_underglow:
 *   1. Mode 0 defaults to crisp Pure White Worklight (R=G=B).
 *   2. Static modes (Pure White, Warm White, Eco Indicator) run at 0 Hz timer
 *      after latching — zero periodic 50 ms CPU/SPI wakeups.
 *   3. Reactive Key Glow automatically stops its fade timer once keys go dark.
 *   4. Safe MOSFET power-on (6 ms settle + double latch) and safe power-off
 *      (all-black frame + 3 ms drain + MOSFET cut) prevent white flashes and
 *      eliminate 10-18 mA WS2812B idle dark current.
 */

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/led_strip.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>

#include <drivers/behavior.h>
#include <drivers/ext_power.h>
#include <dt-bindings/zmk/zy17w_rgb.h>

#include <zmk/ble.h>
#include <zmk/event_manager.h>
#include <zmk/events/ble_active_profile_changed.h>
#include <zmk/events/layer_state_changed.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/keymap.h>
#include <zmk/workqueue.h>

#include "zy17w_lighting.h"

LOG_MODULE_REGISTER(zy17w_rgb, CONFIG_ZMK_LOG_LEVEL);

#if DT_HAS_CHOSEN(zmk_underglow)
#define STRIP_NODE      DT_CHOSEN(zmk_underglow)
#define STRIP_LEN       DT_PROP(STRIP_NODE, chain_length)
#define SPI_ONE_FRAME   DT_PROP(STRIP_NODE, spi_one_frame)
#define SPI_ZERO_FRAME  DT_PROP(STRIP_NODE, spi_zero_frame)
#define SPI_RESET_US    DT_PROP_OR(STRIP_NODE, reset_delay, 500)
#else
#define STRIP_LEN       18
#define SPI_ONE_FRAME   0xF0
#define SPI_ZERO_FRAME  0xC0
#define SPI_RESET_US    500
#endif

/*
 * Prepend 16 zero bytes (20 us solid LOW) and append 16 zero bytes in a single
 * contiguous SPI2 DMA transfer. On ESP32-C3, SPI2 preloads MOSI with bit 7 of
 * byte 0 during CS setup before SCK starts, which stretches LED #0's G7 pulse
 * into a '1' (causing LED #0 to glow green when OFF). With leading 0x00 bytes,
 * MOSI stays solidly LOW during startup and LED #0's first pulse is launched
 * on a locked, jitter-free SPI clock edge.
 */
#define SPI_PREFIX_ZEROS 16
#define SPI_SUFFIX_ZEROS 16
#define SPI_TX_BUF_SIZE  (SPI_PREFIX_ZEROS + (STRIP_LEN * 3 * 8) + SPI_SUFFIX_ZEROS)

#if DT_HAS_CHOSEN(zmk_underglow)
static const struct spi_dt_spec strip_spi = SPI_DT_SPEC_GET(
    STRIP_NODE, SPI_OP_MODE_MASTER | SPI_TRANSFER_MSB | SPI_WORD_SET(8), 0);
#endif

static K_MUTEX_DEFINE(strip_lock);
static uint8_t __aligned(4) spi_tx_buf[SPI_TX_BUF_SIZE];
static const struct led_rgb black_frame[STRIP_LEN];

#define ANIM_PERIOD_MS     35
#define REACTIVE_DECAY     16
#define USB_MAX_BRI        100
#define BATTERY_MAX_BRI    50
#define DEFAULT_BRI        35

struct zy_rgb_persist {
    uint8_t mode;
    uint8_t brightness;
    uint8_t on;
    uint8_t reserved;
};

static struct zy_rgb_persist cfg = {
    .mode = ZY_LED_MODE_WHITE,
    .brightness = DEFAULT_BRI,
    .on = 0,
};

static bool mosfet_active;
static bool off_sync_pending;
static bool idle_suspended;
static bool saved_on_before_idle;
static bool battery_eco_cap;
static bool force_override;

static uint16_t anim_step;
static uint8_t reactive_level[STRIP_LEN];
static struct led_rgb frame_buf[STRIP_LEN];

static struct k_work render_work;
static struct k_work_delayable anim_work;
static struct k_work_delayable save_work;

/*
 * Map keymap position (0..17) to WS2812B chain index (0..17).
 * Pos 11 is EC11 push switch -> maps to side indicator LED #0.
 * Other 17 keys map to LED #1..17 (can be visually verified with `zy17w diag rgb led <idx>`).
 */
static const uint8_t pos_to_led[18] = {
    1,  2,  3,  4,  /* Row 0: Num, /, *, - */
    5,  6,  7,  8,  /* Row 1: 7, 8, 9, + */
    9,  10, 11, 0,  /* Row 2: 4, 5, 6, EC11 push (LED #0) */
    12, 13, 14, 15, /* Row 3: 1, 2, 3, Enter */
    16, 17          /* Row 4: 0, . */
};

static const struct device *get_ext_power(void) {
#if IS_ENABLED(CONFIG_ZMK_EXT_POWER) && DT_HAS_COMPAT_STATUS_OKAY(zmk_ext_power_generic)
    const struct device *dev = DEVICE_DT_GET(DT_INST(0, zmk_ext_power_generic));
    return device_is_ready(dev) ? dev : NULL;
#else
    return NULL;
#endif
}

static uint8_t effective_bri_pct(void) {
    uint8_t cap = battery_eco_cap ? BATTERY_MAX_BRI : USB_MAX_BRI;
    uint8_t b = cfg.brightness;
    if (b > cap) {
        b = cap;
    }
    return b;
}

static inline uint8_t scale_u8(uint8_t v, uint8_t pct) {
    return (uint8_t)(((uint32_t)v * (uint32_t)pct) / 100U);
}

static struct led_rgb hsv_to_rgb(uint16_t h, uint8_t s, uint8_t v_pct) {
    uint8_t v = (uint8_t)(((uint32_t)v_pct * 255U) / 100U);
    if (s == 0 || v == 0) {
        return (struct led_rgb){.r = v, .g = v, .b = v};
    }

    h %= 360U;
    uint8_t region = h / 60U;
    uint8_t rem = (uint8_t)(((h % 60U) * 255U) / 60U);

    uint8_t p = (uint8_t)(((uint32_t)v * (255U - s)) / 255U);
    uint8_t q = (uint8_t)(((uint32_t)v * (255U - (((uint32_t)s * rem) / 255U))) / 255U);
    uint8_t t = (uint8_t)(((uint32_t)v * (255U - (((uint32_t)s * (255U - rem)) / 255U))) / 255U);

    switch (region) {
    case 0:
        return (struct led_rgb){.r = v, .g = t, .b = p};
    case 1:
        return (struct led_rgb){.r = q, .g = v, .b = p};
    case 2:
        return (struct led_rgb){.r = p, .g = v, .b = t};
    case 3:
        return (struct led_rgb){.r = p, .g = q, .b = v};
    case 4:
        return (struct led_rgb){.r = t, .g = p, .b = v};
    default:
        return (struct led_rgb){.r = v, .g = p, .b = q};
    }
}

/* Compute right-sidebar LED #0 indicator color from active layer & BLE status */
static struct led_rgb compute_indicator_led0(uint8_t bri_pct) {
    uint8_t ind_bri = bri_pct < 15U ? 15U : bri_pct;
    if (ind_bri > 45U) {
        ind_bri = 45U;
    }

    uint8_t layer = zmk_keymap_highest_layer_active();
    switch (layer) {
    case 1: /* Fn layer: Amber */
        return (struct led_rgb){
            .r = scale_u8(255, ind_bri),
            .g = scale_u8(150, ind_bri),
            .b = 0,
        };
    case 2: /* Surface Dial layer: Purple */
        return (struct led_rgb){
            .r = scale_u8(180, ind_bri),
            .g = scale_u8(40, ind_bri),
            .b = scale_u8(255, ind_bri),
        };
    case 3: /* Power Bench layer: Red */
        return (struct led_rgb){
            .r = scale_u8(255, ind_bri),
            .g = scale_u8(20, ind_bri),
            .b = scale_u8(20, ind_bri),
        };
    default: /* Layer 0 Numpad: White if BLE connected, Soft Blue if waiting */
#if IS_ENABLED(CONFIG_ZMK_BLE)
        if (!zmk_ble_active_profile_is_connected()) {
            return (struct led_rgb){
                .r = scale_u8(20, ind_bri),
                .g = scale_u8(100, ind_bri),
                .b = scale_u8(255, ind_bri),
            };
        }
#endif
        return (struct led_rgb){
            .r = scale_u8(255, ind_bri),
            .g = scale_u8(255, ind_bri),
            .b = scale_u8(255, ind_bri),
        };
    }
}

static bool ensure_mosfet_on(void) {
    const struct device *ep = get_ext_power();
    bool hw_off = ep ? (ext_power_get(ep) == 0) : !mosfet_active;
    bool cold_power_on = !mosfet_active || hw_off;
    if (ep && cold_power_on) {
        ext_power_enable(ep);
        k_msleep(6); /* Allow MOSFET + WS2812B bypass caps to stabilize */
    }
    mosfet_active = true;
    return cold_power_on;
}

static inline void serialize_byte_ws2812(uint8_t *dst, uint8_t val) {
    for (int bit = 7; bit >= 0; bit--) {
        *dst++ = (val & BIT(bit)) ? SPI_ONE_FRAME : SPI_ZERO_FRAME;
    }
}

static int strip_write_glitch_free(const struct led_rgb *pixels, size_t count) {
#if DT_HAS_CHOSEN(zmk_underglow)
    if (!spi_is_ready_dt(&strip_spi)) {
        return -ENODEV;
    }

    size_t n = (count < STRIP_LEN) ? count : STRIP_LEN;
    size_t total_len = SPI_PREFIX_ZEROS + (n * 3U * 8U) + SPI_SUFFIX_ZEROS;

    k_mutex_lock(&strip_lock, K_FOREVER);

    memset(spi_tx_buf, 0x00, SPI_PREFIX_ZEROS);
    uint8_t *p = &spi_tx_buf[SPI_PREFIX_ZEROS];
    for (size_t i = 0; i < n; i++) {
        /* WS2812B GRB wire order */
        serialize_byte_ws2812(p, pixels[i].g);
        p += 8;
        serialize_byte_ws2812(p, pixels[i].r);
        p += 8;
        serialize_byte_ws2812(p, pixels[i].b);
        p += 8;
    }
    memset(p, 0x00, SPI_SUFFIX_ZEROS);

    struct spi_buf buf = {
        .buf = spi_tx_buf,
        .len = total_len,
    };
    const struct spi_buf_set tx = {
        .buffers = &buf,
        .count = 1,
    };

    int rc = spi_write_dt(&strip_spi, &tx);
    k_usleep(SPI_RESET_US);

    k_mutex_unlock(&strip_lock);
    return rc;
#else
    ARG_UNUSED(pixels);
    ARG_UNUSED(count);
    return 0;
#endif
}

static void push_frame(bool double_latch) {
    int rc = strip_write_glitch_free(frame_buf, STRIP_LEN);
    if (rc < 0) {
        LOG_ERR("WS2812 SPI write failed (%d)", rc);
        return;
    }
    if (double_latch) {
        k_msleep(2);
        strip_write_glitch_free(frame_buf, STRIP_LEN);
    }
}

static bool mode_needs_animation(uint8_t mode) {
    if (mode == ZY_LED_MODE_BREATHE || mode == ZY_LED_MODE_SWIRL) {
        return true;
    }
    if (mode == ZY_LED_MODE_REACTIVE) {
        for (size_t i = 0; i < STRIP_LEN; i++) {
            if (reactive_level[i] > 0) {
                return true;
            }
        }
    }
    return false;
}

static void render_current_frame(void) {
    if (force_override) {
        return;
    }

    if (!cfg.on || idle_suspended) {
        k_work_cancel_delayable(&anim_work);
        if (mosfet_active || off_sync_pending) {
            off_sync_pending = false;
            zy17w_rgb_safe_off();
        }
        return;
    }

    bool cold = ensure_mosfet_on();
    uint8_t bri = effective_bri_pct();
    uint8_t active_layer = zmk_keymap_highest_layer_active();
    memset(frame_buf, 0, sizeof(frame_buf));

    switch (cfg.mode) {
    case ZY_LED_MODE_WHITE: {
        uint8_t w = (uint8_t)(((uint32_t)bri * 255U) / 100U);
        for (size_t i = 0; i < STRIP_LEN; i++) {
            frame_buf[i] = (struct led_rgb){.r = w, .g = w, .b = w};
        }
        break;
    }

    case ZY_LED_MODE_WARM: {
        /* ~3800K warm white across all 18 LEDs */
        uint8_t r = scale_u8(255, bri);
        uint8_t g = scale_u8(194, bri);
        uint8_t b = scale_u8(108, bri);
        for (size_t i = 0; i < STRIP_LEN; i++) {
            frame_buf[i] = (struct led_rgb){.r = r, .g = g, .b = b};
        }
        break;
    }

    case ZY_LED_MODE_ECO:
        /* Keys remain OFF; only rightmost LED #0 status dot is illuminated */
        frame_buf[0] = compute_indicator_led0(bri);
        break;

    case ZY_LED_MODE_BREATHE: {
        /* Smooth quadratic wave: 0..100..0 over ~3.5 s across all 18 LEDs */
        uint16_t phase = anim_step % 200U;
        uint16_t tri = phase < 100U ? phase : (200U - phase);
        uint8_t wave_pct = (uint8_t)(((uint32_t)tri * (uint32_t)tri) / 100U);
        uint8_t cur_bri = (uint8_t)(4U + (((uint32_t)bri * wave_pct) / 100U));
        uint8_t w = (uint8_t)(((uint32_t)cur_bri * 255U) / 100U);
        for (size_t i = 0; i < STRIP_LEN; i++) {
            frame_buf[i] = (struct led_rgb){.r = w, .g = w, .b = w};
        }
        anim_step = (anim_step + 2U) % 200U;
        break;
    }

    case ZY_LED_MODE_REACTIVE: {
        for (size_t i = 0; i < STRIP_LEN; i++) {
            uint8_t lvl = reactive_level[i];
            if (lvl > 0) {
                uint8_t eff = (uint8_t)(((uint32_t)lvl * bri) / 100U);
                frame_buf[i] = (struct led_rgb){.r = eff, .g = eff, .b = eff};
                reactive_level[i] = (lvl > REACTIVE_DECAY) ? (lvl - REACTIVE_DECAY) : 0;
            }
        }
        break;
    }

    case ZY_LED_MODE_SWIRL: {
        for (size_t i = 0; i < STRIP_LEN; i++) {
            uint16_t hue = ((uint16_t)(i * (360U / STRIP_LEN)) + anim_step) % 360U;
            frame_buf[i] = hsv_to_rgb(hue, 255, bri);
        }
        anim_step = (anim_step + 4U) % 360U;
        break;
    }

    default:
        break;
    }

    /*
     * Only override rightmost LED #0 with layer color when switched off Layer 0
     * (Fn=Amber, Dial=Purple, Power=Red); on Layer 0 all 18 LEDs stay unified.
     */
    if (active_layer != 0 && cfg.mode != ZY_LED_MODE_ECO) {
        frame_buf[0] = compute_indicator_led0(bri);
    }

    push_frame(cold);

    if (mode_needs_animation(cfg.mode)) {
        k_work_reschedule_for_queue(zmk_workqueue_lowprio_work_q(), &anim_work,
                                    K_MSEC(ANIM_PERIOD_MS));
    } else {
        k_work_cancel_delayable(&anim_work);
    }
}

static void render_work_handler(struct k_work *work) {
    ARG_UNUSED(work);
    render_current_frame();
}

static void anim_work_handler(struct k_work *work) {
    ARG_UNUSED(work);
    render_current_frame();
}

static void request_render(void) {
    k_work_submit_to_queue(zmk_workqueue_lowprio_work_q(), &render_work);
}

/* =========================================================================
 * NVS Settings Persistence ("zy17w/rgb")
 * ========================================================================= */
#if IS_ENABLED(CONFIG_SETTINGS)
static void save_work_handler(struct k_work *work) {
    ARG_UNUSED(work);
    settings_save_one("zy17w/rgb", &cfg, sizeof(cfg));
}

static void schedule_save(void) {
    k_work_reschedule(&save_work, K_MSEC(CONFIG_ZMK_SETTINGS_SAVE_DEBOUNCE));
}

static int zy_rgb_settings_set(const char *name, size_t len, settings_read_cb read_cb,
                               void *cb_arg) {
    const char *next;
    if (settings_name_steq(name, "rgb", &next) && !next) {
        if (len != sizeof(cfg)) {
            return -EINVAL;
        }
        struct zy_rgb_persist loaded;
        int rc = read_cb(cb_arg, &loaded, sizeof(loaded));
        if (rc >= 0) {
            if (loaded.mode < ZY_LED_MODE_COUNT) {
                cfg.mode = loaded.mode;
            }
            if (loaded.brightness >= 5 && loaded.brightness <= 100) {
                cfg.brightness = loaded.brightness;
            }
            cfg.on = loaded.on ? 1 : 0;
            return 0;
        }
        return rc;
    }
    return -ENOENT;
}

SETTINGS_STATIC_HANDLER_DEFINE(zy17w_rgb_settings, "zy17w", NULL, zy_rgb_settings_set, NULL, NULL);
#else
static void schedule_save(void) {}
#endif

/* =========================================================================
 * Public API
 * ========================================================================= */
const char *zy17w_rgb_mode_name(uint8_t mode) {
    switch (mode) {
    case ZY_LED_MODE_WHITE:
        return "Pure White";
    case ZY_LED_MODE_WARM:
        return "Warm White";
    case ZY_LED_MODE_ECO:
        return "Eco Indicator (LED#0)";
    case ZY_LED_MODE_BREATHE:
        return "White Breathe";
    case ZY_LED_MODE_REACTIVE:
        return "Reactive Key Glow";
    case ZY_LED_MODE_SWIRL:
        return "Rainbow Swirl";
    default:
        return "Unknown";
    }
}

void zy17w_rgb_get_status(struct zy17w_rgb_status *out) {
    if (!out) {
        return;
    }
    out->on = (cfg.on != 0) && !idle_suspended;
    out->mosfet_on = mosfet_active;
    out->mode = cfg.mode;
    out->brightness = effective_bri_pct();
    out->max_brightness = battery_eco_cap ? BATTERY_MAX_BRI : USB_MAX_BRI;
}

void zy17w_rgb_set_battery_cap(bool battery_eco) {
    if (battery_eco_cap == battery_eco) {
        return;
    }
    battery_eco_cap = battery_eco;
    if (cfg.on && !idle_suspended && !force_override) {
        request_render();
    }
}

void zy17w_rgb_safe_off(void) {
    k_work_cancel_delayable(&anim_work);
    /*
     * Stage 1: Double-latch glitch-free all-black across all 18 LEDs while rail
     * is still powered, so every WS2812B clears cleanly before MOSFET cut.
     */
    strip_write_glitch_free(black_frame, STRIP_LEN);
    k_msleep(2);
    strip_write_glitch_free(black_frame, STRIP_LEN);
    k_msleep(3);

    /* Stage 2: Cut POW_PIN (GPIO21) MOSFET */
    const struct device *ep = get_ext_power();
    if (ep) {
        ext_power_disable(ep);
    }
    mosfet_active = false;

    /*
     * Stage 3: Wait 15 ms for GPIO21 switching edge & rail decoupling caps to
     * settle, then send a 1-pixel glitch-free black frame to LED #0 only.
     * If LED #0 stays powered (un-gated rail or USB 5V partial P-MOSFET
     * conduction) and latched a crosstalk/bounce bit during Stage 2, this wipes
     * LED #0 pitch black while keeping LED #0's DO pin solidly LOW (zero
     * back-powering into powered-off LED #1..17).
     */
    k_msleep(15);
    strip_write_glitch_free(black_frame, 1);
    k_msleep(2);
    strip_write_glitch_free(black_frame, 1);
}

void zy17w_rgb_set_on(bool on, bool save) {
    force_override = false;
    idle_suspended = false;
    cfg.on = on ? 1 : 0;
    if (!on) {
        off_sync_pending = true;
    }
    anim_step = 0;
    request_render();
    if (save) {
        schedule_save();
    }
}

void zy17w_rgb_set_mode(uint8_t mode, bool turn_on, bool save) {
    if (mode >= ZY_LED_MODE_COUNT) {
        return;
    }
    force_override = false;
    idle_suspended = false;
    cfg.mode = mode;
    if (turn_on) {
        cfg.on = 1;
    }
    anim_step = 0;
    memset(reactive_level, 0, sizeof(reactive_level));
    LOG_INF("ZY-17W Lighting Mode -> %u (%s), on=%u, bri=%u%%", cfg.mode,
            zy17w_rgb_mode_name(cfg.mode), cfg.on, effective_bri_pct());
    request_render();
    if (save) {
        schedule_save();
    }
}

void zy17w_rgb_set_brightness(uint8_t bri, bool turn_on, bool save) {
    force_override = false;
    idle_suspended = false;
    if (bri < 5) {
        bri = 5;
    } else if (bri > 100) {
        bri = 100;
    }
    cfg.brightness = bri;
    if (turn_on) {
        cfg.on = 1;
    }
    request_render();
    if (save) {
        schedule_save();
    }
}

void zy17w_rgb_step_brightness(int8_t delta) {
    uint8_t cap = battery_eco_cap ? BATTERY_MAX_BRI : USB_MAX_BRI;

    if (delta > 0) {
        if (!cfg.on || idle_suspended) {
            uint8_t start = (uint8_t)delta;
            if (start > cap) {
                start = cap;
            }
            zy17w_rgb_set_brightness(start, true, true);
            return;
        }
        int next = (int)effective_bri_pct() + delta;
        if (next > cap) {
            next = cap;
        }
        zy17w_rgb_set_brightness((uint8_t)next, true, true);
    } else if (delta < 0) {
        if (!cfg.on || idle_suspended) {
            return;
        }
        int next = (int)effective_bri_pct() + delta;
        if (next < 5) {
            /* Sliding all the way down turns off lighting & cuts MOSFET cleanly */
            zy17w_rgb_set_on(false, true);
            return;
        }
        zy17w_rgb_set_brightness((uint8_t)next, true, true);
    }
}

void zy17w_rgb_cycle_mode(int8_t dir) {
    int next = ((int)cfg.mode + ZY_LED_MODE_COUNT + dir) % ZY_LED_MODE_COUNT;
    zy17w_rgb_set_mode((uint8_t)next, true, true);
}

void zy17w_rgb_force_solid_rgb(uint8_t r, uint8_t g, uint8_t b, uint8_t bri_pct) {
    force_override = true;
    k_work_cancel_delayable(&anim_work);
    bool cold = ensure_mosfet_on();
    uint8_t sr = scale_u8(r, bri_pct);
    uint8_t sg = scale_u8(g, bri_pct);
    uint8_t sb = scale_u8(b, bri_pct);
    for (size_t i = 0; i < STRIP_LEN; i++) {
        frame_buf[i] = (struct led_rgb){.r = sr, .g = sg, .b = sb};
    }
    push_frame(cold);
}

void zy17w_rgb_flash_cue(uint8_t count, uint8_t r, uint8_t g, uint8_t b) {
    k_work_cancel_delayable(&anim_work);
    bool cold = ensure_mosfet_on();
    for (uint8_t i = 0; i < count; i++) {
        memset(frame_buf, 0, sizeof(frame_buf));
        frame_buf[0] = (struct led_rgb){.r = r, .g = g, .b = b};
        push_frame(cold && i == 0);
        k_msleep(90);

        memset(frame_buf, 0, sizeof(frame_buf));
        push_frame(false);
        k_msleep(90);
    }
}

void zy17w_rgb_test_single_led(uint8_t idx, uint8_t r, uint8_t g, uint8_t b) {
    if (idx >= STRIP_LEN) {
        return;
    }
    force_override = true;
    k_work_cancel_delayable(&anim_work);
    bool cold = ensure_mosfet_on();
    memset(frame_buf, 0, sizeof(frame_buf));
    frame_buf[idx] = (struct led_rgb){.r = r, .g = g, .b = b};
    push_frame(cold);
}

void zy17w_rgb_idle_suspend(void) {
    if (idle_suspended) {
        return;
    }
    saved_on_before_idle = (cfg.on != 0);
    idle_suspended = true;
    force_override = false;
    k_work_cancel_delayable(&anim_work);
    if (mosfet_active) {
        zy17w_rgb_safe_off();
    }
}

void zy17w_rgb_idle_resume(void) {
    if (!idle_suspended) {
        return;
    }
    idle_suspended = false;
    if (saved_on_before_idle && cfg.on) {
        request_render();
    }
}

/* =========================================================================
 * Event Listeners: Layer Change, BLE Profile Change, Key Press (Reactive)
 * ========================================================================= */
static int zy_rgb_event_listener(const zmk_event_t *eh) {
    const struct zmk_position_state_changed *pos_ev = as_zmk_position_state_changed(eh);
    if (pos_ev) {
        if (idle_suspended) {
            zy17w_rgb_idle_resume();
        }
        if (cfg.on && !force_override && cfg.mode == ZY_LED_MODE_REACTIVE && pos_ev->state) {
            if (pos_ev->position < ARRAY_SIZE(pos_to_led)) {
                reactive_level[pos_to_led[pos_ev->position]] = 255;
                request_render();
            }
        }
        return ZMK_EV_EVENT_BUBBLE;
    }

    if (as_zmk_layer_state_changed(eh) || as_zmk_ble_active_profile_changed(eh)) {
        if (cfg.on && !idle_suspended && !force_override) {
            request_render();
        }
        return ZMK_EV_EVENT_BUBBLE;
    }

    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(zy17w_rgb_listener, zy_rgb_event_listener);
ZMK_SUBSCRIPTION(zy17w_rgb_listener, zmk_position_state_changed);
ZMK_SUBSCRIPTION(zy17w_rgb_listener, zmk_layer_state_changed);
ZMK_SUBSCRIPTION(zy17w_rgb_listener, zmk_ble_active_profile_changed);

static int zy17w_lighting_init(void) {
    k_work_init(&render_work, render_work_handler);
    k_work_init_delayable(&anim_work, anim_work_handler);
#if IS_ENABLED(CONFIG_SETTINGS)
    k_work_init_delayable(&save_work, save_work_handler);
#endif
    /* Start false so the first power-on always enables MOSFET & double-latches */
    mosfet_active = false;
    return 0;
}

SYS_INIT(zy17w_lighting_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

/* =========================================================================
 * ZMK Behavior Driver: zmk,behavior-zy17w-rgb (&zy_rgb <action>)
 * ========================================================================= */
#define DT_DRV_COMPAT zmk_behavior_zy17w_rgb

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
static const struct behavior_parameter_value_metadata zy_rgb_values[] = {
    {.display_name = "Toggle On/Off",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = ZY_RGB_TOG},
    {.display_name = "Next Mode",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = ZY_RGB_NEXT},
    {.display_name = "Previous Mode",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = ZY_RGB_PREV},
    {.display_name = "Brightness Up",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = ZY_RGB_BRI_UP},
    {.display_name = "Brightness Down",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = ZY_RGB_BRI_DN},
    {.display_name = "Mode 0: Pure White",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = ZY_RGB_MODE_WHITE},
    {.display_name = "Mode 1: Warm White",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = ZY_RGB_MODE_WARM},
    {.display_name = "Mode 2: Eco Indicator",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = ZY_RGB_MODE_ECO},
    {.display_name = "Mode 3: White Breathe",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = ZY_RGB_MODE_BREATHE},
    {.display_name = "Mode 4: Reactive Glow",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = ZY_RGB_MODE_REACTIVE},
    {.display_name = "Mode 5: Rainbow Swirl",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = ZY_RGB_MODE_SWIRL},
};

static const struct behavior_parameter_metadata_set zy_rgb_metadata_set[] = {{
    .param1_values = zy_rgb_values,
    .param1_values_len = ARRAY_SIZE(zy_rgb_values),
}};

static const struct behavior_parameter_metadata zy_rgb_metadata = {
    .sets_len = ARRAY_SIZE(zy_rgb_metadata_set),
    .sets = zy_rgb_metadata_set,
};
#endif

static int zy_rgb_binding_pressed(struct zmk_behavior_binding *binding,
                                  struct zmk_behavior_binding_event event) {
    ARG_UNUSED(event);

    switch (binding->param1) {
    case ZY_RGB_TOG:
        zy17w_rgb_set_on(cfg.on == 0 || idle_suspended, true);
        break;
    case ZY_RGB_NEXT:
        zy17w_rgb_cycle_mode(1);
        break;
    case ZY_RGB_PREV:
        zy17w_rgb_cycle_mode(-1);
        break;
    case ZY_RGB_BRI_UP:
        zy17w_rgb_step_brightness(15);
        break;
    case ZY_RGB_BRI_DN:
        zy17w_rgb_step_brightness(-15);
        break;
    case ZY_RGB_MODE_WHITE:
        zy17w_rgb_set_mode(ZY_LED_MODE_WHITE, true, true);
        break;
    case ZY_RGB_MODE_WARM:
        zy17w_rgb_set_mode(ZY_LED_MODE_WARM, true, true);
        break;
    case ZY_RGB_MODE_ECO:
        zy17w_rgb_set_mode(ZY_LED_MODE_ECO, true, true);
        break;
    case ZY_RGB_MODE_BREATHE:
        zy17w_rgb_set_mode(ZY_LED_MODE_BREATHE, true, true);
        break;
    case ZY_RGB_MODE_REACTIVE:
        zy17w_rgb_set_mode(ZY_LED_MODE_REACTIVE, true, true);
        break;
    case ZY_RGB_MODE_SWIRL:
        zy17w_rgb_set_mode(ZY_LED_MODE_SWIRL, true, true);
        break;
    default:
        LOG_WRN("Unknown zy_rgb action %u", binding->param1);
        break;
    }

    return ZMK_BEHAVIOR_OPAQUE;
}

static int zy_rgb_binding_released(struct zmk_behavior_binding *binding,
                                   struct zmk_behavior_binding_event event) {
    ARG_UNUSED(binding);
    ARG_UNUSED(event);
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api zy_rgb_driver_api = {
    .binding_pressed = zy_rgb_binding_pressed,
    .binding_released = zy_rgb_binding_released,
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
    .parameter_metadata = &zy_rgb_metadata,
#endif
};

#define ZY_RGB_INST(n)                                                                             \
    BEHAVIOR_DT_INST_DEFINE(n, NULL, NULL, NULL, NULL, POST_KERNEL,                                \
                            CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &zy_rgb_driver_api);

DT_INST_FOREACH_STATUS_OKAY(ZY_RGB_INST)

#endif /* DT_HAS_COMPAT_STATUS_OKAY(zmk_behavior_zy17w_rgb) */
