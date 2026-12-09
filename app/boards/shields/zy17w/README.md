# ZY-17W Wireless Numpad (ESP32-C3 + ZMK)

[中文详细说明书与立创开源作者回馈文档 (README.zh-CN.md)](./README.zh-CN.md)

The **ZY-17W** is an open-source 17-key wireless Bluetooth numpad built around the **LuatOS ESP32-C3 Mini (`CORE-ESP32-C3-A12`)** with an **EC11 rotary encoder**, an **AI32C 3-zone capacitive touch slider**, and **18 per-key WS2812B RGB LEDs** behind a `GPIO21` high-side P-MOSFET (`AO3401`).

- **Original Open-Source Hardware (OSHWHub)**: [SMALL_DA — ESP32C3 单模蓝牙小键盘 ZY-17W](https://oshwhub.com/small_da/ESP32C3-dan-mu-lan-ya-jian-pan)
- **ZMK Target**: Board `esp32c3_devkitm/esp32c3/zmk`, Shield `zy17w`

## Highlights Compared to Stock Arduino Firmware

- **True NKRO & Native Key Hold**: Uses Zephyr `gpio-kbd-matrix` + ZMK `physical-layout` instead of one-shot `write()` polling.
- **Native Microsoft Surface Dial (`&dial`)**: Implements HID Usage Page `0x01`, Usage `0x0E` (`System Multi-Axis Controller`, Report ID `4`, `REL_DIAL` + `BTN_0`), supporting press-and-turn and fine ±5° rotation on Windows & Linux.
- **Zero-Polling AI32C Touch Slider (`ai32c,touch-slider`)**: Interrupt-driven Zephyr Input driver wired into `zmk,input-listener` with 4-gesture lighting control (swipe up/down brightness, double-tap mode cycle, 1 s top-zone lock).
- **ZMK Studio Wireless Keymap Editing**: Full BLE GATT RPC support across 18 physical positions (17 keys + EC11 press), 4 active layers + 2 extra Studio layers, persisted in NVS.
- **Glitch-Free 6-Mode WS2812B Engine & Dual Power Policy**:
  - `6.4 MHz + spi-cpha + line-idle-low` SPI2 DMA with `16×0x00` leading/trailing padding eliminates ESP32-C3 first-bit green glitch.
  - 0 Hz periodic wakeup for static Pure White / Warm White / Eco modes; 3-stage safe-off cuts `GPIO21` MOSFET (saving **6.02 mA** / `334 μA/LED` of measured dark current).
  - 1 Hz `USB_SERIAL_JTAG.fram_num` SOF detector splits `USB_DESK` (35% white on boot, 5 min idle LED-off, no auto deep sleep) and `BATTERY_ECO` (50% brightness cap, 30 s LED-off, 20 min deep sleep).
- **Safe ESP32-C3 Deep Sleep & Cordless Power Bench (`Modes 0–8`)**:
  - Probes `ROW0..4` before sleep and leaves permanently shorted DIP-switch `ROW4` (`GPIO10`) LOW to prevent instant self-wakeup; holds `ROW0..3` and `GPIO21` HIGH across deep sleep; sets `ESP_PD_DOMAIN_XTAL = AUTO`; wakes via `GPIO0..3` (keys) or `GPIO4..5` (touch slider).
  - Reduces estimated 3.7 V battery deep-sleep draw from **~9.5 mA** (stock Arduino) down to **~0.62 mA** (or **~0.19 mA** with minor hardware rework).

## Zero-Environment Quick Flash (No SDK Required)

Pre-built single-file binaries are published automatically via GitHub Actions on the **Releases** page (no Zephyr SDK, Arduino IDE, or Python needed):

1. Download **`zy17w-zmk-esp32c3-0x0.bin`** from the latest `zy17w-v*` release.
2. Connect ZY-17W to your computer via USB-C.
3. Open **[Espressif ESPTool Web](https://espressif.github.io/esptool-js/)** in Chrome/Edge (or Espressif Windows Flash Download Tool):
   - Connect to the `USB JTAG/serial debug unit` port at `921600` baud (if not detected, hold the board's `BOOT` button while pressing `RST`).
   - Set Flash Address to **`0x0`**, select `zy17w-zmk-esp32c3-0x0.bin`, and click **Program**.
4. Reset/replug the keyboard, pair **`ZY-17W`** via Bluetooth, and press **`0 + .`** simultaneously to unlock **[ZMK Studio](https://zmk.studio)** for wireless keymap customization.

## Hardware Pinout

| Function                         | ESP32-C3 GPIO                   | Electrical / Driver Configuration                                                                   |
| -------------------------------- | ------------------------------- | --------------------------------------------------------------------------------------------------- |
| Matrix Sense `COL0..3`           | `GPIO0, 1, 2, 3`                | `GPIO_ACTIVE_HIGH \| GPIO_PULL_DOWN`, RTC HIGH deep-sleep wakeup                                    |
| Matrix Drive `ROW0..4`           | `GPIO6, 7, 8, 9, 10`            | `GPIO_ACTIVE_HIGH` (`col-drive-inactive`); `ROW4` DIP switches `hw(4,1)/(4,3)` masked               |
| EC11 Encoder A / B / Press       | `GPIO13` / `GPIO12` / `hw(2,3)` | `GPIO_ACTIVE_LOW \| GPIO_PULL_UP`, `steps = 40`, `triggers-per-rotation = 20`                       |
| AI32C Touch Slider `TO1` / `TO2` | `GPIO5` / `GPIO4`               | `GPIO_ACTIVE_LOW \| GPIO_PULL_UP`, dual-edge IRQ + RTC LOW deep-sleep wakeup                        |
| WS2812B Data (`DI`)              | `GPIO20` (`SPIM2_MOSI`)         | `worldsemi,ws2812-spi`, `6.4 MHz + spi-cpha`, `0xC0/0xF0`, 18 LEDs (`#0` indicator + `#1..17` keys) |
| WS2812B Power MOSFET (`LPW`)     | `GPIO21` (`AO3401` Gate)        | `zmk,ext-power-generic` (`GPIO_ACTIVE_LOW`: LOW = ON, HIGH = OFF)                                   |

## Default Keymap Layers

| Layer          | Access                        | Keys                                                                                                      | EC11 Knob                                  | AI32C Slider                                                                     |
| -------------- | ----------------------------- | --------------------------------------------------------------------------------------------------------- | ------------------------------------------ | -------------------------------------------------------------------------------- |
| **0 · Numpad** | Default                       | Standard 17-key numpad; hold `NumLock` for L1; knob press = Mute                                          | Volume Up / Down                           | Swipe Up/Down = Brightness ±15% · Double-tap = 6 RGB modes · Top 1 s hold = Lock |
| **1 · Fn**     | Hold `NumLock`                | `7/8/9` BLE profile 0–2; `//*/-` BLE next/clear; `1..6/+/knob` RGB; `0` Studio unlock; `.` L2; `Enter` L3 | `Ctrl+Tab` / `Ctrl+Shift+Tab`              | Same as L0                                                                       |
| **2 · Dial**   | `Fn + .`                      | Undo/Redo/Copy/Paste, arrows, zoom, Space, exit to L0; knob press = `&dial DIAL_PRESS`                    | Native Surface Dial ±5° (`&dial_rot_fine`) | Same as L0                                                                       |
| **3 · Power**  | `NumLock + -` or `Fn + Enter` | Keys `0..8` switch cordless multimeter power modes `0..8`; `-` reboot; `NumLock/9/Enter` exit             | Volume Up / Down                           | Same as L0                                                                       |

- **Global Combos**: `0 + .` unlocks ZMK Studio; `NumLock + -` toggles Layer 3 Power Bench.

## Measured Power Profile & Deep-Sleep Hardware Analysis

Measured via an Alientek UT70 16-bit USB meter (`19f5:6666`, independently powered via its isolated HID port to remove meter self-consumption) on USB-C 5 V (`R_bus = 0.894 Ω`, $R^2 > 0.9999$):

| Mode / State                           | Shell Command          | USB-C 5 V Voltage | Measured Current   | Measured Power     | Notes                                                                             |
| -------------------------------------- | ---------------------- | ----------------- | ------------------ | ------------------ | --------------------------------------------------------------------------------- |
| **Mode 0** (100% Pure White)           | `zy17w pwr mode 0`     | `4.5597 V`        | `444.01 mA`        | `2024.5 mW`        | `+396.5 mA` net RGB (`22.0 mA/LED`)                                               |
| **Daily L0** (35% Pure White)          | `zy17w diag rgb white` | `4.7834 V`        | `193.86 mA`        | `927.3 mW`         | `USB_DESK` default (0 Hz static)                                                  |
| **Mode 1** (20% Pure White)            | `zy17w pwr mode 1`     | `4.8387 V`        | `134.06 mA`        | `648.7 mW`         | `+86.6 mA` net RGB                                                                |
| **Mode L5** (35% Rainbow Swirl)        | `zy17w diag rgb swirl` | `4.8494 V`        | `123.85 mA`        | `600.6 mW`         | 36% lower than 35% Pure White                                                     |
| **Black MOSFET ON** (control)          | `zy17w diag rgb black` | `4.9102 V`        | `53.52 mA`         | `262.8 mW`         | WS2812B static dark-current baseline                                              |
| **Mode 2** (`ACTIVE`, MOSFET OFF)      | `zy17w pwr mode 2`     | `4.9163 V`        | `47.51 mA`         | `233.6 mW`         | MOSFET cut saves **`6.02 mA` (`334 μA/LED`)**                                     |
| **Mode 3 / 4** (`BLE IDLE` / `ADV`)    | `zy17w pwr mode 3/4`   | `4.917 V`         | `47.78 / 48.09 mA` | `234.9 / 236.4 mW` | ESP32-C3 Zephyr BLE lacks Modem Sleep                                             |
| **Mode 5** (`bt_disable()`)            | `zy17w pwr mode 5`     | `4.9391 V`        | `21.71 mA`         | `107.2 mW`         | BLE RF overhead = **`26.07 mA`**                                                  |
| **Mode 6** (`DEEP SLEEP`, `XTAL AUTO`) | `zy17w pwr mode 6 10`  | `4.9538 V`        | **`3.25–3.90 mA`** | `16.1–19.4 mW`     | `-92.8%` vs Mode 2; 6-group ablation proves firmware overhead is only **`78 μA`** |

### Why USB-C 5 V Deep Sleep Reads ~3.3 mA (Hardware Breakdown)

Six-variant firmware ablation (`zy17w diag sleep_iso 0..5`) combined with the OSHWHub ZY-17W & LuatOS `CORE-ESP32-A12` schematics confirms that ~98% of the remaining 5 V deep-sleep draw is external hardware:

1. **`U6 (TP4056X-42)` Full-Charge Green LED `LED2` + `R7 (1 kΩ)`**: `~2.3–2.75 mA` on `+5V` (drops to **`0 μA`** on battery).
2. **`R8 (10 kΩ)` Pull-Down on `Q2 (AO3401)` Gate (`GPIO21`)**: Because `R8` pulls the P-MOSFET gate to `GND`, `GPIO21` must hold `3.3 V` throughout deep sleep, burning **`330 μA`** permanently (`3.3 V / 10 kΩ`). Releasing `GPIO21` without `gpio_ll_hold_en()` lets `R8` turn `Q2` ON (`V3` jumps to `20.24 mA`), explaining the stock Arduino firmware's `~9.5 mA` sleep draw.
3. **`BAT | VLED | 3.3V` Jumper Caution**: Bridging `VLED` to `BAT (4.2 V)` puts `AO3401` at $V_{GS} = 3.3 - 4.2 = -0.9\text{ V}$ (right on its threshold). Always bridge **`VLED` to `3.3V`** for `< 1 μA` cutoff.
4. **Always-On 3.3 V Peripherals**: `U7 (ME6217C33M5G, Iq = 100 μA)` + `U2 (AI32C, 45 μA sleep)` + ESP32-C3 & SPI Flash (~100–140 μA). Replacing `R8` with a `100 kΩ` pull-up across `Q2` Pin 1–Pin 2 and swapping `U7` to a pin-compatible SOT-23-5 LDO (`RT9080-33GJ5` `2 μA / 600 mA` or `ME6231C33M5G` `1.8 μA / 500 mA`) lowers battery deep sleep to **`~190 μA`** (~110 days standby on 500 mAh).

## Local Build & Verification

Requires **Zephyr SDK `0.16.8`** (`riscv64-zephyr-elf` toolchain) and `west`:

```bash
west init -l app
west update
west zephyr-export
west blobs fetch hal_espressif

# Build firmware (single-file flash image at build/zy17w/zephyr/zmk.bin)
west build -p auto -b esp32c3_devkitm/esp32c3/zmk -s app -d build/zy17w -- -DSHIELD=zy17w

# Flash via USB Serial/JTAG
west flash -d build/zy17w --esp-device /dev/ttyACM0

# Upstream metadata & native_sim unit tests
cd app
west metadata check
west test tests/radial-controller/rotate-and-press
west test tests/matrix-input/zy17w-transform
```
