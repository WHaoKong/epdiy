# EPDiy-Reader V1 软件系统架构设计规格书（Rev 1.3）

> **配套硬件基准**：[HARDWARE_DESIGN.md](../hardware_reader_v1/HARDWARE_DESIGN.md) / [schematic.html](../hardware_reader_v1/schematic.html)（Rev 1.1）
> **板级驱动实现**：[reader_v1_board.h](../../src/reader_v1_board.h) / [epd_board_reader_v1.c](../../src/board/epd_board_reader_v1.c)
> **应用工程入口**：[examples/reader_v1/](../../examples/reader_v1/)

本文档固化 **EPDiy-Reader V1** 从硬件 Bring-up 到完整中文电子纸阅读器的软件架构、内存/Flash 预算、模块边界、数据格式与分期路线图，作为后续所有功能开发（TXT / EPUB / 漫画 / USB MSC / Wi-Fi 传书 / OTA）的统一契约，避免跨阶段返工。

---

## 1. 硬件约束与系统级资源预算

### 1.1 目标硬件关键参数
| 资源 | 规格 | 软件架构约束 |
| :--- | :--- | :--- |
| **SoC** | ESP32-S3-WROOM-1-N16R8（双核 240 MHz） | Core 0 跑系统/I2C/按键/Wi-Fi；Core 1 跑渲染与 epdiy LCD 波形计算 |
| **Flash** | 16 MB QIO @ 80 MHz | 预留双 OTA 分区（`ota_0/ota_1`）+ 独立内置字库分区，后续升级免重分区 |
| **PSRAM** | 8 MB Octal @ 80 MHz（`GPIO35~37` 禁连） | `epd_hl` 占 ~3.1 MB，应用可用 ~4.9 MB；**严禁**将 10MB+ 中文字体整包读入内存 |
| **内部 SRAM** | ~512 KB（启动后可用 ~320 KB） | `EPD_LUT_64K` 占 64 KB；应用业务大缓冲一律分配至 PSRAM，内部 RAM 占用 `< 32 KB` |
| **墨水屏** | `ED060KC1 / ED060KD1`（34-pin 8-bit） | 物理 `1448×1072`，竖屏 `1072×1448`（300 PPI，4bpp = 16 灰阶，单帧 776 KB） |
| **外置存储** | MicroSD 4-bit SDMMC + `Q2` PMOS 断电 | **零长驻句柄原则**：阅读空闲 3s 自动卸载 FATFS 并切断 `3.3V_SD`，防止 TF 卡 1~15mA 漏电 |
| **人机交互** | 方案 C（`GPIO21` 电源键 + `U13@0x21` 9 键，支持 DNP） | 物理键经映射层转为统一逻辑事件，5 键/6 键/8~10 键全兼容 |
| **通信口** | 原生 USB-C（`GPIO19/20`）+ 2×6 排针 UART0 | 平时支持 USB-Serial/JTAG；Phase 3 菜单一键切换 TinyUSB MSC U 盘导书 |
| **传感与供电** | `TH1` 屏温 NTC、`GPIO1` VBAT ADC、`U7 PCF8563T` RTC | 实时温度驱动波形、OCV 查表电量%、RTC 时间显示与定时唤醒 |

### 1.2 16 MB Flash 分区表规划（`examples/reader_v1/partitions.csv`）

| 分区名 | Type | SubType | Offset | Size | 用途 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `nvs` | data | nvs | `0x009000` | 24 KB | 全局配置（VCOM/字号/行距/清残影周期/休眠时间）、最近 16 本书进度 |
| `otadata` | data | ota | `0x00F000` | 8 KB | OTA 启动槽选择 |
| `phy_init` | data | phy | `0x011000` | 4 KB | Wi-Fi RF 校准数据（Phase 3 预留） |
| `ota_0` | app | ota_0 | `0x020000` | 3 MB | 主固件槽 A |
| `ota_1` | app | ota_1 | `0x320000` | 3 MB | OTA 固件槽 B（支持 SD 卡/Wi-Fi 无缝升级） |
| `storage` | data | spiffs/fat | `0x620000` | 2 MB | 内置静态资源（屏保图、默认配置、兜底小词表） |
| `fonts` | data | 0x40 (raw) | `0x820000` | 7.875 MB | 可选烧录内置 `RBF1` 中文字库（无 SD 卡亦可显示中文 UI） |

