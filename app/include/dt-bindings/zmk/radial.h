/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

/*
 * Microsoft Surface Dial / Windows Radial Controller HID commands.
 *
 * Encoding (32-bit behavior param1):
 *   - DIAL_PRESS (0x00000000): Radial controller button 1 press / hold / release
 *   - DIAL_ROTATE(deci_deg):   Bit 16 set + low 16 bits signed int16_t angle
 *                              in tenths of a degree (-3600 .. +3600).
 */

#define RADIAL_CMD_BUTTON_PRESS 0x00000000U
#define RADIAL_CMD_ROTATE_FLAG 0x00010000U

#define DIAL_PRESS RADIAL_CMD_BUTTON_PRESS
#define DIAL_BTN RADIAL_CMD_BUTTON_PRESS

#define DIAL_ROTATE(deci_deg) (RADIAL_CMD_ROTATE_FLAG | ((deci_deg) & 0xFFFFU))

/* Preset rotation steps (in 0.1 degree units, matching Surface Dial ergonomics) */
#define DIAL_CW_FINE DIAL_ROTATE(50)       /* +5.0 deg */
#define DIAL_CCW_FINE DIAL_ROTATE(-50)     /* -5.0 deg */
#define DIAL_CW DIAL_ROTATE(150)           /* +15.0 deg (1 detent of 24-detent dial) */
#define DIAL_CCW DIAL_ROTATE(-150)         /* -15.0 deg */
#define DIAL_CW_COARSE DIAL_ROTATE(300)    /* +30.0 deg */
#define DIAL_CCW_COARSE DIAL_ROTATE(-300)  /* -30.0 deg */
