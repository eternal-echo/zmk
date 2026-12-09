# ZY-17W ZMK 固件使用指南

## 概述

ZY-17W 是一个基于 ESP32-C3 的 17 键蓝牙小键盘。本指南介绍如何将原有 Zephyr 独立项目迁移到 ZMK 固件框架，以及日常开发使用方法。

## 项目结构

```
zmk/                                    ← ZMK 主仓库
├── app/
│   ├── boards/
│   │   ├── espressif/esp32c3_mini/     ← Board 层 (MCU 定义)
│   │   │   ├── board.yml               ← 扩展 Zephyr esp32c3_devkitm board
│   │   │   ├── esp32c3_devkitm_esp32c3_zmk.dts    ← Board DTS (USB Serial console)
│   │   │   ├── esp32c3_devkitm_esp32c3_zmk_defconfig ← 构建默认配置
│   │   │   ├── Kconfig.esp32c3_mini    ← Board Kconfig
│   │   │   └── esp32c3_devkitm_esp32c3.zmk.yml ← Board 元数据
│   │   └── shields/zy17w/              ← Shield 层 (键盘定义)
│   │       ├── zy17w.overlay           ← 矩阵 GPIO 配置
│   │       ├── zy17w.keymap            ← 键位映射 (可自定义)
│   │       ├── zy17w.conf              ← BLE 配置
│   │       ├── zy17w.zmk.yml           ← Shield 元数据
│   │       ├── Kconfig.shield          ← Shield Kconfig 入口
│   │       └── Kconfig.defconfig       ← Shield 默认配置
│   └── build/zy17w/                    ← 构建输出目录
│       └── zephyr/zmk.bin              ← 固件二进制文件
├── zephyr/                             ← ZMK 修改版 Zephyr (v4.1.0+zmk-fixes)
├── modules/                            ← Zephyr 模块 (HAL, BLE blobs 等)
└── docs/superpowers/specs/             ← 设计文档
```

## 环境准备

### 必要工具

| 工具       | 版本      | 用途                     |
| ---------- | --------- | ------------------------ |
| west       | >= 0.14.0 | Zephyr 构建系统          |
| Zephyr SDK | 0.16.8    | RISC-V 工具链 (ESP32-C3) |
| Python     | >= 3.10   | 构建脚本                 |
| esptool.py | >= 4.8    | ESP32-C3 烧录工具        |

### SDK 安装

ZMK 的 Zephyr v4.1 需要 SDK >= 0.16。SDK 1.0.x 与 ZMK 不兼容。

```bash
# 下载 SDK 0.16.8
cd /tmp
curl -L https://github.com/zephyrproject-rtos/sdk-ng/releases/download/v0.16.8/zephyr-sdk-0.16.8_linux-x86_64.tar.xz -o zephyr-sdk-0.16.8.tar.xz

# 解压到 home 目录
cd ~
tar xf /tmp/zephyr-sdk-0.16.8.tar.xz

# 安装 RISC-V 工具链 (ESP32-C3 是 RISC-V 架构)
cd ~/zephyr-sdk-0.16.8
./setup.sh -t riscv64-zephyr-elf
```

### West 工作区初始化

```bash
cd ~/Workspace/keyboard-projects/zmk

# 初始化 (仅首次)
west init -l app
west update
west zephyr-export

# 下载 ESP32 BLE HAL blobs (仅首次)
west blobs fetch hal_espressif
```

## 构建命令

### 标准构建

```bash
west build -b esp32c3_devkitm/esp32c3/zmk -s app -d build/zy17w -- -DSHIELD=zy17w
```

### 全新构建 (清除缓存)

```bash
west build -b esp32c3_devkitm/esp32c3/zmk -s app -p -d build/zy17w -- -DSHIELD=zy17w
```

### 构建输出位置

| 文件       | 路径                            | 说明              |
| ---------- | ------------------------------- | ----------------- |
| zmk.bin    | `build/zy17w/zephyr/zmk.bin`    | 烧录用二进制      |
| zmk.elf    | `build/zy17w/zephyr/zmk.elf`    | ELF (含调试信息)  |
| zephyr.dts | `build/zy17w/zephyr/zephyr.dts` | 合并后的完整 DTS  |
| .config    | `build/zy17w/zephyr/.config`    | 最终 Kconfig 配置 |