### 1.3 8 MB PSRAM 内存预算

| 模块 | 分配大小 | 分配时机 | 说明 |
| :--- | :---: | :--- | :--- |
| `epd_hl`（`front_fb` + `back_fb` + `diff_fb`） | 3.10 MB | 启动常驻 | `776 KB × 2 + 1552 KB`（16 字节对齐） |
| `reader_font` 稀疏索引 + LRU 字形缓存 | 0.65 MB | 加载字体时 | 索引表 ~150 KB（7500 字）+ 512 KB 4-bit 抗锯齿字形 LRU |
| `reader_txt` 滑动窗口 + 分页索引 | 0.38 MB | 打开书籍时 | 256 KB 文本窗口 + 128 KB `page_offsets[]`（可覆盖 32,000 页） |
| `reader_encoding` GBK 转码表（可选） | 0.05 MB | 遇 GBK 文件时 | 48 KB 静态查表（`/sdcard/.reader/gbk2uni.bin`） |
| `reader_ui` 书架目录 + 章节 TOC 列表 | 0.12 MB | 扫描目录/章节 | 支持 256 本书目与 1024 条章节目录 |
| **富余空间（未来 EPUB/图片解码/Wi-Fi 缓冲）** | **~3.70 MB** | 按需临时申请 | EPUB ZIP 解压、JPEG/PNG 漫画解码与 4bpp 抖动缓冲 |

---

## 2. 分层模块化软件架构

```mermaid
flowchart TD
    subgraph APP["应用与视图层 (reader_ui)"]
        V1["书架视图 VIEW_BOOKSHELF"]
        V2["阅读视图 VIEW_READER"]
        V3["目录视图 VIEW_TOC"]
        V4["设置菜单 VIEW_MENU"]
        V5["硬件自检 VIEW_DIAG"]
        V6["休眠屏保 VIEW_SLEEP"]
    end

    subgraph ENGINE["内容解析与排版引擎"]
        TXT["reader_txt<br/>滑动窗口 / 分页缓存 / TOC"]
        EPUB["reader_epub (Phase 3)<br/>miniz + HTML + 抖动插图"]
        TYPE["reader_typeset<br/>CJK 断行与标点避头尾"]
        ENC["reader_encoding<br/>UTF-8 / UTF-16 / GBK"]
        FONT["reader_font<br/>RBF1 4bpp 字库 + PSRAM LRU<br/>(无字库时回退 FiraSans_20)"]
    end

    subgraph SVC["系统核心服务层"]
        EVT["中央事件队列<br/>reader_event_t"]
        INP["reader_input<br/>中断驱动按键 / 方案C映射"]
        DISP["reader_display<br/>局刷计数 / 自动清残影 / LED2"]
        STOR["reader_storage<br/>引用计数按需挂载 / Q2 断电"]
        PWR["reader_power<br/>OCV电量% / 3级休眠 / 现场恢复"]
        CFG["reader_config<br/>NVS 设置 / 16本书进度 / RTC快启"]
        XFER["reader_transfer (Phase 3)<br/>USB MSC / Wi-Fi传书 / NTP / OTA"]
    end

    subgraph HAL["板级驱动层 (epdiy component)"]
        BRD["epd_board_reader_v1<br/>34-pin LCD / TPS651851 / U2 / U13 / U7 / ADC"]
    end

    APP --> ENGINE
    APP --> SVC
    TXT --> TYPE --> FONT
    TXT --> ENC
    EPUB --> TYPE
    INP --> EVT --> APP
    PWR --> EVT
    STOR --> BRD
    DISP --> BRD
    INP --> BRD
    PWR --> BRD
    XFER --> STOR
```

### 模块边界与「禁止越层」约束
1. **视图层（`reader_ui`）绝不直接调用 `pca9555_*` / `gpio_*` / `esp_vfs_fat_*`**：只消费 `reader_event_t`，通过服务层 API 驱动屏幕、存储和休眠。
2. **存储服务（`reader_storage`）独占 MicroSD 生命周期**：上层业务每次文件访问必须成对调用 `reader_storage_acquire()` / `reader_storage_release()`，**禁止跨事件循环持有 `FILE*`**，从而天然支持：
   - 3 秒无 IO 自动断电 `3.3V_SD` 省电；
   - 热插拔安全卸载；
   - Phase 3 一键切换 TinyUSB MSC U 盘导书零冲突。
