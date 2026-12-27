# STM32 开发板环境与状态快照（AI 接手上下文）

> **文档定位**：专供个人开发与新接手 AI Agent 直接读取的 **正点原子 MiniSTM32 V3.5 硬件、工具链、烧录命令与最新固件状态快照**。  
> **快照时间**：`2026-12-27`  
> **所属项目**：桌面四季（Pocket Seasons）— MiniSTM32 V3.5 整机主线（见根目录 [README.md](file:///e:/TMP/下载/学习/PCB/README.md) 与 [桌面四季_STM32整机指导手册.md](file:///e:/TMP/下载/学习/PCB/桌面四季_STM32整机指导手册.md)）

---

## 1. 硬件实体规格与当前连接状态

| 项目 | 实测规格 / 状态 |
| :--- | :--- |
| **开发板型号** | 正点原子 **MiniSTM32 V3.5**（ALIENTEK MiniSTM32，实物丝印 `V3.5`，SD 卡槽已取空） |
| **主控芯片** | `STM32F103RCT6`（Cortex-M3，72 MHz 外部 8 MHz HSE，**256 KiB Flash / 48 KiB SRAM**，无硬件 FSMC） |
| **2.8" TFT-LCD** | **已插牢并实测点亮**，自动识别驱动 IC = **`ILI9341 (ID: 0x9341)`**，16 位 8080 并口横屏 `320×240`；**实测支持电阻触摸 (`XPT2046`)**，占用 `PC0..PC3, PC13` |
| **板载外设** | `64Mb (8MB)` W25Q64 SPI Flash、`2Kb` AT24C02 EEPROM、RTC、`USB_232 (CH340)`、原生 `USB Slave`、3 按键（`KEY0/KEY1/WK_UP`）、`RESET` 硬件复位键、蓝色自锁 **`ON/OFF`** 硬件电源总开关、2 LED（`LED0` 红 / `LED1` 绿） |
| **当前有线连接（方案 A）** | **单根 `USB_232 (CH340)` 数据线**（`VID_1A86&PID_7523`，典型 `COM3`），实现**免插拔一键串口烧录 + 实时通信合一**，且板载 `ON/OFF` 电源开关原生可用 |
| **备用烧录器（方案 B）** | **ST-Link V2**（`USB\VID_0483&PID_3748`，Windows 驱动已就绪；接 20-Pin JTAG 座 `Pin7=SWDIO`, `Pin9=SWCLK`, `Pin4/20=GND` 用于单步调试或救砖） |
| **待扩展模块** | 按指导手册分 4 阶段接入：`SCD40`（CO₂/温湿度）→ `ESP32-C3`（Wi-Fi 串口桥）→ `PMS5003`（PM2.5/PM10）→ 内置电池电源路径模块 |

---

## 2. 本机工具链与已验证路径（已就绪，免重装）

| 组件 | 实测版本 / 绝对路径 |
| :--- | :--- |
| **操作系统 / Shell** | Windows 10/11，Windows PowerShell 5.1（不支持 `&&`，需用 `;`） |
| **Python** | `C:\Users\zachary\AppData\Local\Programs\Python\Python310\python.exe`（`Python 3.10.6`） |
| **已安装 Python 伴侣依赖** | `pyserial`、`numpy`、`psutil (7.2.2)`、`pycaw (20260927)`、`comtypes (1.5.1)`、`winsdk (1.0.0b10)`、`sounddevice`、`Pillow` |
| **PlatformIO CLI** | **`PlatformIO Core 6.2.0`**<br>绝对路径：`C:\Users\zachary\AppData\Local\Programs\Python\Python310\Scripts\pio.exe` |
| **STM32 平台与工具** | `ststm32 @ 20.1.0` / `framework-arduinoststm32 @ 4.30100.0 (3.1.0)` / `toolchain-gccarmnoneeabi @ 1.120301.0 (12.3.1)` / `tool-stm32flash @ 0.7.0` / `tool-openocd @ 3.1200.7 (12.0)`（均已缓存本机） |

### ⚠️ 关键本机踩坑与已解决约束（新 AI 必读）
1. **中文路径导致 GNU `ld.exe` 链接失败**：
   - 必须在 [platformio.ini](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/platformio.ini) 中强制指定纯英文构建目录：`build_dir = C:/pio_build/minstm32_bringup_test`。
2. **必须关闭 JTAG 释放 `PB3/PB4/PA15`**：
   - `PB3/PB4` 被 LCD 数据线占用，`PA15` 被 `KEY1` 占用；固件初始化必须执行 `__HAL_AFIO_REMAP_SWJ_NOJTAG()`。
3. **正点原子 `USB_232 (CH340)` 一键下载时序与防误复位铁律**：
   - **一键串口烧录**：`stm32flash` 必须传入 **`-i rts,dtr,-rts,-dtr:dtr,rts,-dtr`**（已固化在 `[env:minstm32_serial]`）。
   - **PC 端打开串口防黑屏**：正点原子底板一键下载电路在 `DTR=False & RTS=True` 时会持续拉低 `NRST` 导致黑屏！Python `pyserial` 打开串口前**必须先设置 `ser.dtr = False; ser.rts = False`** 再 `ser.open()`（已在 `pc_monitor.py` 中固化）。
   - **串口烧录前需先停止 `pc_monitor.py`** 释放 COM 口，烧录完再重启。
   - **阶段 2 接入无线桥后**：若 P4 跳帽断开 CH340，则需恢复维护位置（断电隔离外设、拔桥接线、插回跳帽）或使用 ST-Link SWD 烧录。
4. **HSE 8 MHz 系统时钟覆写**：
   - 已在 [src/sys_clock.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/sys_clock.cpp) 覆写 `SystemClock_Config()` 为外部 8 MHz HSE → 72 MHz SYSCLK + 48 MHz 精准 USB 时钟。

---

## 3. 已验证引脚映射表（MiniSTM32 V3.5）

| 外设 | 引脚 | 电气 / 当前固件用途 |
| :--- | :--- | :--- |
| **LED0（红灯）** | `PA8` | 低电平点亮；当前固件保持**常灭** |
| **LED1（绿灯）** | `PD2` | 低电平点亮；心跳指示 |
| **KEY0 / KEY1** | `PC5` / `PA15` | 上拉输入（按下 `LOW`）；媒体页控音 `VOL-`/`VOL+`，鱼缸页 `KEY0` 喂食；空气页规划 `KEY0` 切趋势、`KEY1` 查状态 |
| **WK_UP** | `PA0` | 下拉输入（按下 `HIGH`）；30 ms 消抖 + 上升沿单次触发全局向后翻页 |
| **RESET / ON-OFF** | `NRST` / 5V 开关 | 板载硬件复位键与蓝色自锁电源开关 |
| **USART1 (CH340)** | `PA9 (TX)` / `PA10 (RX)` | `USB_232` 串口（`115200`）；阶段 2 经 P4 与 ESP32-C3 无线桥二选一 |
| **原生 USB Slave** | `PA11 (DM)` / `PA12 (DP)` | 已启用 USB CDC (`Serial`)，与 `Serial1` 双通道并行解析协议 |
| **TFT-LCD 并口** | `PC6(RD)`, `PC7(WR)`, `PC8(RS)`, `PC9(CS)`, `PC10(BL)` + `PB0..15` | 寄存器级高速 16 位 8080 并口（含 `lcdBlitRect` 突发推屏） |
| **电阻触摸 (XPT2046)** | `PC0`, `PC1`, `PC2`, `PC3`, `PC13` | 鱼缸喂食、时钟主题切换与后续熄屏唤醒 |

---

## 4. 当前固件、Git 与 PC 伴侣端实况（实机运行 `FW v2.9.0`）

> **实机核验记录（2026-12-27）**：已通过 `minstm32_serial` (`COM3`) 烧录并实机握手确认 `DEV_INFO = FW v2.9.0 | proto_ver=1 | LCD=320x240`；第 6 页 `KEY1` 诊断界面空板实测 `P5 (PC11/PC12)` 软件 I²C **`0x50(EEP):ACK`**、**`0x62(SCD):NACK`**；板载红外 `PA1 (TIM5_CH2)` 与第 7 页测试页及 `DS0` 25 ms 红灯反馈已上线；`SERIAL_RX_BUFFER_SIZE=512` 与 `DEV_INFO` 重启即时补推已生效。  
> **Git / GitHub 状态（2026-12-27）**：`origin` → `git@github.com:BAKAMiku/pocket-seasons-stm32.git`（`main` 追踪 `origin/main`，SSH Ed25519 认证通过，根提交 `6056254` 已推送 53 个文件；`.gitignore` 排除 `_archive_esp32_pcb/`、`00_specs/minstm32_refs/`、`.pio/` 与编译产物，保留 `output/pdf/`）。

### 4.1 STM32 固件工程：`03_firmware/minstm32_bringup_test/`
- **当前源码与实机版本**：**`FW v2.9.0`**（7 页 UI：`PAGE_SYSMON` / `PAGE_MEDIA` / `PAGE_AQUARIUM` / `PAGE_CLOCK` / `PAGE_MARKETS` / `PAGE_ENV` / `PAGE_IR`）
- **本机构建资源实测**（`minstm32_serial`，含 `SERIAL_RX_BUFFER_SIZE=512`）：
  - **Flash（text + data）**：**`77,820 B`** / 262,144 B（`29.7%`）
  - **静态 RAM（data + bss）**：**`29,680 B`** / 49,152 B（`60.4%`，剩余 **`19,472 B`** 供栈与堆）
- **核心源码模块**：
  - [src/main.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/main.cpp)：6 页主循环调度、按键防抖、触摸事件分发、双串口协议解析、SCD40 全页后台采集与 MCU 负载统计。
  - [src/env_core.h](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/env_core.h) / [src/env_core.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/env_core.cpp)：平台无关环境采集核心（Sensirion CRC8、SCD40 解析、动态超时、44 点趋势断口队列），配套 PC 回放测试 [test_host/test_env_core_replay.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/test_host/test_env_core_replay.cpp)（7/7 通过）。
  - [src/soft_i2c.h](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/soft_i2c.h) / [src/soft_i2c.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/soft_i2c.cpp) & [src/scd40_driver.h](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/scd40_driver.h) / [src/scd40_driver.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/scd40_driver.cpp)：P5 (`PC11/PC12`) 开漏软件 I²C 与 SCD40 非阻塞状态机驱动。
  - [src/ui_env.h](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/ui_env.h) / [src/ui_env.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/ui_env.cpp)：页面 6 — 室内空气监测（CO₂ 大字读数、温湿度、PM 预留位、44 点趋势图与 P5 I²C 诊断浮层）。
  - [src/lcd_driver.h](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/lcd_driver.h) / [src/lcd_driver.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/lcd_driver.cpp)：ILI9341/ST7789/ILI9325 自动识别、5×7 ASCII 字体、`lcdBlitRect()` 高速推屏。
  - [src/touch_xpt2046.h](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/touch_xpt2046.h) / [src/touch_xpt2046.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/touch_xpt2046.cpp)：XPT2046 电阻触摸采样与坐标映射。
  - [src/protocol_cdc.h](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/protocol_cdc.h) / [src/protocol_cdc.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/protocol_cdc.cpp)：二进制紧凑帧 + CRC16（支持 `0x01`, `0x05`~`0x09`, `0x81`, `0x82`）。
  - [src/ui_mcu_bar.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/ui_mcu_bar.cpp)：底部共享 16 px MCU 资源条。
  - [src/ui_sysmon.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/ui_sysmon.cpp)：页面 1 — Windows PC CPU/内存 Top5/网络监控。
  - [src/ui_media.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/ui_media.cpp)：页面 2 — Windows 音量与 SMTC 多媒体详情。
  - [src/ui_aquarium.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/ui_aquarium.cpp)：页面 3 — 赛博鱼缸（19.3 KB 分带缓冲无闪烁图层，按键/触屏喂食）。
  - [src/ui_clock_weather.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/ui_clock_weather.cpp)：页面 4 — 复古翻页时钟 + 实时天气（触屏切换主题；右侧天气卡已优化大字温度及 `H/L`、`FL` 的 `°C` 空心度数符号与间距）。
  - [src/ui_markets.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/ui_markets.cpp)：页面 5 — 全球 6 标的金融行情看板。

### 4.2 Windows PC 伴侣端：`04_pc_companion/`
- [pc_monitor.py](file:///e:/TMP/下载/学习/PCB/04_pc_companion/pc_monitor.py)：主力伴侣程序（1 Hz 推送系统指标与 Top5 进程（已过滤 `svchost`）、变化推送媒体与音量、定时推送天气与行情、响应 `0x81` 反向控音；内置 `DTR=False, RTS=False`）。
- [data_feeds.py](file:///e:/TMP/下载/学习/PCB/04_pc_companion/data_feeds.py)：天气与金融行情数据源。
- [protocol.py](file:///e:/TMP/下载/学习/PCB/04_pc_companion/protocol.py) & [test_protocol.py](file:///e:/TMP/下载/学习/PCB/04_pc_companion/test_protocol.py)：二进制帧协议编解码与单元测试。

---

## 5. 一键编译、烧录与联调命令

```powershell
# 1. 编译固件（默认方案 A：minstm32_serial）
Set-Location -LiteralPath 'e:\TMP\下载\学习\PCB\03_firmware\minstm32_bringup_test'; & 'C:\Users\zachary\AppData\Local\Programs\Python\Python310\Scripts\pio.exe' run

# 2. 方案 A：单根 USB_232 (COM3) 一键串口烧录（先停 pc_monitor.py）
Set-Location -LiteralPath 'e:\TMP\下载\学习\PCB\03_firmware\minstm32_bringup_test'; & 'C:\Users\zachary\AppData\Local\Programs\Python\Python310\Scripts\pio.exe' run -e minstm32_serial -t upload --upload-port COM3

# 3. 方案 B：ST-Link V2 SWD 烧录（备用/救砖）
Set-Location -LiteralPath 'e:\TMP\下载\学习\PCB\03_firmware\minstm32_bringup_test'; & 'C:\Users\zachary\AppData\Local\Programs\Python\Python310\Scripts\pio.exe' run -e minstm32_f103rc -t upload

# 4. 启动 Windows PC 伴侣端
& 'C:\Users\zachary\AppData\Local\Programs\Python\Python310\python.exe' -u 'e:\TMP\下载\学习\PCB\04_pc_companion\pc_monitor.py' -v
```

---

## 6. 下一步开发待办（对接指导手册阶段 1–4 与板载扩展）

1. **阶段 1（CO₂ 硬件验收）**：已购紫色无 LDO SCD40 模块（板载 `10 kΩ` 上拉，针序 `GND/VDD/SCL/SDA`）与 ZT102A 万用表；到货后复测 `P5` 电压/裸板功耗并接入 `VOUT1 (3.3V)` + `P5 (PC11/PC12)` 完成实机读数与通风对比验收。
2. **板载红外遥控模块开发**：✅ 已完成（`TIM5_CH2` 输入捕获、正点原子码表、第 7 页 `PAGE_IR` 测试页、`DS0` 25 ms 红灯提示、PC 端 5/5 回放单测通过）。
3. **阶段 2（Wi-Fi）**：抽出 `pc_monitor.py` 传输层支持局域网 TLS/TCP 连接 ESP32-C3 无线串口桥；实测并增大 STM32 串口接收缓冲应对 603 B 切页突发；按需评估 `0x83` 环境上报。
4. **阶段 3–4（PM + 电池与外壳）**：接入 PMS5003（`PA3` 只收 + `PA4` SET）、内置电池电源路径与外电检测，完成 3D 打印外壳三轮试装与 24 小时回归验收。
