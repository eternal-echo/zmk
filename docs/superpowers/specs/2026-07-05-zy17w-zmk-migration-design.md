---
name: zy17w-zmk-migration
description: Migrate ZY-17W ESP32-C3 Bluetooth numpad from standalone Zephyr project to ZMK firmware
---

# ZY-17W ZMK Migration Design

## Goal

Migrate the ZY-17W 17-key ESP32-C3 Bluetooth numpad from a standalone Zephyr project to ZMK firmware, using the same hardware. Initial scope: core Bluetooth keyboard (matrix scan + BLE HID). RGB, encoders, and deep sleep switch are deferred.

## Hardware Reference

| Component    | Pin(s)              | Function                         |
| ------------ | ------------------- | -------------------------------- |
| Matrix rows  | GPIO6-10            | 5 rows, output HIGH during scan  |
| Matrix cols  | GPIO0-3             | 4 columns, input with pull-down  |
| WS2812B      | GPIO20 (UART0 TX)   | Per-key RGB (deferred)           |
| LED power    | GPIO21 (active low) | WS2812B supply gating (deferred) |
| Sleep switch | GPIO11              | Deep sleep control (deferred)    |
| EC11 encoder | GPIO12-13           | Rotary encoder (deferred)        |

MCU: ESP32-C3-MINI, BLE via `esp32_bt_hci`.

## Architecture

Board + Shield separation following ZMK conventions:

```
app/boards/espressif/esp32c3_mini/      ← Board (MCU base)
app/boards/shields/zy17w/               ← Shield (keyboard layout)
```

Data flow: `Physical key → GPIO → KSCAN → ZMK behavior layer → HID report → BLE`

## Board Layer: espressif/esp32c3_mini

Extends Zephyr's `esp32c3_devkitm` board. Minimal definition since Zephyr already provides the full ESP32-C3 HAL.

### Files

| File                         | Purpose                                   |
| ---------------------------- | ----------------------------------------- |
| `board.yml`                  | Board metadata, extends `esp32c3_devkitm` |
| `esp32c3_mini_zmk.dts`       | Include Zephyr native board DTS           |
| `esp32c3_mini_zmk_defconfig` | Build defaults for ZMK on ESP32-C3        |
| `Kconfig.esp32c3_mini`       | Board-level Kconfig options               |

### board.yml

```yaml
board:
  extend: esp32c3_devkitm
  variants:
    - name: zmk
```

### esp32c3_mini_zmk.dts

```dts
#include <espressif/esp32c3/esp32c3_devkitm/esp32c3_devkitm.dts>
```

No `zmk,battery` chosen node — ZY-17W has no battery measurement hardware.

### Key decisions

- No battery support in initial scope
- ESP32-C3 uses built-in USB Serial/JTAG for console, not a UDC controller
- BLE transport via `esp32_bt_hci` (Zephyr native)

## Shield Layer: zy17w

Defines the 5x4 matrix, keymap, and BLE configuration for the numpad layout.

### Files

| File                | Purpose                                   |
| ------------------- | ----------------------------------------- |
| `zy17w.overlay`     | KSCAN matrix GPIO config, physical layout |
| `zy17w.keymap`      | 17-key numpad key bindings                |
| `zy17w.conf`        | Kconfig: BLE, device name                 |
| `zy17w.zmk.yml`     | Shield metadata                           |
| `Kconfig.shield`    | Shield Kconfig entry                      |
| `Kconfig.defconfig` | Shield default configs                    |

### zy17w.overlay

```dts
#include <dt-bindings/zmk/matrix_transform.h>

/ {
    chosen {
        zmk,kscan = &kscan0;
    };

    kscan0: kscan {
        compatible = "zmk,kscan-gpio-matrix";
        wakeup-source;

        diode-direction = "row2col";

        row-gpios
            = <&gpio0 6 (GPIO_ACTIVE_HIGH | GPIO_PULL_DOWN)>
            , <&gpio0 7 (GPIO_ACTIVE_HIGH | GPIO_PULL_DOWN)>
            , <&gpio0 8 (GPIO_ACTIVE_HIGH | GPIO_PULL_DOWN)>
            , <&gpio0 9 (GPIO_ACTIVE_HIGH | GPIO_PULL_DOWN)>
            , <&gpio0 10 (GPIO_ACTIVE_HIGH | GPIO_PULL_DOWN)>
            ;

        col-gpios
            = <&gpio0 0 GPIO_ACTIVE_HIGH>
            , <&gpio0 1 GPIO_ACTIVE_HIGH>
            , <&gpio0 2 GPIO_ACTIVE_HIGH>
            , <&gpio0 3 GPIO_ACTIVE_HIGH>
            ;
    };
};
```