3. **字体引擎（`reader_font`）采用后端抽象**：所有 UI 和排版只调用 `reader_font_get_glyph(codepoint, &glyph)`，底层优先查 PSRAM LRU 缓存，未命中时查 `RBF1` 二进制字库，无外部字库时自动回退内置 `FiraSans_20`；后续扩展 FreeType 无需改动任何排版或 UI 代码。

---

## 3. 核心数据结构与文件协议锁定

### 3.1 SD 卡目录规范（不污染用户书库）
```text
/sdcard/
├── *.txt / *.md / *.epub / *.cbz   # 用户电子书与漫画（支持多级子目录浏览）
└── .reader/                        # 系统隐藏目录（自动创建，书架扫描跳过）
    ├── fonts/                      # RBF1 4-bit 抗锯齿中文字库
    │   ├── reader_28.rbf
    │   ├── reader_32.rbf           # 默认 300 PPI 舒适阅读字号
    │   └── reader_40.rbf
    ├── gbk2uni.bin                 # 可选 48KB GBK->Unicode 映射表（支持老旧 GBK TXT）
    ├── wifi.conf                   # 可选 Wi-Fi 配置（两行：ssid=xxx / pass=xxx；缺省则启 SoftAP）
    ├── covers/                     # 书籍 240×320 4-bit 抖动封面缓存（每张 38.4 KB）
    │   └── <hash16>.cov
    ├── idx/                        # 按 FNV1a-64(路径) 命名的分页/EPUB 缓存
    │   ├── <hash16>.idx            # TXT/MD/EPUB 分页字节偏移索引
    │   └── <hash16>.utxt           # EPUB 流式解包后的规范化 UTF-8 缓存（二次秒开）
    └── firmware.bin                # 放入此处可在菜单一键触发离线 SD 卡 OTA 升级
```

### 3.2 `RBF1` 二进制中文字库格式（Reader Bitmap Font v1）
专为 ESP32-S3 + 300 PPI 4-bit 电子纸设计，支持 **21,000+ 汉字秒级随机读取，PSRAM 仅占索引+LRU 缓存**：

```c
// 文件头（固定 32 字节，小端序）
typedef struct __attribute__((packed)) {
    char     magic[4];       // "RBF1"
    uint16_t version;        // 1
    uint8_t  bpp;            // 4 (16 灰阶抗锯齿，每字节 2 像素，高 4 位在左) 或 1
    uint8_t  flags;          // bit0: 保留
    uint16_t pixel_height;   // 字号像素高度（如 28 / 32 / 40）
    int16_t  ascent;         // 基线以上高度（正值）
    int16_t  descent;        // 基线以下深度（负值或 0）
    uint16_t line_height;    // 推荐默认行高
    uint32_t glyph_count;    // 索引条数（按 codepoint 严格升序排列，支持二分查找）
    uint32_t index_offset;   // 固定为 32
    uint32_t bitmap_offset;  // 字形位图区起始偏移
    uint32_t reserved;       // 0
} rbf1_header_t;

// 单个字形索引项（固定 16 字节，按 codepoint 升序）
typedef struct __attribute__((packed)) {
    uint32_t codepoint;      // Unicode 码点 (UCS-4)
    uint32_t data_offset;    // 相对 bitmap_offset 的字节偏移
    uint16_t data_len;       // 位图字节长度 = ((width * bpp + 7) / 8) * height
    uint8_t  width;          // 字形包围盒宽
    uint8_t  height;         // 字形包围盒高
    int8_t   x_offset;       // 左起绘制偏移
    int8_t   y_offset;       // 相对基线顶偏移（向上为正）
    uint8_t  x_advance;      // 光标水平步进
    uint8_t  reserved;       // 0
} rbf1_glyph_entry_t;
```

- **字形加载路径**：加载字体时仅一次性将 `index_table`（7,500 字 ≈ 120 KB）读入 PSRAM 并释放 SD；单页渲染前批量获取未命中字形（一次 `storage_acquire` 顺序 `fseek/fread` 填入 512 KB PSRAM LRU），翻页 3~5 页后缓存命中率 > 85%，后续翻页可做到 **0 SD IO**。
- **PC 制字工具**：配套 [examples/reader_v1/tools/gen_reader_assets.py](../../examples/reader_v1/tools/gen_reader_assets.py)，一键从任意 `.ttf/.otf/.ttc`（如思源宋体、霞鹜文楷、微软雅黑）生成 `.rbf` 和 `gbk2uni.bin`。