## 烧录

### 通过 west

```bash
west flash -d build/zy17w
```

west 会自动扫描 `/dev/ttyACM0` 作为 ESP32-C3 的烧录端口。

### 手动烧录 (如果 west flash 有问题)

```bash
python3 modules/hal/espressif/tools/esptool_py/esptool.py \
    --port /dev/ttyACM0 --baud 921600 \
    write_flash 0x0 build/zy17w/zephyr/zmk.bin
```

### 重置设备 (不重新烧录)

```bash
python3 modules/hal/espressif/tools/esptool_py/esptool.py --port /dev/ttyACM0 run
```

## 查看 Console 日志

ESP32-C3 使用内置 USB Serial/JTAG 作为 console (不是传统 UART)。日志读取方法：

### 方法 1: esptool reset + cat (推荐)

```bash
# 重置设备后立即读取
python3 modules/hal/espressif/tools/esptool_py/esptool.py --port /dev/ttyACM0 run \
    && stty -F /dev/ttyACM0 115200 raw -echo \
    && timeout 10 cat /dev/ttyACM0 | strings
```

### 方法 2: minicom

```bash
minicom -D /dev/ttyACM0 -b 115200
# 进入 minicom 后按 Ctrl-A Z 查看帮助
# 按 Ctrl-A X 退出
```

**注意**: Python `serial` 库无法直接读取 ESP32-C3 的 USB Serial/JTAG 输出。必须用 `cat /dev/ttyACM0` 或 `minicom`。

## 自定义键位映射

### 键位映射文件

键位定义在 `app/boards/shields/zy17w/zy17w.keymap`：

```
#include <behaviors.dtsi>
#include <dt-bindings/zmk/keys.h>

/ {
    keymap {
        compatible = "zmk,keymap";

        default_layer {
            bindings = <
                &kp KP_NLCK  &kp KP_DIVIDE  &kp KP_MULTIPLY  &kp KP_MINUS
                &kp KP_N7    &kp KP_N8      &kp KP_N9         &kp KP_PLUS
                &kp KP_N4    &kp KP_N5      &kp KP_N6         &kp KP_PLUS
                &kp KP_N1    &kp KP_N2      &kp KP_N3         &kp KP_ENTER
                &kp KP_N0    &kp KP_N0      &kp KP_DOT        &kp KP_ENTER
            >;
        };
    };
};
```

### 矩阵布局对应

物理键盘到矩阵位置的映射 (5行 × 4列):

```
位置编号:
0  1  2  3       ← Row 0: NumLock / * -
4  5  6  7       ← Row 1: 7 8 9 +
8  9  10 11      ← Row 2: 4 5 6 + (第二行+)
12 13 14 15      ← Row 3: 1 2 3 Enter
16 17 18 19      ← Row 4: 0 0 . Enter
```

### ZMK 常用键码

| 键码              | 说明      |
| ----------------- | --------- |
| `KP_NLCK`         | NumLock   |
| `KP_N0` - `KP_N9` | 数字 0-9  |
| `KP_DIVIDE`       | /         |
| `KP_MULTIPLY`     | \*        |
| `KP_MINUS`        | -         |
| `KP_PLUS`         | +         |
| `KP_ENTER`        | Enter     |
| `KP_DOT`          | .         |
| `A` - `Z`         | 字母键    |
| `LSFT`            | 左 Shift  |
| `LCTL`            | 左 Ctrl   |
| `LALT`            | 左 Alt    |
| `BSPC`            | Backspace |
| `SPACE`           | 空格      |
| `ESC`             | Escape    |
| `TAB`             | Tab       |

完整键码列表: `app/include/dt-bindings/zmk/keys.h`

### 多层键位示例

