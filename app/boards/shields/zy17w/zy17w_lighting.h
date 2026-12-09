/*
 * Copyright (c) 2026 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

enum zy17w_rgb_mode {
    ZY_LED_MODE_WHITE = 0,    /* Pure White Worklight (Static, 0 Hz polling) */
    ZY_LED_MODE_WARM = 1,     /* Warm White ~3800K (Static, 0 Hz polling) */
    ZY_LED_MODE_ECO = 2,      /* LED #0 Layer/BLE Indicator Only (Keys OFF) */
    ZY_LED_MODE_BREATHE = 3,  /* Pure White Smooth Breathe */
    ZY_LED_MODE_REACTIVE = 4, /* Key-Press Reactive Fade (0 Hz when idle) */
    ZY_LED_MODE_SWIRL = 5,    /* Rainbow Swirl */
    ZY_LED_MODE_COUNT = 6,
};

struct zy17w_rgb_status {
    bool on;
    bool mosfet_on;
    uint8_t mode;
    uint8_t brightness; /* 0..100 */
    uint8_t max_brightness;
};

const char *zy17w_rgb_mode_name(uint8_t mode);
void zy17w_rgb_get_status(struct zy17w_rgb_status *out);

void zy17w_rgb_set_battery_cap(bool battery_eco);
void zy17w_rgb_set_on(bool on, bool save);
void zy17w_rgb_set_mode(uint8_t mode, bool turn_on, bool save);
void zy17w_rgb_set_brightness(uint8_t bri, bool turn_on, bool save);
void zy17w_rgb_step_brightness(int8_t delta);
void zy17w_rgb_cycle_mode(int8_t dir);

/* Safe blackout + 3 ms drain + MOSFET cut (prevents residual-charge white flash) */
void zy17w_rgb_safe_off(void);

/* Power Bench & Diagnostics helpers */
void zy17w_rgb_force_solid_rgb(uint8_t r, uint8_t g, uint8_t b, uint8_t bri_pct);
void zy17w_rgb_flash_cue(uint8_t count, uint8_t r, uint8_t g, uint8_t b);
void zy17w_rgb_test_single_led(uint8_t idx, uint8_t r, uint8_t g, uint8_t b);

/* Auto idle dim-off & instant wake restore */
void zy17w_rgb_idle_suspend(void);
void zy17w_rgb_idle_resume(void);
