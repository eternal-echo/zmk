/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

/*
 * ZY-17W standardized power profiling modes for multimeter / PPK2 evaluation.
 * Callable both from USB Shell (`zy17w pwr mode <n>`) and cordlessly via
 * the `&zy_pwr <mode>` keymap behavior (Layer 3: Power Bench).
 */
#define ZY_PWR_ACTIVE_RGB_HIGH 0   /* Active BLE + WS2812B 100% white (peak load) */
#define ZY_PWR_ACTIVE_RGB_LOW 1    /* Active BLE + WS2812B 20% solid (typical backlit) */
#define ZY_PWR_ACTIVE_RGB_OFF 2    /* Active BLE + RGB OFF + POW_PIN MOSFET cut */
#define ZY_PWR_BLE_IDLE 3          /* Connected BLE idle (latency=30) + RGB OFF */
#define ZY_PWR_BLE_ADV 4           /* Disconnected BLE advertising + RGB OFF */
#define ZY_PWR_RADIO_OFF 5         /* BLE radio disabled + RGB OFF (MCU/PCB baseline) */
#define ZY_PWR_DEEP_SLEEP_OPT 6    /* Deep sleep: XTAL AUTO + Pad Hold + GPIO0-5 wakeup */
#define ZY_PWR_DEEP_SLEEP_STOCK 7  /* Deep sleep: XTAL ON (Zephyr stock reference) */
#define ZY_PWR_SWEEP 8             /* Auto-sweep modes 0..6 (12s each) with LED cue */
