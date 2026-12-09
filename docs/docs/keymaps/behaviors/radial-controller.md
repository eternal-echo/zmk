---
title: Radial Controller Behavior
sidebar_label: Radial Controller
---

## Summary

The Radial Controller behavior sends native Microsoft Surface Dial / Windows Radial Controller HID input reports (Usage Page `0x01`, Usage `0x0E` — System Multi-Axis Controller, with 1-bit Button 1 and 15-bit signed relative Dial rotation in tenths of a degree). Both Windows (native Radial Controller wheel menus) and Linux (`REL_DIAL` + `BTN_0`) recognize the device without custom host drivers.

### Enabling Radial Controller Support

Enable the HID Radial Controller report collection in your shield or keyboard `.conf` file:

```ini
CONFIG_ZMK_HID_RADIAL_CONTROLLER=y
```

### Behavior Binding

Include the radial controller header in your keymap:

```dts
#include <dt-bindings/zmk/radial.h>
```

- Reference: `&dial`
- Parameter #1: Button command (`DIAL_PRESS`) or signed rotation step (`DIAL_ROTATE(deci_deg)`, or preset constants `DIAL_CW_FINE`, `DIAL_CCW_FINE`, `DIAL_CW`, `DIAL_CCW`, `DIAL_CW_COARSE`, `DIAL_CCW_COARSE`)

#### Preset Rotation Macros

| Macro                                | Rotation Step                                               |
| ------------------------------------ | ----------------------------------------------------------- |
| `DIAL_PRESS` / `DIAL_BTN`            | Press and hold Radial Controller button 1                   |
| `DIAL_CW_FINE` / `DIAL_CCW_FINE`     | `+5.0°` / `-5.0°` (`±50` tenths of a degree)                |
| `DIAL_CW` / `DIAL_CCW`               | `+15.0°` / `-15.0°` (`±150` tenths of a degree)             |
| `DIAL_CW_COARSE` / `DIAL_CCW_COARSE` | `+30.0°` / `-30.0°` (`±300` tenths of a degree)             |
| `DIAL_ROTATE(deci_deg)`              | Custom signed rotation in `0.1°` units (`-3600` .. `+3600`) |

#### Built-in Sensor Rotate Helpers

ZMK provides two ready-to-use `sensor-bindings` helpers in `app/dts/behaviors/radial_controller.dtsi`:

- `&dial_rot`: Rotates `+15.0°` clockwise / `-15.0°` counter-clockwise per encoder trigger.
- `&dial_rot_fine`: Rotates `+5.0°` clockwise / `-5.0°` counter-clockwise per encoder trigger.

### Keymap Example

```dts
#include <behaviors.dtsi>
#include <dt-bindings/zmk/keys.h>
#include <dt-bindings/zmk/radial.h>

/ {
    keymap {
        compatible = "zmk,keymap";

        dial_layer {
            bindings = <
                &dial DIAL_PRESS
            >;
            sensor-bindings = <&dial_rot_fine>;
        };
    };
};
```

Holding a key bound to `&dial DIAL_PRESS` while turning the encoder transmits combined press-and-turn reports cleanly.