### 3.3 TXT 分页缓存索引格式（`.idx`）
```c
typedef struct __attribute__((packed)) {
    char     magic[4];       // "RIDX"
    uint16_t version;        // 1
    uint16_t font_size;      // 生成索引时的字号
    uint16_t line_spacing;   // 行距百分比
    uint16_t margin_px;      // 页边距
    uint32_t file_size;      // 源 TXT 文件字节数（校验失效）
    uint32_t page_count;     // 当前已索引总页数
    uint8_t  encoding;       // 0=UTF8, 1=GBK, 2=UTF16LE, 3=UTF16BE
    uint8_t  complete;       // 1=全书索引完毕，0=部分增量索引
    uint16_t reserved;
    // 紧随其后为 page_count 个 uint32_t byte_offset（每页起始字节偏移）
} ridx_header_t;
```

### 3.4 方案 C 按键逻辑映射表（兼容 5 键 / 6 键 / 8~10 键）

| 逻辑动作 | 全焊 8~10 键 | 6 键（不焊左右） | 极简 5 键（仅核心） |
| :--- | :--- | :--- | :--- |
| 下一页 / 下移 | `DOWN` 或 `RIGHT` | `DOWN` | `DOWN` |
| 上一页 / 上移 | `UP` 或 `LEFT` | `UP` | `UP` |
| 上一章 / 下一章 | `LEFT / RIGHT`（长按） | `UP / DOWN`（长按） | `UP / DOWN`（长按） |
| 确认 / 打开 | `OK` | `OK` | `OK` |
| 呼出快捷菜单 | `MENU` 或 `OK`（长按） | `MENU` 或 `OK`（长按） | `OK`（长按） |
| 返回 / 关菜单 | `BACK` | `BACK` | `BACK` |
| 强制全刷清残影 | `AUX2` 或 `BACK`（长按） | `BACK`（长按） | `BACK`（长按） |
| 章节目录 TOC | `AUX1` 或 菜单内进入 | 菜单内进入 | 菜单内进入 |
| 立即休眠 / 唤醒 | `PWR`（短按/唤醒） | `PWR` | `PWR` |

### 3.5 三级电源管理状态机

```mermaid
stateDiagram-v2
    [*] --> ACTIVE: 上电 / GPIO21唤醒
    ACTIVE --> IDLE_SD_OFF: 3秒无存储IO<br/>卸载FATFS + Q2切断3.3V_SD
    IDLE_SD_OFF --> ACTIVE: 翻页越窗 / 切书 / 保存进度<br/>Q2上电 + 挂载SDMMC
    IDLE_SD_OFF --> LIGHT_SLEEP: 无按键交互 (待机)<br/>等待 GPIO47/GPIO21 中断
    LIGHT_SLEEP --> IDLE_SD_OFF: 任意按键中断 (<50ms恢复)
    IDLE_SD_OFF --> DEEP_SLEEP: 超时(默认10min) / 短按PWR / 低电<3.35V<br/>绘休眠屏 + 存进度NVS/RTC + 关屏断电
    ACTIVE --> DEEP_SLEEP: 短按PWR / 低电<3.35V
    DEEP_SLEEP --> ACTIVE: 按下 SW_PWR (GPIO21) 或 RTC闹钟 (GPIO2)
```

---

## 4. 分期开发路线图与模块交付清单

