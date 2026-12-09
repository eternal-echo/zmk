/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/device.h>

enum ai32c_slider_zone {
    AI32C_ZONE_NONE = 0,
    AI32C_ZONE_TOP = 1,
    AI32C_ZONE_MID = 2,
    AI32C_ZONE_BOT = 3,
};

struct ai32c_slider_status {
    bool enabled;
    uint8_t current_zone;
    uint8_t state;
    uint32_t event_count;
    uint16_t debounce_ms;
    uint16_t long_press_ms;
    uint16_t hold_repeat_delay_ms;
    uint16_t repeat_period_ms;
};

int ai32c_slider_set_enabled(const struct device *dev, bool enabled);
bool ai32c_slider_is_enabled(const struct device *dev);
int ai32c_slider_get_status(const struct device *dev, struct ai32c_slider_status *status);
int ai32c_slider_set_timings(const struct device *dev, uint16_t debounce_ms,
                             uint16_t long_press_ms, uint16_t hold_repeat_delay_ms,
                             uint16_t repeat_period_ms);
int ai32c_slider_inject_code(const struct device *dev, uint16_t key_code);
