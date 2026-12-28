# EPDiy-Reader V1 中文电子纸阅读器固件

本工程严格依据以下两份锁定设计文档构建：
- **硬件规格书与原理图**：[HARDWARE_DESIGN.md](../../doc/hardware_reader_v1/HARDWARE_DESIGN.md) / [schematic.html](../../doc/hardware_reader_v1/schematic.html)（Rev 1.1）
- **软件架构设计书**：[SOFTWARE_DESIGN.md](../../doc/software_reader_v1/SOFTWARE_DESIGN.md)（Rev 1.2）

## 已实现功能（Phase 1 ~ Phase 4 全闭环）

- **16MB 定制分区表**（[partitions.csv](partitions.csv)）：双 3MB OTA 分区（`ota_0 / ota_1`）+ NVS + 内置资源区 + 7.8MB 字库预留区。
- **多格式电子书与漫画引擎（TXT / MD / EPUB / CBZ / JPG / PNG / BMP）**：
  - **TXT & Markdown (`.md`)**：256 KB PSRAM 滑动窗口加载、UTF-8 / UTF-16 LE+BE / GBK 自动识别、CJK 标点避头尾与英文整词换行、`.idx` 分页缓存 + 自动中英文章节与 Markdown `#` 标题目录；
  - **EPUB**：基于 ESP32-S3 ROM `miniz` 的零依赖 ZIP/OPF/XHTML 解析器，首次打开流式提取为规范化 UTF-8 缓存（`/sdcard/.reader/idx/<hash>.utxt`），二次秒开，同时自动提取 EPUB 2/3 封面；
  - **CBZ 漫画 & 单图阅读**：自然序号排序（`page2` 在 `page10` 前）、ESP32-S3 ROM `tjpgd` JPEG + ROM `tinfl` PNG + BMP 解码 + 16 灰阶 Floyd-Steinberg 抖动、短按翻页/长按跳 10 页，支持深度休眠恢复。
- **3×3 封面九宫格书架 & 多级子目录**：
  - 自动提取 EPUB 封面、CBZ 首图、TXT/MD 同名旁挂图（`.jpg/.png`），缓存为 240×320 4bpp 缩略图 `/sdcard/.reader/covers/<hash>.cov`（无图自动绘制仿纸书排版封面）；
  - 支持 `3×3 封面九宫格` 与 `12 行列表` 一键切换，支持多级子文件夹浏览与自动同步（开机、插拔卡、Wi-Fi/USB 退出）。
- **方案 A 手机配网 + SoftAP 实时墨水屏投屏 / 遥控 / 截图 + Web/SD 双途径 OTA**：
  - 平时关闭 Wi-Fi 零功耗；菜单开启 `Wi-Fi Live Mirror / Plan-A Setup` 后同时启用 `APSTA` 模式（热点 `EPDiy-Reader-V1` / `12345678` / `http://192.168.4.1/` + 自动尝试连接已保存路由并 NTP 同步写入 `PCF8563T`）；
  - 手机浏览器打开页面即可：**实时镜像 1072×1448 16 灰阶真机画面**（`ESCR` PackBits RLE 零拷贝推流，支持一键保存 PNG 截图）、**虚拟遥控器反向操作阅读器**（在 Wi-Fi 页按 `OK` 即可后台保持投屏并自由浏览书架/看书/调设置，甚至无屏无物理键也能调试）、**扫描附近 Wi-Fi 一键保存家庭路由器密码（NVS + SD 双存，无 SD 卡也能配网）**、上传 `.txt/.md/.epub/.cbz/.rbf/gbk2uni.bin`、浏览器离线校时与在线 OTA。
- **原生 USB-C U 盘导书（可选 Kconfig 开关）**：
  - `menuconfig -> EPDiy-Reader V1 Configuration -> Enable Native USB-C Mass Storage`（需引入 `espressif/esp_tinyusb`），通过 `reader_storage_borrow_sdmmc_card()` 独占裸 SDMMC 挂载为电脑 U 盘，退出自动归还并重扫书架。
- **`RBF1` 4-bit 16 灰阶抗锯齿中文字库引擎**：
  - 稀疏二分索引 + 576 KB PSRAM LRU 字形缓存（热翻页 0 SD IO）；
  - 无外部 `.rbf` 字库时自动回退内置 `FiraSans_20`，开机即可点亮书架/英文阅读/硬件自检。
- **三级低功耗电源管理**：
  - 翻页空闲 3 秒自动卸载 FATFS 并通过 `Q2` PMOS 切断 `3.3V_SD`（消除 TF 卡待机漏电）；
  - 1S 锂电 OCV 百分比估算 + 滑动滤波 + `< 3.35V` 低电保护休眠；
  - 超时自动深睡 / 按 `PWR` 一键深睡，进度同步 NVS 与 `RTC_DATA_ATTR`，唤醒秒回上次阅读页。
- **在线配置与内置硬件自检页**：
  - 菜单在线微调 **VCOM（1000~2500mV）**、字号、行距、自动 GC16 清残影间隔、休眠时长、`LED2` 开关、SD 速率（40MHz / 20MHz 切换），掉电保存至 NVS；
  - 内置 `Hardware Diagnostics` 页面，实时检视屏温 NTC、电量 mV/%、充电状态、PCF8563T 时间、SD 卡速率/断电状态、PSRAM 余量以及方案 C 全部按键实时位掩码。

## 准备中文字库、GBK 码表与 PDF 转 CBZ（PC 工具）

```bash
# 1. 生成中文字库 (.rbf) 与 GBK 码表
pip install pillow
python tools/gen_reader_assets.py --ttf "C:/Windows/Fonts/msyh.ttc" --sizes 28 32 40 --out ./sd_assets/.reader

# 2. (可选) 将复杂 PDF 论文/扫描书自动切白边转为 1072x1448 高清 CBZ
pip install pymupdf pillow
python tools/pdf_to_cbz.py paper.pdf --out paper.cbz
```

将生成的 `.reader/` 文件夹连同你的 `.txt` 电子书一起复制到 MicroSD 卡根目录即可：

```text
MicroSD 根目录/
├── 三体.txt
└── .reader/
    ├── gbk2uni.bin
    └── fonts/
        ├── reader_28.rbf
        ├── reader_32.rbf
        └── reader_40.rbf
```

## 编译与烧录（ESP-IDF 5.2 ~ 6.0）

```bash
cd examples/reader_v1
idf.py set-target esp32s3
idf.py build
idf.py flash monitor
```

- 首次空片烧录：按住 `SW_BOOT (GPIO0)` 点按 `SW_RST (EN)` 进入原生 USB-C 下载模式。
- 首次点亮后，请按 `MENU`（或长按 `OK`）进入设置菜单 → **VCOM Calibration**，调整为你手上 `ED060KC1 / ED060KD1` 排线丝印标注的 VCOM 绝对值并按 `BACK` 保存。
- 若使用 **2 层板** 遇到 SDMMC 40MHz 不稳定，固件会自动回退到 20MHz，也可在设置菜单将 **MicroSD Bus Speed** 设为 `20 MHz`。
