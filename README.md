[![Documentation Status](https://readthedocs.org/projects/epdiy/badge/?version=latest)](https://epdiy.readthedocs.io/en/latest/?badge=latest) [![Matrix](https://img.shields.io/matrix/epdiy-general:matrix.vroland.de?label=Matrix%20Chat)](https://matrix.to/#/!GUXWriqsBKkWyXzsBK:matrix.vroland.de?via=matrix.vroland.de) [![JoinSlack](https://img.shields.io/badge/Join%20us-on%20Slack-blueviolet.svg)](https://join.slack.com/t/epdiy/shared_invite/zt-189eo7328-bs94cfB~eXPbLYAD1rKQcg)

# EPDiy-Reader V1（6.0" 300 PPI 电子纸阅读器定制分支）

本仓库基于开源 [EPDiy](https://github.com/vroland/epdiy) 驱动项目深度改造，面向 **6.0 英寸 300 PPI（`1072×1448`）34-pin 墨水屏（`ED060KC1` / `ED060KD1`）** 打造了一套软硬件全闭环的独立电子纸阅读器方案。

### 核心特性一览

- **定制硬件（Rev 1.1，基于 EPDiy V7 裁剪优化）**：
  - **主控**：`ESP32-S3-WROOM-1-N16R8`（16 MB Flash + 8 MB Octal PSRAM，`GPIO35~37` 严格悬空）。
  - **极简单屏口**：仅保留 34-pin 8-bit `U10 (THD0515-34CL-SN)`，取消前光排线与 `CH340C`，原生 USB-C（`GPIO19/20`）直连。
  - **低功耗存储与外设**：MicroSD 4-bit SDMMC（`GPIO9~14`）+ `Q2 AO3401A` PMOS 休眠彻底断电；共享 400kHz I2C 挂载 `TPS651851@0x68`、`PCF8563T@0x51` 与双 `PCA9535PW@0x20/0x21`。
  - **人机与调试**：方案 C 可选焊按键（5 键 / 6 键 / 8~10 键兼容）、2 颗 LED（硬件双色充电灯 + `GPIO46` 软件灯）、2×6 调试/扩展双排针（8 路常用信号 + 4 路电源地）。
- **完整阅读器固件（`ESP-IDF v5.4.5` 实测编译通过，镜像 ~1.35 MB）**：
  - **板级驱动**：[epd_board_reader_v1](src/board/epd_board_reader_v1.c) + [reader_v1_board.h](src/reader_v1_board.h)，同时修复原版 8-bit `lcd_driver.c` 反初始化越界 Bug，新增 `ED060KC1` / `ED060KD1` 屏定义。
  - **多格式阅读**：支持 **TXT**（UTF-8 / GBK / UTF-16 自动识别、CJK 标点避头尾、`.idx` 分页缓存与目录）、**Markdown (`.md`)**、**EPUB**（零依赖 ROM `miniz` 流式解包缓存与封面提取）、**CBZ 漫画 & JPG/PNG/BMP 单图**（ROM `tjpgd` + `tinfl` 解码 + 16 灰阶 Floyd-Steinberg 抖动 + 自然序号排序）。
  - **中文字库 & 书架**：`RBF1` 4-bit 抗锯齿中文字库引擎（PSRAM LRU 缓存，无字库自动回退内置英文）、**3×3 封面九宫格 / 列表双模式书架**（`240×320` 4bpp `.cov` 缩略图缓存）、多级子目录浏览与自动同步。
  - **无线、投屏遥控、OTA 与省电**：按需 **Wi-Fi 实时墨水屏投屏（`ESCR` PackBits RLE 零拷贝压缩 + 一键 PNG 截图）+ 手机虚拟按键遥控 + 方案 A 扫描配网（NVS+SD 双存）+ 网页传书/浏览器+NTP 校时写 `PCF8563T` + Web/SD 双途径 OTA**、可选原生 **USB-C U 盘导书（TinyUSB MSC）**、3 秒空闲自动断 SD 电源、低电保护、在线 VCOM 校准及内置硬件自检页。

### 项目关键文档与源码索引

| 模块 | 文件路径 | 说明 |
| :--- | :--- | :--- |
| **硬件设计规格书** | [doc/hardware_reader_v1/HARDWARE_DESIGN.md](doc/hardware_reader_v1/HARDWARE_DESIGN.md) | 相对 V7 删改增清单、GPIO/I2C 全表、BOM 与 2 层 / 4 层板分析 |
| **交互式器件级原理图** | [doc/hardware_reader_v1/schematic.html](doc/hardware_reader_v1/schematic.html) | 6 页完整 R/C/L/D/Q/IC 原理图、106 器件 BOM 与 GPT 网表导出（下载或开启 GitHub Pages 浏览） |
| **外观与 PCB 布局预览** | [doc/hardware_reader_v1/layout_preview.html](doc/hardware_reader_v1/layout_preview.html) | 正面方案 C 按键交互模拟器、背面 L 型板堆叠与最小点亮板分区 |
| **软件系统架构书** | [doc/software_reader_v1/SOFTWARE_DESIGN.md](doc/software_reader_v1/SOFTWARE_DESIGN.md) | 16MB OTA 分区、8MB PSRAM 预算、`RBF1`/`RIDX`/`RCOV` 协议与低功耗状态机 |
| **板级 HAL 驱动** | [src/reader_v1_board.h](src/reader_v1_board.h) / [src/board/epd_board_reader_v1.c](src/board/epd_board_reader_v1.c) | `epd_board_reader_v1` 与 U13 / RTC / ADC / LED2 / Deep Sleep 驱动 |
| **阅读器完整应用工程** | [examples/reader_v1/](examples/reader_v1/) | 完整固件源码、16MB `partitions.csv` 与 `README.md` |
| **PC 端字库与转书工具** | [gen_reader_assets.py](examples/reader_v1/tools/gen_reader_assets.py) / [pdf_to_cbz.py](examples/reader_v1/tools/pdf_to_cbz.py) | 生成 `RBF1` 中文字库 + `gbk2uni.bin`；PDF 自动切白边转 `1072×1448` CBZ |

### 快速编译与烧录（ESP-IDF v5.4.x）

```bash
cd examples/reader_v1
idf.py set-target esp32s3
idf.py build
idf.py flash monitor
```

> 详细使用指南（中文字库生成、VCOM 在线校准、Wi-Fi 传书与原生 USB-C 烧录说明）请查看 [examples/reader_v1/README.md](examples/reader_v1/README.md)。

---

EPDiy E-Paper Driver (Upstream Documentation)
=======================================

EPDiy is a driver board which talks to affordable E-Paper (or E-Ink) screens, which are usually sold as replacement screens for E-Book readers. Why are they interesting?

* Easy on the eyes and paper-like aesthetics
* No power consumption when not updating
* Sunlight-readable

Ready-made DIY modules for this size and with 4bpp (16 Grayscale) color support are currently quite expensive and / or slow.
The EPDiy controller can drive the bare display modules, e.g. from old e-Readers, which are available for 20$ (small) / 30$ (large) on ebay!
Additionally, since it is based on the ESP32S3 (V7) / ESP32 (V2-V6) microcontroller, it features WiFi and Bluetooth connectivity.

The EPDiy driver board targets a range of E-Paper displays, as shown in the table below.
As the driving method for all matrix-based E-ink displays is more or less the same, only the right connector and timings are needed.
The current V7 board has three different display connectors, other display will require an adapter board.

The controller is optimized for the use with LiPo batteries, featuring a LiPo charger and ultra-low deep sleep current.

This project supports a driver for the ESP-IDF and Arduino. For installation instructions, please refer to the [documentation](https://epdiy.readthedocs.io/en/latest/getting_started.html#getting-your-board).
Note that for epdiy V7, update speeds are significantly lower when using the Arduino IDE, because it does not allow to change
the sub-optimal cache configuration.

Get Inspired
------------

The `examples` directory contains some example applications like a weather station or a screen diagnostic test. 
If you want to build something more useful though, how about:

- A serial terminal for connecting to a raspberry pi: [video](https://cdn.hackaday.io/files/1681937195969312/terminal_demo.mp4) [repository](https://github.com/vroland/epdiy-terminal)]
- A Music Player Daemon (MPD) dashboard: [repository](https://github.com/vroland/epdiy-mpd)]
- Firmware for displaying images directly from Immich (Self-Hosted Photo Management) [epdiy-immich](https://github.com/vroland/epdiy-immich)
- An e-Paper picture frame: [video](https://www.youtube.com/watch?v=r7AcNQsSZUw)
- And more to come!

Building It
-----------

On the [EPDiy Hardware Page](https://vroland.github.io/epdiy-hardware/), you'll find a list of all boards and variants, adapters, and helpers.
Next to each board, there are manufacturing files (gerbers), Bill of Materials (BoM), part placement files,
and 3D models ready to use!

![demo image](doc/source/img/hardware_page.png)

For ordering from JLCPCB for example, ordering is as easy as downloading the zipped gerbers, BoM, and placement file
and uploading them. The process is very similar for other manufacturers, check your vendor's documentation for details.
Don't forget to oder adapters if the board doesn't have connectors for your specific display.

The current latest version is epdiy V7, beased on the ESP32S3. 
Older versions are also available on the hardware page.


#### Contributing Hardware

Want to contribute your own board variant or adapter? 
Check out the [epdiy-hardware repository](https://github.com/vroland/epdiy-hardware) for instructions.
 

Gettings Started
----------------

For instructions and more information visit the [documentation](https://epdiy.readthedocs.io/en/latest/getting_started.html)!

Join the Discussion
----------------

 - [![Matrix](https://img.shields.io/matrix/epdiy-general:matrix.vroland.de?label=Join%20Matrix)](https://matrix.to/#/!GUXWriqsBKkWyXzsBK:matrix.vroland.de?via=matrix.vroland.de) Matrix Community: +epdiy:matrix.vroland.de
 - Slack: See badge

Displays
--------

|Name      |Size |Resolution|Compatible|Connector|Pin count|Compatible since pcb version|Notes
| --:      | --: | --:       | --:         | --:                  | --: | --: | --: |
| ED060SC4 | 6"  | 800 x 600<br>167 PPI | yes, tested | FH26W-39S-0.3SHW(60) | 39  | v2  |     |
|ED097OC4|9.7"|1200 x 825<br>150 PPI|yes, tested|XF2M-3315-1A|33|v2|Cheap, inferior contrast
|ED097TC2|9.7"|1200 x 825<br>150 PPI|yes, tested|XF2M-3315-1A|33|v2|Slightly higher price, better contrast
|ED097OC1|9.7"|1200 x 825<br>150 PPI|yes (should work)|XF2M-3315-1A|33|v2|Cheap, inferior performance
|ED047TC1|4.7"|960 x 540<br>234 PPI|yes, tested|40-pin|40|LILYGO 4.7" EPD|Supported only by 4.7" e-paper board by LILYGO
| ED050SC5 | 5" | 600 x 800<br>200 PPI | yes, tested       | THD0510-33CL-GF | 33 | v5 |
| ED050SC3 | 5" | 600 x 800<br>200 PPI | yes (should work) | THD0510-33CL-GF | 33 | v5 |
| ED052TC4 | 5.2" | 1280 x 720<br>284 PPI | yes (should work) | WP27D-P050VA3 | 50 | v5 |
| ED133UT2 | 13.3" | 1600 x 1200<br>150 PPI | yes, tested | adapter board | 39 | v2 | Adapter Board required, also PENG133D
| ED060XC3 | 6" | 758 x 1024<br>212 PPI | yes, tested | THD0515-34CL-SN | 34 | v5 | Cheapest, good contrast and resolution
| ED060XD4 | 6"  | 758 x 1024<br>212 PPI | yes, tested | THD0515-34CL-SN | 34 | v5 |
| ED060XC5 | 6"  | 758 x 1024<br>212 PPI | yes (should work as ED060XC3) | THD0515-34CL-SN | 34 | v5 |
| ED060XD6 | 6"  | 758 x 1024<br>212 PPI | yes (should work as ED060XC3) | THD0515-34CL-SN | 34 | v5 |
| ED060XH2 | 6"  | 758 x 1024<br>212 PPI | yes (should work as ED060XC3) | THD0515-34CL-SN | 34 | v5 |
| ED060XC9 | 6"  | 758 x 1024<br>212 PPI | yes (should work as ED060XC3) | THD0515-34CL-SN | 34 | v5 |
| ED060KD1 | 6"  | 1072 x 1448<br>300 PPI | yes (`ED060KD1` + `epd_board_reader_v1`) | THD0515-34CL-SN | 34 | v5 / Reader V1 | Dedicated 8-bit support in `displays.c` |
| ED060KC1 | 6"  | 1072 x 1448<br>300 PPI | yes (`ED060KC1` + `epd_board_reader_v1`) | THD0515-34CL-SN | 34 | v5 / Reader V1 | Dedicated 8-bit support in `displays.c` |
| ED060SCF | 6" | 600 x 800<br>167 PPI | yes, tested | THD0515-34CL-SN | 34 | v5 | Different flex cable shape
| ED060SCN | 6" | 600 x 800<br>167 PPI | yes (should work as ED060XC3) | THD0515-34CL-SN | 34 | v5 | Different flex cable shape
| ED060SCP | 6" | 600 x 800<br>167 PPI | yes (should work as ED060XC3) | THD0515-34CL-SN | 34 | v5 | Different flex cable shape
| ED060SC7 | 6" | 600 x 800<br>167 PPI | yes (should work) | AXT334124 | 34 | v5 | connector dropped in v6
| ED060SCG | 6"  | 600 x 800<br>167 PPI | yes (should work) | AXT334124 | 34 | v5 | connector dropped in v6
| ED060SCE | 6"  | 600 x 800<br>167 PPI | yes (should work) | AXT334124 | 34 | v5 | connector dropped in v6
| ED060SCM | 6"  | 600 x 800<br>167 PPI | yes (should work) | AXT334124 | 34 | v5 | connector dropped in v6
| ED060SCT | 6"  | 600 x 800<br>167 PPI | yes, tested       | AXT334124 | 34 | v5 | connector dropped in v6
| ED078KC1 | 7.8"  | 1872 x 1404<br>300 PPI | yes, tested     | FH12-40S-0.5SH | 40 | v7 | 16 data lines


Troubleshooting
---------------

The following list is compiled from past experiences and GitHub issues:
 * **The displayed image displays only part of the image.** Make sure to select the correct display type as described [here](https://epdiy.readthedocs.io/en/latest/getting_started.html#selecting-a-display-type).
 * **The existing image fades / darkens when updating a partial screen region.** Make sure the VCOM voltage is [calibrated](https://epdiy.readthedocs.io/en/latest/getting_started.html#calibrate-vcom) for your specific display.
 * **The second third of the image is replaced with the last third.** This seems to be a timing issue we could not yet quite figure out the reason for. For a workarround or suggestions please [join the discussion](https://github.com/vroland/epdiy/issues/15).
 * **The ESP does not boot correctly when external periperals are connected.** Make sure not to pull GPIO12 high during boot, as it is a strapping pin internal voltage selection (https://github.com/vroland/epdiy/issues/17).
 * **The ESP power consumption in deep sleep is too high.** Add `rtc_gpio_isolate(GPIO_NUM_12);` to your solution. See also [Configuring IOs (Deep-sleep Only)](https://docs.espressif.com/projects/esp-idf/en/latest/esp32/api-reference/system/sleep_modes.html?highlight=rtc_gpio_isolate#configuring-ios-deep-sleep-only).

LilyGo Boards
---------------

### Supported LilyGo Boards

| Board | Display | Board Definition | Notes |
| --: | --: | --: | --: |
| LilyGo T5 4.7" | ED047TC1 | `epd_board_lilygo_t5_47` | Original T5 4.7" |
| LilyGo T5 S3 E-Paper Pro | ED047TC1 | `epd_board_v7` | ESP32-S3 based, includes GT911 touch, PCF8563 RTC, BQ25896/BQ27220 battery management |

### Power Management

There are several differences with these boards.
One particular one is the way the LilyGo handles power to the display the official lilygo code has two states.
This is now handled in epdiy in a different way to the lilygo code.
**epd_poweroff()** completely turns the power off to the display and the other peripherals of the lilygo.
The new function **epd_powerdown()** keeps the peripherals on (this allows the touch functions to continue to work).
**epd_poweroff() should always be called before sleeping the system**
You can still use touch to wake the screen with the following.
In Arduino it works like this.
`epd_poweroff();`

 `epd_deinit();`

 `esp_sleep_enable_ext1_wakeup(GPIO_SEL_13, ESP_EXT1_WAKEUP_ANY_HIGH);`

 `esp_deep_sleep_start();`

### I2C Bus Sharing

EPDIY now uses the ESP-IDF master bus/device I2C driver on IDF 5.x and newer.

Existing programs can keep calling `epd_init(...)` and EPDIY will create and own the board's default I2C bus.

If your application already owns an ESP-IDF I2C master bus, pass it in during initialization:

```c
i2c_master_bus_handle_t bus = ...;
EpdI2cConfig i2c_config = {
    .bus_handle = bus,
};
EpdInitConfig init_config = {
    .i2c = &i2c_config,
};

epd_init_with_config(&epd_board_v7, &ED047TC1, EPD_LUT_64K, &init_config);
```

When a bus handle is provided, EPDIY will attach its TPS65185/PCA9555 devices to that bus and leave bus ownership to the caller.

More on E-Paper Displays
------------------------

 * List of E-Paper devices and their screens: https://e-ink-reader.ru/chg_dsp_en.php (thanks, @mcer12)
 * Reverse engineering of display pins, possible starting point for alternative drivers: https://linux-sunxi.org/PocketBook_Touch_Lux_3 (thanks, @mcer12)
 * Reverse engineering and explanation on driving EPDs: http://essentialscrap.com/eink/index.html
 * Earlier take on driving 6" EPDs with an ESP32, basis of original power circuit: http://spritesmods.com/?art=einkdisplay&page=1
 * Related Hackaday projects: https://hackaday.io/project/21607 https://hackaday.io/project/11537

If you know any other useful resources or have suggestions, please comment on #31!

Hackaday Project
----------------

For more details, see the project page on Hackaday: https://hackaday.io/project/168193-epdiy-976-e-paper-controller

![demo image](doc/source/img/demo.jpg)
![board front](doc/source/img/v6.jpg)

Licenses
--------

The weather example is Copyright (c) David Bird 2018 (except for minor modifications). Please refer to `examples/weather/README.md` for details.

The board and schematic are licensed under a <a rel="license" href="https://creativecommons.org/licenses/by-sa/4.0/"><img alt="Creative Commons License" style="border-width:0" src="https://i.creativecommons.org/l/by-sa/4.0/80x15.png" /></a> <a rel="license" href="https://creativecommons.org/licenses/by-sa/4.0/">Creative Commons Attribution-ShareAlike 4.0 International License</a>.

Firmware and remaining examples are licensed under the terms of the GNU Lesser GPL version 3.
Utilities are licensed under the terms of the MIT license.