GPIO flags match the original project: rows output HIGH with pull-down, cols input HIGH.

### zy17w.keymap

Standard numpad layout (5 rows x 4 cols):

```
NumLock  /      *      -
7        8      9      +
4        5      6      Enter
1        2      3      Enter
0        0      .      Enter
```

The physical layout has keys that span multiple positions (0 spans 2 columns, + spans 2 rows, Enter spans 2 rows). ZMK handles this via `zmk,physical-layout` with a matrix transform that maps physical positions to matrix coordinates. Keys that span multiple positions are mapped to a single matrix cell, with unused positions filled by `&none`.

### zy17w.conf

```conf
CONFIG_BT=y
CONFIG_BT_PERIPHERAL=y
CONFIG_BT_DEVICE_NAME="ZY-17W"
```

### zy17w.zmk.yml

```yaml
name: zy17w
full_name: ZY-17W Numpad
description: 17-key ESP32-C3 Bluetooth numpad
hardware:
  - esp32c3_mini
```

## Debug: ZMK Studio

ZMK uses **ZMK Studio** (Protobuf RPC) for keyboard debug and control, not Zephyr shell commands.

For ESP32-C3:

- USB CDC ACM transport is not available (ESP32-C3 has USB Serial/JTAG, not UDC)
- **BLE GATT transport** is the viable Studio channel: `CONFIG_ZMK_STUDIO_TRANSPORT_BLE=y`
- Deferred to post-initial-migration; core functionality first

## Testing Strategy

| Level | Method                         | What it verifies                             |
| ----- | ------------------------------ | -------------------------------------------- |
| L1    | native_sim + kscan_mock        | Keymap bindings, ZMK behavior logic          |
| L2    | west build -b esp32c3_mini/zmk | DTS and Kconfig compile without errors       |
| L3    | west flash to ESP32-C3         | GPIO matrix scan, BLE connection, HID output |

BabbleSim (nRF52 radio simulator) is not available for ESP32-C3.

### native_sim tests (L1)

```
app/tests/zy17w/
  ├── numpad-basic/
  │   ├── native_sim.keymap      # ZMK_MOCK_PRESS(0,0,10) → NumLock
  │   ├── native_sim.conf        # CONFIG_INPUT=y
  │   ├── keycode_events.snapshot
  │   └── events.patterns
```

Run via: `./run-test.sh tests/zy17w/numpad-basic`

## Build Command

```bash
west build -b esp32c3_mini/zmk app/zy17w --pristine
```

ZMK build system auto-merges board DTS + shield overlay.

## Deferred Features

These are out of scope for the initial migration, to be added incrementally:

| Feature                  | ZMK mechanism                        | Notes                               |
| ------------------------ | ------------------------------------ | ----------------------------------- |
| WS2812B RGB (17 per-key) | `zmk,underglow` or custom LED driver | Needs UART0 + DMA + power gating    |
| EC11 encoder             | `zmk,encoders`                       | GPIO12-13                           |
| Deep sleep switch        | ZMK power management                 | GPIO11                              |
| Battery                  | `zmk,battery`                        | No hardware for voltage measurement |
| ZMK Studio               | `CONFIG_ZMK_STUDIO_TRANSPORT_BLE`    | BLE GATT debug channel              |

## Risks

1. **KSCAN driver compatibility** — `zmk,kscan-gpio-matrix` may need verification on ESP32-C3's `&gpio0` port. The original project used direct GPIO API calls; ZMK's kscan driver uses the same Zephyr GPIO API underneath, so compatibility is expected but must be verified by L3 testing.

2. **BLE HCI** — ZMK's BLE initialization assumes nRF52's SoftDevice. ESP32-C3 uses `esp32_bt_hci` which is a different backend. ZMK's BLE abstraction layer should handle this since it relies on Zephyr's BT subsystem, but the initialization sequence may differ.

3. **Partition table** — ESP32-C3 requires specific flash partitions (`slot0_partition`, etc.). The board DTS must correctly inherit Zephyr's partition definitions.