| 阶段 | 交付模块 | 目标能力 | 状态 |
| :---: | :--- | :--- | :---: |
| **Phase 0（已完成）** | `epd_board_reader_v1`、`ED060KC1/KD1`、8-bit LCD Bug 修复 | 完整硬件 HAL、TPS651851/U2/U13/PCF8563T/ADC/LED2/Deep Sleep | 已完成 |
| **Phase 1（已完成）** | `partitions.csv`、`reader_config`、`reader_power`、`reader_input`、`reader_storage` | 16MB OTA+Fonts 分区、NVS 持久化、OCV 电量%、事件驱动按键、按需 SD 断电、三级休眠 | 已完成 |
| **Phase 2（已完成）** | `reader_display`、`reader_font` (`RBF1`+LRU)、`reader_encoding`、`reader_txt`、`reader_ui`、`tools/gen_reader_assets.py` | 完整中文/英文 TXT 电子书阅读器（书架、目录、CJK 避头尾排版、分页缓存、局刷清残影、VCOM 在线调校、硬件自检页） | 已完成 |
| **Phase 3（已完成）** | `reader_zip`、`reader_epub`、`reader_ota`、`reader_wifi`、`reader_usb_msc`、`Kconfig.projbuild` | EPUB 解析与缓存秒开、按需 Wi-Fi 网页传书（STA/SoftAP 自适应）+ NTP/浏览器校时写 RTC、SD/Web 双途径 OTA、原生 USB-C U 盘导书（Kconfig 可选） | 已完成 |
| **Phase 4（本轮落地）** | `reader_image`、`reader_cover`、`reader_cbz`、子目录浏览、Markdown 目录、`tools/pdf_to_cbz.py` | 零依赖 JPEG/PNG/BMP 解码 + 16 灰阶 Floyd-Steinberg 抖动、`RCOV` 封面缓存与 3×3 九宫格书架、CBZ 漫画/单图阅读、多级文件夹浏览、`.md` 章节目录与 PC PDF 切边转 CBZ | **立即实现** |

---

## 4.2 Phase 4 图像、封面缓存与漫画协议

1. **零第三方依赖图像引擎（`reader_image`）**
   - **JPEG**：调用 ESP32-S3 ROM 内置 `rom/tjpgd.h`（自动按目标尺寸选择 `1/1 ~ 1/8` 预缩放，极省 PSRAM 与解码时间）；
   - **PNG**：调用 ESP32-S3 ROM 内置 `rom/miniz.h`（`TINFL_FLAG_PARSE_ZLIB_HEADER`）解压 IDAT，支持 Gray/RGB/Palette/GrayA/RGBA（1/2/4/8-bit）与 5 种标准行滤波；
   - **BMP**：支持常见 8/24/32-bit 无压缩位图；
   - **统一输出**：区域平均/双线性缩放 → 8-bit 灰度 → **Floyd-Steinberg 16 灰阶误差扩散抖动** → 4bpp（每字节 2 像素）。
2. **封面缩略图缓存格式（`RCOV`，`/sdcard/.reader/covers/<hash16>.cov`）**
   - 固定 16 字节头（`magic="RCOV"`, `version=1`, `width=240`, `height=320`, `src_file_size`）+ `38,400` 字节 4bpp 像素；
   - 自动提取源：EPUB（OPF `cover-image` / `<meta name="cover">`）、CBZ（自然排序第 1 张图）、TXT/MD（同名 `.jpg/.png` 旁挂图，无图则自动绘制仿纸书排版封面）；
   - 书架支持 **3×3 封面九宫格** 与 **12 行紧凑列表** 一键切换（NVS 持久化），且 5 键模式下 `UP/DOWN` 可顺序遍历全部 9 个槽位。
3. **CBZ 漫画与多级目录**
   - `reader_cbz` 按自然序号排序（`page2.jpg` 排在 `page10.jpg` 之前），支持全屏自适应缩放、短按翻页/长按跳 10 页、NVS 进度与 Deep Sleep 唤醒恢复；
   - `reader_storage` 列出当前目录子文件夹与全部支持格式（`.txt/.md/.epub/.cbz/.jpg/.png/.bmp`），支持 `OK` 进入子目录、`BACK` 或 `[..]` 返回上级；
   - 配套 PC 脚本 [tools/pdf_to_cbz.py](../../examples/reader_v1/tools/pdf_to_cbz.py) 将任意复杂 PDF 按 `1072×1448` 自动切白边转为高清晰度 `.cbz`。

---

## 4.1 Phase 3 关键协议与设计约定