```
#include <behaviors.dtsi>
#include <dt-bindings/zmk/keys.h>
#include <dt-bindings/zmk/bt.h>

/ {
    keymap {
        compatible = "zmk,keymap";

        default_layer {
            bindings = <
                &kp KP_NLCK  &kp KP_DIVIDE  &kp KP_MULTIPLY  &kp KP_MINUS
                &kp KP_N7    &kp KP_N8      &kp KP_N9         &kp KP_PLUS
                &kp KP_N4    &kp KP_N5      &kp KP_N6         &kp KP_PLUS
                &kp KP_N1    &kp KP_N2      &kp KP_N3         &kp KP_ENTER
                &kp KP_N0    &kp KP_N0      &kp KP_DOT        &kp KP_ENTER
            >;
        };

        fn_layer {
            bindings = <
                &bt BT_CLR   &bt BT_NXT    &bt BT_PRV       &none
                &none         &none         &none             &none
                &none         &none         &none             &none
                &none         &none         &none             &none
                &none         &none         &none             &none
            >;
        };
    };
};
```

BT 行为说明:

- `BT_CLR`: 清除所有 BLE 配对
- `BT_NXT`: 切换到下一个 BLE profile
- `BT_PRV`: 切换到上一个 BLE profile

### 修改键位后重新构建

```bash
west build -b esp32c3_devkitm/esp32c3/zmk -s app -d build/zy17w -- -DSHIELD=zy17w
west flash -d build/zy17w
```

## 文件详解

### Board 层: esp32c3_mini

**esp32c3_devkitm_esp32c3_zmk.dts** — Board 设备树

```dts
#include <../boards/espressif/esp32c3_devkitm/esp32c3_devkitm.dts>

/ {
    chosen {
        /delete-property/ zephyr,console;       // 删除原 board 的 UART console
        /delete-property/ zephyr,shell-uart;
        zephyr,console = &usb_serial;           // 改用 USB Serial/JTAG
        zephyr,shell-uart = &usb_serial;
    };
};

&usb_serial {
    status = "okay";                            // 启用 USB Serial/JTAG
};
```

关键决策: ESP32-C3 DevKitM 原始 DTS 把 console 指向 `&uart0` (GPIO20/21), 但 ZY-17W 硬件上 GPIO20 是 WS2812B LED 数据线, 所以改用 `&usb_serial` (内置 USB Serial/JTAG)。

**esp32c3_devkitm_esp32c3_zmk_defconfig** — Board 构建默认配置

```conf
CONFIG_GPIO=y               # GPIO 驱动 (矩阵扫描需要)
CONFIG_ZMK_BLE=y            # ZMK BLE 支持
CONFIG_SERIAL=y             # 串口驱动 (USB Serial JTAG)
CONFIG_CONSOLE=y            # Console 子系统
CONFIG_UART_CONSOLE=y       # UART console backend
CONFIG_STDOUT_CONSOLE=y     # printf 输出到 console
CONFIG_EARLY_CONSOLE=y      # 早期 boot 阶段就有 console
CONFIG_LOG=y                # 日志系统
```

### Shield 层: zy17w

**zy17w.overlay** — 矩阵 GPIO 配置

```dts
kscan0: kscan {
    compatible = "zmk,kscan-gpio-matrix";
    wakeup-source;

    diode-direction = "row2col";    // 行输出, 列输入

    row-gpios
        = <&gpio0 6 (GPIO_ACTIVE_HIGH | GPIO_PULL_DOWN)>   // GPIO6
        , <&gpio0 7 (GPIO_ACTIVE_HIGH | GPIO_PULL_DOWN)>   // GPIO7
        , <&gpio0 8 (GPIO_ACTIVE_HIGH | GPIO_PULL_DOWN)>   // GPIO8
        , <&gpio0 9 (GPIO_ACTIVE_HIGH | GPIO_PULL_DOWN)>   // GPIO9
        , <&gpio0 10 (GPIO_ACTIVE_HIGH | GPIO_PULL_DOWN)>  // GPIO10
        ;

    col-gpios
        = <&gpio0 0 GPIO_ACTIVE_HIGH>   // GPIO0
        , <&gpio0 1 GPIO_ACTIVE_HIGH>   // GPIO1
        , <&gpio0 2 GPIO_ACTIVE_HIGH>   // GPIO2
        , <&gpio0 3 GPIO_ACTIVE_HIGH>   // GPIO3
        ;
};
```

