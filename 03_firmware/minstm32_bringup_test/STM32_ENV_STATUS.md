# STM32 开发板环境与状态快照（AI 接手上下文）

> **文档定位**：专供个人开发与新接手 AI Agent 直接读取的 **正点原子 MiniSTM32 V3.5 硬件、工具链、烧录命令与最新固件状态快照**。  
> **快照时间**：`2026-12-30`  
> **所属项目**：桌面四季（Pocket Seasons）— MiniSTM32 V3.5 整机主线（见根目录 [README.md](file:///e:/TMP/下载/学习/PCB/README.md) 与 [桌面四季_STM32整机指导手册.md](file:///e:/TMP/下载/学习/PCB/桌面四季_STM32整机指导手册.md)）

---

## 1. 硬件实体规格与当前连接状态

| 项目 | 实测规格 / 状态 |
| :--- | :--- |
| **开发板型号** | 正点原子 **MiniSTM32 V3.5**（ALIENTEK MiniSTM32，实物丝印 `V3.5`，SD 卡槽已取空） |
| **主控芯片** | `STM32F103RCT6`（Cortex-M3，72 MHz 外部 8 MHz HSE，**256 KiB Flash / 48 KiB SRAM**，无硬件 FSMC） |
| **2.8" TFT-LCD** | **已插牢并实测点亮**，自动识别驱动 IC = **`ILI9341 (ID: 0x9341)`**，16 位 8080 并口横屏 `320×240`；**实测支持电阻触摸 (`XPT2046`)**，占用 `PC0..PC3, PC13` |
| **板载外设** | `64Mb (8MB)` W25Q64 SPI Flash、`2Kb` AT24C02 EEPROM、RTC、`USB_232 (CH340)`、原生 `USB Slave`、3 按键（`KEY0/KEY1/WK_UP`）、`RESET` 硬件复位键、蓝色自锁 **`ON/OFF`** 硬件电源总开关、2 LED（`LED0` 红 / `LED1` 绿） |
| **当前日常连接（Wi-Fi + ST-Link，推荐）** | **ESP32-C3 SuperMini 无线桥**常驻接 `P4`（`PA9/PA10`，拔除 `P4` 两颗 CH340 跳帽）+ **ST-Link V2**（`USB\VID_0483&PID_3748`，20-Pin 灰排线直连 JTAG/SWD 座，已实测不反灌供电）；`USB_232` 仅作唯一 5 V 供电入口。实现**无线数据推送/控音 + ST-Link 不断 Wi-Fi 一键烧录** |
| **维护串口连接（方案 A，备用）** | 拔掉 ESP32-C3 的 `PA9/PA10` 并插回 `P4` 两颗跳帽后，用单根 `USB_232 (CH340)` 数据线（`VID_1A86&PID_7523`，典型 `COM3`）执行串口一键烧录与有线联调 |
| **已实机扩展模块** | 阶段 1 **`SCD40`**（紫色无 LDO 版，接 `P5 + VOUT1 3.3V`）实测通过；阶段 2 **`ESP32-C3 SuperMini`**（MAC `00:FB:4A:E6:61:2C`，`21=TX→PA10`、`20=RX→PA9`、底板 `5V/GND` 供电，`192.168.31.137:9527`，`RSSI -49 dBm`）实测通过；后续按手册推进阶段 3 `PMS5003` → 阶段 4 内置电池与外壳 |

---

## 2. 本机工具链与已验证路径（已就绪，免重装）

| 组件 | 实测版本 / 绝对路径 |
| :--- | :--- |
| **操作系统 / Shell** | Windows 10/11，Windows PowerShell 5.1（不支持 `&&`，需用 `;`） |
| **Python** | `C:\Users\zachary\AppData\Local\Programs\Python\Python310\python.exe`（`Python 3.10.6`） |
| **已安装 Python 伴侣依赖** | `pyserial`、`numpy`、`psutil (7.2.2)`、`cryptography`、`pycaw (20260927)`、`comtypes (1.5.1)`、`winsdk (1.0.0b10)`、`sounddevice`、`Pillow`、`PySide6-Essentials (6.12.1)`、`pyqtgraph (0.14.0)` |
| **PlatformIO CLI** | **`PlatformIO Core 6.2.0`**<br>绝对路径：`C:\Users\zachary\AppData\Local\Programs\Python\Python310\Scripts\pio.exe` |
| **STM32 平台与工具** | `ststm32 @ 20.1.0` / `framework-arduinoststm32 @ 4.30100.0 (3.1.0)` / `toolchain-gccarmnoneeabi @ 1.120301.0 (12.3.1)` / `tool-stm32flash @ 0.7.0` / `tool-openocd @ 3.1200.7 (12.0)`（均已缓存本机） |
| **ESP32-C3 平台与工具** | `espressif32 @ 9.0.0` / `framework-arduinoespressif32 @ 4.40000.0 (4.0.0)` / `toolchain-riscv32-esp @ 15.2.0+20251204` / `tool-esptool @ 2.50400.0 (5.4.0)`（均已缓存本机） |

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
5. **串口烧录后若 `COM3` 暂未应答**：
   - `stm32flash` 收尾序列 `dtr,rts,-dtr` 会将 `RTS` 置 1、`DTR` 置 0；如需紧接着用脚本读诊断，可在打开串口后执行一次 `ser.rts = True; time.sleep(0.1); ser.rts = False` 释放复位再握手。
6. **游戏开发遥控器握持确认铁律**：
   - 开发任何支持红外遥控的游戏页面前，**必须先与用户确认遥控器是竖直拿取还是横置（例如左旋 90° 横握）**，再确定方向与动作键位映射。
7. **固件修改后自动烧录闭环铁律**：
   - **当前常驻模式（Wi-Fi + ST-Link）**：直接执行 `pio run -e minstm32_f103rc -t upload`（经 20-Pin SWD 烧录，无需停掉无线 `pc_monitor.py` 或拔插 `P4` 跳帽，复位后 1 秒内自动触发 `DEV_INFO` 全页补推）；
   - **纯串口维护模式（`P4` 插回 CH340 跳帽时）**：停掉 `pc_monitor.py` → `minstm32_serial` 烧录（`COM3`）→ 重启 `pc_monitor.py`。
8. **ESP32-C3 SuperMini 已验证硬件踩坑与适配**：
   - **全新空片反复 USB 断开（咚咚咚）**：按住右侧 `BOOT` 键不放 → 短按左侧 `RST` 键 → 松开 `BOOT` 键进入稳定 ROM 下载口（`VID:PID=303A:1001`）；首次从手动下载模式烧录完需单按一次 `RST` 或重插 Type-C 启动用户固件。
   - **陶瓷天线 Wi-Fi 关联失败（`status=6`）**：必须在 `WiFi.begin()` 后设置 `WiFi.setTxPower(WIFI_POWER_8_5dBm)`（默认 20 dBm 易致射频反射/供电跌落关联失败）；实测降至 8.5 dBm 后立即连上 `K2P_2.4G`（`RSSI = -49 dBm`）。
   - **Flash 模式与中文路径**：`03_firmware/esp32c3_wifi_bridge/platformio.ini` 已固化 `board_build.flash_mode = dio` 与 `build_dir = C:/pio_build/esp32c3_wifi_bridge`。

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

## 4. 当前固件、Git 与 PC 伴侣端实况（分支 `main` / 协议上报 `FW v2.9.6`）

> **历史实机核验记录（2026-12-29~30）**：ZT102A 万用表实测供电 `5V = 5.2 V`、`3V3 = 3.25 V`，`P5` 上拉 `4.7 kΩ` / 空闲 `3.3 V`，`P4` 拔帽隔离通过；紫色无 LDO **SCD40** 实测通过（呼气峰值 `8000 ppm`）；ESP32-C3 Wi-Fi 无线桥（`192.168.31.137:9527`）与 ST-Link V2 SWD 不断 Wi-Fi 一键烧录全通过；`2026-12-30` 已补齐 STM32 每 5 s 上报 `0x83`/`0x88`、外部 LSE 32.768 kHz RTC 离线时钟、**双层纯 SRAM 断联缓存（热环 180×5s + 冷环 600×60s）与 `0x0C/0x87` 停等补传协议**（`FW v2.9.6`），并实机完成 18 秒断联重连自动补传恢复折线图与桌面伴侣 STM32 单片机状态卡片联调。
> **Git / GitHub 状态（2026-12-30）**：`origin` → `git@github.com:BAKAMiku/pocket-seasons-stm32.git`；主分支 **`main`**（含 `v2.9.6` 固件、离线补传、LSE RTC 与 Windows 桌面伴侣 App）。

### 4.1 STM32 固件工程：`03_firmware/minstm32_bringup_test/`
- **当前源码版本**：协议 `DEV_INFO` 上报 **`FW v2.9.6`**（含 `0x83`/`0x88` 5 s 周期上报、外部 LSE 硬件 RTC/`0x86` 诊断、双层 SRAM 离线缓存与 `0x0C/0x87` 停等补传）；**8 页 UI**（当前页序：`PAGE_AQUARIUM=0` / `PAGE_SYSMON=1` / `PAGE_MEDIA=2` / `PAGE_CLOCK=3` / `PAGE_MARKETS=4` / `PAGE_ENV=5` / `PAGE_IR=6` / `PAGE_TETRIS=7`，`PAGE_COUNT=8`，其中 P7 点击进入坦克大战子界面）
- **本机构建资源实测**（`minstm32_f103rc`，`2026-12-30` ST-Link 实机烧录验证，含 `SERIAL_RX_BUFFER_SIZE=512`、1H/8H 趋势、双层离线补传环、会话状态机、LSE RTC、坦克大战与俄罗斯方块）：
  - **Flash（text + data）**：**`103,008 B`** / 262,144 B（`39.3%`）
  - **静态 RAM（data + bss）**：**`30,996 B`** / 49,152 B（`63.1%`，剩余 **`18,156 B`** 供栈与堆）
- **核心源码模块**：
  - [src/main.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/main.cpp)：8 页主循环调度、按键防抖、触摸事件分发、双串口协议解析、红外/诊断帧处理、SCD40 全页后台采集与 MCU 负载统计（仅在真实渲染/工作帧计入 `mcuBusyUs`）。
  - [src/tetris_core.h](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/tetris_core.h) / [src/tetris_core.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/tetris_core.cpp)：平台无关俄罗斯方块核心引擎（`10×20` 棋盘、7-bag 随机、顺时针旋转 + 踢墙、幽灵落点、360 ms 锁定延迟、110 ms 消行闪白、计分/等级加速），配套 PC 单元测试 [test_host/test_tetris_core.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/test_host/test_tetris_core.cpp)（4/4 通过）。
  - [src/ui_tetris.h](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/ui_tetris.h) / [src/ui_tetris.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/ui_tetris.cpp)：页面 8 — 俄罗斯方块（`20×10` 快照差分局部脏矩形低 CPU 渲染、`NEXT` 居中预览、升级进度条、触控 `GO/PAUSE`/`NEW` 按钮、切离自动暂停；遥控器左旋 90° 横握：`UP→左移`、`DOWN→右移`、`RIGHT→旋转`、`LEFT→软降`、`BACK/8/0/ALIENTEK→硬降`、`PLAY→开始/暂停/继续/重开`、`DELETE→立即重开`）。
  - [src/ir_nec_core.h](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/ir_nec_core.h) / [src/ir_nec_core.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/ir_nec_core.cpp)：平台无关 NEC 解码状态机（含毛刺分离 `glitchCount`、`IrError` 原因与 `lastRawBits/lastLowUs/lastHighUs` 诊断），配套 PC 回放测试 [test_host/test_ir_nec_replay.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/test_host/test_ir_nec_replay.cpp)（6/6 通过）。
  - [src/ir_receiver.h](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/ir_receiver.h) / [src/ir_receiver.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/ir_receiver.cpp)：`PA1 / TIM5_CH2` 硬件输入捕获（32 位 `1 us` 合成时间戳防 65.535 ms 溢出截断 + 96 点原始脉冲抓包缓冲）。
  - [src/ui_ir_test.h](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/ui_ir_test.h) / [src/ui_ir_test.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/ui_ir_test.cpp)：页面 7 — 红外遥控测试页（顶部电池/发射状态横幅、450 ms 实时脉冲灯、未知键 HEX 直显、80 ms 差量刷新；**点击屏幕进入坦克大战**）。
  - [src/ui_tank_battle.h](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/ui_tank_battle.h) / [src/ui_tank_battle.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/ui_tank_battle.cpp)：P7 子界面 — 经典坦克大战（`240×224` 15×14 网格 3 关循环、3 种敌坦、护盾、爆炸、空地局部擦除 `~1%` CPU；遥控器左旋 90° 横握：`RIGHT→上`、`LEFT→下`、`UP→左`、`DOWN→右`、`BACK`/`8`→开炮、`PLAY`→开始/暂停/重开；`KEY1` 或右下角 `< EXIT` 退出回 P7）。
  - [src/env_core.h](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/env_core.h) / [src/env_core.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/env_core.cpp)：平台无关环境采集核心（Sensirion CRC8、SCD40 解析、动态超时、1H 60×1m 与 8H 96×5m 纯 SRAM 趋势桶、跨失效期断线标志与大时间跳变保护），配套 PC 回放测试 [test_host/test_env_core_replay.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/test_host/test_env_core_replay.cpp)（12/12 通过）。
  - [src/soft_i2c.h](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/soft_i2c.h) / [src/soft_i2c.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/soft_i2c.cpp) & [src/scd40_driver.h](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/scd40_driver.h) / [src/scd40_driver.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/scd40_driver.cpp)：P5 (`PC11/PC12`) 开漏软件 I²C 与 SCD40 非阻塞状态机驱动（含首样本/无新样本限频自动重启测量），配套 PC 驱动回放测试 [test_host/test_scd40_driver_replay.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/test_host/test_scd40_driver_replay.cpp)（3/3 通过）。
  - [src/ui_env.h](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/ui_env.h) / [src/ui_env.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/ui_env.cpp)：页面 6 — 室内空气监测（温湿度、CO₂、PM 预留位、触屏切换 1H/8H 趋势图与 P5 I²C 诊断浮层）。
  - [src/lcd_driver.h](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/lcd_driver.h) / [src/lcd_driver.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/lcd_driver.cpp)：ILI9341/ST7789/ILI9325 自动识别、5×7 ASCII 字体、`lcdBlitRect()` 高速推屏。
  - [src/touch_xpt2046.h](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/touch_xpt2046.h) / [src/touch_xpt2046.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/touch_xpt2046.cpp)：XPT2046 电阻触摸采样与坐标映射。
  - [src/protocol_cdc.h](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/protocol_cdc.h) / [src/protocol_cdc.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/protocol_cdc.cpp)：二进制紧凑帧 + CRC16 + 独立残帧超时（500 ms）+ 平台无关会话状态机（支持 `0x01`, `0x05`~`0x0B`, `0x81`, `0x82`, `0x83`, `0x84`, `0x85`），配套 PC 回放测试 [test_host/test_session_protocol_replay.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/test_host/test_session_protocol_replay.cpp)（6/6 通过）。
  - [src/ui_mcu_bar.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/ui_mcu_bar.cpp)：底部共享 16 px MCU 资源条。
  - [src/ui_aquarium.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/ui_aquarium.cpp)：页面 1 — 赛博鱼缸（19.3 KB 分带缓冲无闪烁图层，25 FPS 占 CPU ~35%，按键/触屏喂食，海龟-海星互动）。
  - [src/ui_sysmon.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/ui_sysmon.cpp)：页面 2 — Windows PC CPU/内存 Top5/网络监控（支持全页后台每 5s 记录 CPU 历史）。
  - [src/ui_media.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/ui_media.cpp)：页面 3 — Windows 音量与 SMTC 多媒体详情。
  - [src/ui_clock_weather.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/ui_clock_weather.cpp)：页面 4 — 复古翻页时钟 + 实时天气（触屏切换主题）。
  - [src/ui_markets.cpp](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/src/ui_markets.cpp)：页面 5 — 全球 6 标的金融行情看板（触屏切换 `1D/1Y`）。

### 4.2 Windows PC 伴侣端：`04_pc_companion/`
- **[launch_companion.pyw](file:///e:/TMP/下载/学习/PCB/04_pc_companion/launch_companion.pyw) / `desktop_app/`（主力桌面 App）**：PySide6 + PyQtGraph + SQLite WAL 桌面伴侣（Win10 托盘常驻、开机自启、单实例锁、24 小时温度/湿度/CO₂ 同图三轴/归一化趋势图、悬停准星、离线缺口断线与 CSV 导出），已完整接管所有 PC 推送与反向控音任务（桌面快捷方式 `桌面四季伴侣.lnk`）。
- [companion_engine.py](file:///e:/TMP/下载/学习/PCB/04_pc_companion/companion_engine.py) / [env_store.py](file:///e:/TMP/下载/学习/PCB/04_pc_companion/env_store.py) / [app_config.py](file:///e:/TMP/下载/学习/PCB/04_pc_companion/app_config.py)：后台通信与推送引擎、SQLite WAL 本地库（`%LOCALAPPDATA%\PocketSeasons\env_history.db`）与配置/自启管理。
- [pc_monitor.py](file:///e:/TMP/下载/学习/PCB/04_pc_companion/pc_monitor.py)：命令行伴侣程序（纯终端调试备用；内置 `DTR=False, RTS=False`）。
- [read_ir_diag.py](file:///e:/TMP/下载/学习/PCB/04_pc_companion/read_ir_diag.py)：命令行红外诊断与抓包工具（`CMD_GET_DIAG 0x0B` → `CMD_IR_DIAG 0x84` / `CMD_IR_PULSES 0x85`，支持 `--watch` 与 `--pulses`）。
- [data_feeds.py](file:///e:/TMP/下载/学习/PCB/04_pc_companion/data_feeds.py)：天气与金融行情数据源。
- [protocol.py](file:///e:/TMP/下载/学习/PCB/04_pc_companion/protocol.py) / [backfill_client.py](file:///e:/TMP/下载/学习/PCB/04_pc_companion/backfill_client.py) / [read_rtc_diag.py](file:///e:/TMP/下载/学习/PCB/04_pc_companion/read_rtc_diag.py) & `test_*.py`：二进制帧协议编解码（含 `0x0C`/`0x83`/`0x86`/`0x87`/`0x88`）与全量单元测试（22/22 通过）。

### 4.3 ESP32-C3 无线串口桥工程：`03_firmware/esp32c3_wifi_bridge/`
- **当前分支与提交**：`feat/wifi-bridge`（`e7aad78`），支持明文 TCP（当前日常家用）与 mTLS 双向认证（通过 `BRIDGE_ENABLE_MTLS` 一键切换，[gen_mtls_certs.py](file:///e:/TMP/下载/学习/PCB/04_pc_companion/gen_mtls_certs.py) 生成证书）。
- **已验证特性**：单客户端门禁、TCP Keepalive + 15 s 空闲死连接清理、Wi-Fi 掉线主动清理客户端、128 B / 4 ms 分批写入 UART1 防 603 B 突发溢出、`WIFI_POWER_8_5dBm` + `dio` 模式；实机在 `192.168.31.137:9527`（`RSSI -49 dBm`）完成无线握手、多页实时推送、无线反向控音（`40% → 48%`）与 ST-Link 不断 Wi-Fi 一键烧录无缝恢复。

---

## 5. 一键编译、烧录与联调命令

```powershell
# 1. 编译 STM32 固件
Set-Location -LiteralPath 'e:\TMP\下载\学习\PCB\03_firmware\minstm32_bringup_test'; & 'C:\Users\zachary\AppData\Local\Programs\Python\Python310\Scripts\pio.exe' run -e minstm32_f103rc

# 2. 方案 B（当前常驻推荐）：ST-Link V2 SWD 一键烧录（Wi-Fi 不断线，无需停无线 pc_monitor.py）
Set-Location -LiteralPath 'e:\TMP\下载\学习\PCB\03_firmware\minstm32_bringup_test'; & 'C:\Users\zachary\AppData\Local\Programs\Python\Python310\Scripts\pio.exe' run -e minstm32_f103rc -t upload

# 3. 方案 A（维护备用）：插回 P4 跳帽后用 USB_232 (COM3) 串口烧录（先停 pc_monitor.py）
Set-Location -LiteralPath 'e:\TMP\下载\学习\PCB\03_firmware\minstm32_bringup_test'; & 'C:\Users\zachary\AppData\Local\Programs\Python\Python310\Scripts\pio.exe' run -e minstm32_serial -t upload --upload-port COM3

# 4. 编译并烧录 ESP32-C3 无线桥（需先断开底板 5V 线，单独插电脑 Type-C）
Set-Location -LiteralPath 'e:\TMP\下载\学习\PCB\03_firmware\esp32c3_wifi_bridge'; & 'C:\Users\zachary\AppData\Local\Programs\Python\Python310\Scripts\pio.exe' run -e esp32c3_supermini -t upload --upload-port COM5

# 5. 启动 Windows PC 伴侣端（无线 Wi-Fi 桥模式）
& 'C:\Users\zachary\AppData\Local\Programs\Python\Python310\python.exe' -u 'e:\TMP\下载\学习\PCB\04_pc_companion\pc_monitor.py' --tcp 192.168.31.137:9527 -v
```

---

## 6. 下一步开发待办（对接指导手册阶段 1–4 与板载扩展）

1. **阶段 1（CO₂ 硬件接入与失效恢复实机验收）**：SCD40 基础接入与呼气响应已实机通过（`TBD-02`）；待补做单板复位（传感器保电）与断流恢复切页触摸实机验收（`P1-1-04`），并补测裸板电流。
2. **板载红外遥控、坦克大战与 P8 俄罗斯方块**：✅ 已完成并合入 `main`（`v2.9.1` / `v2.9.3`）。
3. **阶段 2（Wi-Fi 无线串口桥）**：✅ 已实机验证通过（`feat/wifi-bridge` `e7aad78`；PC 端 `transport.py` / `pc_monitor.py --tcp` / `gen_mtls_certs.py` 13/13 单测通过；ESP32-C3 SuperMini 无线推送、无线控音与 ST-Link 不断 Wi-Fi 一键烧录无缝恢复均已实机通过；当前保持明文 TCP 家用，后续封箱或公网/办公环境可一键切 mTLS，并按需评估 `0x83` 环境上报）。
4. **阶段 3–4（PM + 电池与外壳）**：接入 PMS5003（`PA3` 只收 + `PA4` SET）、内置电池电源路径与外电检测，完成 3D 打印外壳三轮试装与 24 小时回归验收。目前 [02_mechanical/pocket_seasons_3d_draft.html](file:///e:/TMP/下载/学习/PCB/02_mechanical/pocket_seasons_3d_draft.html) 与 [02_mechanical/pocket_seasons_draft.scad](file:///e:/TMP/下载/学习/PCB/02_mechanical/pocket_seasons_draft.scad) 已更新至 **`v1.1` 外壳预留版**（已按外部评审修正 SCD40 净空、PM 进排风隔板，并提前预留机顶 SD 导向槽+防尘盲盖与右上麦克风声学位；录音/SD 内部硬件实现暂缓待定）。