1. **EPUB 解析与复用策略（`reader_zip` + `reader_epub`）**
   - ZIP 解析器仅依赖 ESP32-S3 ROM 内置 `rom/miniz.h`（`tinfl_decompress_mem_to_mem`）处理 STORE/DEFLATE，零第三方库依赖。
   - 首次打开 `.epub` 时按 `META-INF/container.xml → content.opf (manifest + spine)` 顺序逐章解压 XHTML，去除标签、还原 HTML 实体（`&nbsp;/&amp;/&lt;/&gt;/&quot;/&#xXXXX;`）并保留章节标题与段落换行，流式写入 `/sdcard/.reader/idx/<hash16>.utxt`（首行嵌入校验头记录源 EPUB 大小）。
   - 随后直接交由 `reader_txt` 引擎渲染：天然复用了 CJK 避头尾排版、`.idx` 分页缓存、章节 TOC、16 本书进度记忆、Deep Sleep 现场恢复以及 256KB 滑动窗口省电机制，二次打开 10MB EPUB `< 50 ms`。
2. **按需 Wi-Fi 网页工具、方案 A 配网与实时投屏遥控（`reader_wifi` + `reader_display`）**
   - 平时不初始化 Wi-Fi 射频（零待机功耗）；进入 `Wi-Fi Transfer & Mirror` 后优先读 `/sdcard/.reader/wifi.conf` 或 NVS 备份凭据连 STA（支持无 SD 卡配网）并自动 SNTP 校时写入 `U7 PCF8563T`；未配置或连接超时自动切 **`WIFI_MODE_APSTA`**（热点 `EPDiy-Reader-V1` / `12345678` / `http://192.168.4.1/`，同时保留 STA 扫描能力）。
   - **后台常驻投屏模式**：在 Wi-Fi 信息页按 `OK` 可保持 Wi-Fi 与实时投屏运行并进入书架/阅读/设置/自检全界面（顶栏显示 `[Wi-Fi]`）；按 `BACK` 完整停机并反初始化 Wi-Fi 恢复超低功耗。
   - **实时投屏协议（`ESCR` PackBits RLE 4bpp）**：`GET /api/screen/seq` 返回帧序号/电量/屏温；仅当序号变化时手机拉取 `GET /api/screen`（16 字节头 + 4bpp `front_fb` PackBits 压缩流，776KB 典型压缩至 15~45KB，零额外 PSRAM 拷贝），手机 HTML5 `<canvas>` 还原 `1072×1448` 16 灰阶真机画面并支持一键导出 PNG 截图。
   - **手机遥控与方案 A 配网接口**：`POST /api/key?act=...&press=...` 直接向中央 `evt_q` 注入逻辑按键（无屏/无物理按键亦可完整远程操控）；`GET /api/wifi/scan` 返回附近 Wi-Fi 列表；`POST /api/wifi/config` 保存家庭 Wi-Fi 至 NVS + `/sdcard/.reader/wifi.conf` 并自动重连；保留 `POST /api/upload`、`POST /api/time`、`POST /api/ota`、`GET /api/books`、`POST /api/delete`。
3. **原生 USB-C U 盘模式（`reader_usb_msc`）**
   - 通过 `Kconfig.projbuild` 提供 `CONFIG_READER_ENABLE_USB_MSC` 编译开关（默认关闭以保留 USB-Serial/JTAG 调试日志；启用后通过 `reader_storage_borrow_sdmmc_card()` 独占裸 SDMMC 卡句柄交由 `esp_tinyusb` MSC 挂载为电脑 U 盘，退出时归还并重扫书架）。

---

## 5. 关键工程防坑备忘（实板测试核对项）

1. **VCOM 安全范围**：软件限制在线调节范围在 `1000 mV ~ 2500 mV`（绝对值），首次上电请先进入「设置 → VCOM 校准」填入屏排线标注值并保存至 NVS。
2. **SD 卡热拔保护**：`SD_CD` 中断触发拔卡事件时，立即强制卸载 FATFS 并断 `3.3V_SD`，阅读页回退书架提示，不崩溃。
3. **2 层板降频开关**：在 `reader_storage.c` 中预留 `READER_SD_MAX_FREQ_KHZ` 配置项（4 层板默认 40 MHz `SDMMC_FREQ_HIGHSPEED`，2 层板如通信不稳定可一键改 20 MHz `SDMMC_FREQ_DEFAULT`）。
4. **字体兜底**：即使 SD 卡未放置 `.rbf` 字库，系统也自动回退 `FiraSans_20` 完整运行书架、英文 TXT 阅读、设置与硬件自检页，不会出现白屏或断言崩溃。