GPIO flags 说明:

- 行 GPIO: `GPIO_ACTIVE_HIGH | GPIO_PULL_DOWN` — 输出模式, 拉低为默认, 扫描时拉高
- 列 GPIO: `GPIO_ACTIVE_HIGH` — 输入模式, 高电平表示按下
- `diode-direction = "row2col"` — 行驱动, 列读取 (与你原项目一致, 无二极管)

## 硬件引脚对照

| ZMK DTS 信号 | GPIO   | 原项目功能    | ZMK 功能             |
| ------------ | ------ | ------------- | -------------------- |
| &gpio0 0     | GPIO0  | 矩阵列 0      | KSCAN col 0          |
| &gpio0 1     | GPIO1  | 矩阵列 1      | KSCAN col 1          |
| &gpio0 2     | GPIO2  | 矩阵列 2      | KSCAN col 2          |
| &gpio0 3     | GPIO3  | 矩阵列 3      | KSCAN col 3          |
| &gpio0 6     | GPIO6  | 矩阵行 0      | KSCAN row 0          |
| &gpio0 7     | GPIO7  | 矩阵行 1      | KSCAN row 1          |
| &gpio0 8     | GPIO8  | 矩阵行 2      | KSCAN row 2          |
| &gpio0 9     | GPIO9  | 矩阵行 3      | KSCAN row 3          |
| &gpio0 10    | GPIO10 | 矩阵行 4      | KSCAN row 4          |
| &gpio0 11    | GPIO11 | 深度睡眠开关  | (暂未使用)           |
| &gpio0 12    | GPIO12 | EC11 编码器 A | (暂未使用)           |
| &gpio0 13    | GPIO13 | EC11 编码器 B | (暂未使用)           |
| &gpio0 20    | GPIO20 | WS2812B 数据  | (暂未使用, 后续添加) |
| &gpio0 21    | GPIO21 | LED 电源控制  | (暂未使用, 后续添加) |

## BLE 配对使用

### 首次配对

1. 烧录固件后, 设备自动开始 BLE 广播 (名称: "ZY-17W")
2. 在电脑/手机蓝牙设置中搜索 "ZY-17W" 并配对
3. 配对成功后, 键盘自动连接

### ZMK BLE Profile 管理

ZMK 支持最多 3 个 BLE profile, 可同时连接多个设备:

- Profile 0: 默认连接设备
- Profile 1/2: 额外连接设备

在 keymap 中使用 BT 行为切换:

- `&bt BT_SEL 0`: 选择 profile 0
- `&bt BT_SEL 1`: 选择 profile 1
- `&bt BT_CLR`: 清除所有配对

### 清除配对 (重置)

如果 BLE 连接出问题, 可以在 keymap 中绑定 `&bt BT_CLR`, 或:

1. 烧录新固件
2. 在电脑端删除 "ZY-17W" 设备
3. 重新配对

## 日志调试

### 调整日志级别

在 `esp32c3_devkitm_esp32c3_zmk_defconfig` 中:

```conf
CONFIG_LOG=y                          # 启用日志
# CONFIG_LOG_MODE_IMMEDIATE=y         # 立即输出 (调试用, 性能差)
# CONFIG_LOG_MODE_MINIMAL=y           # 最小日志 (节省内存)
```

或在 shield conf 中为特定模块设置级别:

```conf
CONFIG_ZMK_KSCAN_LOG_LEVEL_DBG=y     # KSCAN 详细日志
CONFIG_ZMK_HID_LOG_LEVEL_INF=y       # HID 信息级日志
```

### 当前已知日志问题

启动时会看到一些 GPIO 初始化导致的误触发:

```
<dbg> zmk: kscan_matrix_read: Sending event at 0,3 state on
--- 53 messages dropped ---
```

这是 KSCAN 驱动在 GPIO 初始化阶段的瞬态问题, 不影响正常使用。后续可以通过 KSCAN 驱动的初始化延迟来解决。

## 固件内存占用

| 区域  | 使用量 | 总量   | 占比   |
| ----- | ------ | ------ | ------ |
| FLASH | 430 KB | 4 MB   | 10.27% |
| iRAM0 | 69 KB  | 306 KB | 22.49% |
| dRAM0 | 146 KB | 306 KB | 47.72% |
| iROM0 | 227 KB | 4 MB   | 5.41%  |

内存占用合理, 还有空间添加后续功能 (RGB, 编码器等)。

## 后续功能规划 (暂未实现)

| 功能                     | ZMK 机制                      | 需要修改的文件             |
| ------------------------ | ----------------------------- | -------------------------- |
| WS2812B RGB (17 per-key) | `zmk,underglow` 或 custom LED | zy17w.overlay + zy17w.conf |
| EC11 编码器              | `zmk,encoders`                | zy17w.overlay              |
| 深度睡眠开关             | ZMK PM                        | zy17w.conf + board DTS     |
| ZMK Studio (BLE GATT)    | `CONFIG_ZMK_STUDIO=y`         | zy17w.conf                 |
| USB HID                  | `CONFIG_ZMK_USB=y`            | board DTS (需要 UDC 支持)  |

### 添加编码器示例

在 `zy17w.overlay` 中:

```dts
/ {
    chosen {
        zmk,kscan = &kscan0;
        zmk,encoders = &encoder0;
    };

    encoder0: encoder {
        compatible = "zmk,kscan-gpio-encoder";
        a-gpios = <&gpio0 12 (GPIO_ACTIVE_HIGH | GPIO_PULL_UP)>;
        b-gpios = <&gpio0 13 (GPIO_ACTIVE_HIGH | GPIO_PULL_UP)>;
        steps = <18>;
    };
};
```

### 添加 RGB LED 示例

在 `zy17w.overlay` 中 (需要占用 UART0):

```dts
/ {
    chosen {
        /delete-property/ zephyr,console;  // UART0 被 RGB 占用
    };

    led_pwr: led-pwr-ctrl {
        compatible = "regulator-fixed";
        regulator-name = "led-pwr-ctrl";
        enable-gpios = <&gpio0 21 GPIO_ACTIVE_LOW>;
        regulator-boot-off;
    };
};

&uart0 {
    status = "okay";
    current-speed = <1200000>;
    data-bits = <7>;
    tx-invert;
    pinctrl-0 = <&uart0_ws2812>;
    pinctrl-names = "default";

    led_strip: ws2812-strip {
        compatible = "worldsemi,ws2812-uart";
        one-symbol = <6>;
        zero-symbol = <4>;
        bits-per-symbol = <3>;
        chain-length = <17>;
        color-mapping = <LED_COLOR_ID_GREEN LED_COLOR_ID_RED LED_COLOR_ID_BLUE>;
        reset-delay = <500>;
    };
};
```

**注意**: 启用 WS2812B 后, console 必须改为 `&usb_serial` (当前已经是), 因为 UART0 被 LED 占用。

## 与原项目的对比

| 方面     | 原项目 (Zephyr standalone)      | ZMK                                                           |
| -------- | ------------------------------- | ------------------------------------------------------------- |
| 矩阵扫描 | 自定义 key_input.c              | `zmk,kscan-gpio-matrix`                                       |
| 去抖     | 3次采样                         | ZMK 内置去抖                                                  |
| 键位定义 | C代码硬编码                     | .keymap DTS 文件                                              |
| BLE HID  | 自定义 hid_keyboard.c           | ZMK 内置 BLE HID                                              |
| 调试     | Zephyr shell 命令               | ZMK Studio (Protobuf RPC)                                     |
| 行为系统 | 无                              | combos, hold-tap, macros 等                                   |
| 构建     | `west build -b esp32c3_devkitm` | `west build -b esp32c3_devkitm/esp32c3/zmk -- -DSHIELD=zy17w` |
| SDK      | 1.0.1 (Zephyr 4.4)              | 0.16.8 (ZMK Zephyr 4.1)                                       |
