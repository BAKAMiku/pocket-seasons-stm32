# 桌面四季｜开发、接线与联调环境

**2027-01-01 · MiniSTM32 V3.5 + ESP32-C3 SuperMini + Windows 伴侣**

[项目状态与验证结果](../../PROJECT_STATUS.md) · [产品需求](../../00_specs/PRD_桌面四季.md) · [引脚、供电及协议契约](../../00_specs/SSOT_机电软接口契约.md) · [整机验收](../../桌面四季_STM32整机指导手册.md)

本页用于恢复开发环境、接回已验证硬件和复现测试。命令均在仓库根目录的 PowerShell 执行。仅检查软件时使用第 1、3、4 节。**第 5 节的上传命令会改写设备。** 版本、测试通过数和当前待办统一维护在项目状态页。

## 1. 本机工具链

本机根目录为 `E:\TMP\下载\学习\PCB`。2027-01-01 核对了命令路径、Python 包元数据和 PlatformIO 缓存。下列版本供复现，依赖下限见 [requirements.txt](../../04_pc_companion/requirements.txt)。

| 组件 | 本机记录 |
|---|---|
| 系统及终端 | Windows 10，系统内部版本 19045，本次 PowerShell 7.7.0。旧环境也使用过 Windows PowerShell 5.1 |
| Python | 3.10.6，`%LOCALAPPDATA%\Programs\Python\Python310\python.exe`，同目录有 `pythonw.exe` |
| PlatformIO | Core 6.2.0，`Python310\Scripts\pio.exe`。可用 `python -m platformio` 指定同一解释器 |
| 主机 C++ 测试 | MinGW-w64 `g++` 8.1.0，`C:\Windows\mingw64\bin\g++.exe`，C++17 |
| STM32 | `ststm32 20.1.0`，Arduino STM32 3.1.0（包 4.30100.0），GCC Arm 12.3.1，stm32flash 0.7.0，OpenOCD 包 3.1200.7 |
| C3 | `espressif32 9.0.0`，Arduino ESP32 4.0.0（包 4.40000.0），RISC-V 工具链 15.2.0+20251204，esptool 包 2.50400.0 |
| 伴侣 | pyserial 3.5、psutil 7.2.2、cryptography 46.0.5、pycaw 20260927、comtypes 1.5.1、winsdk 1.0.0b10、PySide6-Essentials 6.12.1、pyqtgraph 0.14.0、NumPy 2.2.6 |

```powershell
Get-Command python, pythonw, pio, g++
python --version
python -m platformio --version
python -m pip check
# 仅在新环境或缺少伴侣依赖时执行
# python -m pip install -r 04_pc_companion/requirements.txt
```

[STM32 配置](platformio.ini)和 [C3 配置](../esp32c3_wifi_bridge/platformio.ini)分别使用 `C:/pio_build/minstm32_bringup_test` 和 `C:/pio_build/esp32c3_wifi_bridge`。本机 GNU 链接器曾在中文构建路径下失败，保留纯英文输出路径。配置未锁定全部平台版本，换机复现时核对实际工具包。

## 2. 硬件与供电位置

**当前裸板。** 以下沿用 2026-12-29～30 实机接法。日常仅通过底板 `USB_232` 输入 5 V，C3 占用 USART1，ST-Link V2 经 20 针接口走 SWD。现有裸板没有内置电池接管能力。切换接线前断电，后续装入电池还要隔离电池和外设供电。

| 对象 | 接线与约束 |
|---|---|
| 主控 | 正点原子 MiniSTM32 V3.5，STM32F103RCT6，256 KiB Flash / 48 KiB SRAM。[时钟配置](src/sys_clock.cpp)使用 8 MHz HSE、72 MHz 系统时钟、48 MHz USB 时钟。板载 RTC 使用 LSE 路径，诊断时核对实际时钟源及校时标志 |
| 屏与触摸 | 已插 2.8 英寸 ILI9341（ID `0x9341`），320 × 240。PB0～15 数据，PC6～10 控制，PC10 背光。XPT2046 用 PC0～3、PC13。初始化保留 `__HAL_AFIO_REMAP_SWJ_NOJTAG()`，释放 PB3/PB4/PA15 并保留 SWD |
| 按键与指示 | WK_UP 在 PA0，KEY0 在 PC5，KEY1 在 PA15。PA1 / TIM5_CH2 接 NEC 红外。PA8 红灯随红外事件短闪，PD2 绿灯作心跳。板载复位和蓝色开关须可接近 |
| SCD40 | 现有紫色无 LDO 模块，已焊排针。VOUT1 的 3.3 V / GND 供电，P5 的 PC11=SDA、PC12=SCL，软件 I²C，地址 `0x62`。共享总线上的 AT24C02（`0x50`）不得改写 |
| 无线桥 | 断电拔下 P4 两颗 CH340 跳帽。C3 GPIO21 TX → PA10 RX，GPIO20 RX ← PA9 TX，共地。底板 5 V 给该 SuperMini 供电，通信为 3.3 V 逻辑、115200 8N1。禁止 CH340 和 C3 同时驱动 PA10 |
| PMS5003 | 2027-01-02 已实机接通标准 32 B 帧模块。底板 5 V / GND 供电，TXD (3.3 V) → `PA3`（USART2 只收 DMA1_Channel6 128 B 环），SET → `PA4`（高工作 / 低休眠停扇）。SD 卡槽须取空并禁 SD，`PA2` 由固件显式拉高锁住 W25Q64 且禁用 USART2 TX，不接 PM 的 RX/RESET |
| 维护 | PA13/PA14 保留 SWD。ST-Link V2 历史设备标识 `0483:3748`。板载 CH340 为 `1A86:7523`。原生 USB CDC 用 PA11/12，固件可解析两路输入，同一时刻仅允许一个活动 PC 会话 |

**待验证扩展。** 阶段 4 待接入内置电池与电源路径模块，`PC4` 候选读外电状态。复核 `PC4` 无其他占用及信号电平，禁止给 GPIO 送入 5 V。详见 [SSOT §2～3](../../00_specs/SSOT_机电软接口契约.md)。

装入电源模块后，日常改由整机外电入口供电。禁止电脑 USB 与电源模块的 5 V 输出并联。优先用预制插头和线束，必要时仅焊普通直插排针或导线。禁止手焊贴片和修改成品板电路。记录接头正面针序、线长、带线外形及断电拆装顺序，供小型化时复用。

## 3. 编译与身份核对

以下只构建，写入配置指定的本机构建目录，不上传。若需保留已有镜像，先另存并记录哈希，或在临时副本把 `build_dir` 改到独立英文目录。STM32 默认环境是 `minstm32_serial`，日常 SWD 请显式指定 `minstm32_f103rc`。

```powershell
python -m platformio run -d 03_firmware/minstm32_bringup_test -e minstm32_f103rc -e minstm32_serial
Get-FileHash -Algorithm SHA256 -Path 'C:\pio_build\minstm32_bringup_test\*\firmware.bin'
python -m platformio run -d 03_firmware/esp32c3_wifi_bridge -e esp32c3_supermini
```

C3 缺少本地 `include/bridge_config.h` 时会使用[示例配置](../esp32c3_wifi_bridge/include/bridge_config.example.h)，可用于构建检查。实机使用前在本地复制模板并填写 2.4 GHz 网络参数，已有文件不要覆盖。SuperMini 使用 `dio` 和 GPIO21/20，勿选引脚不同的 `esp32c3_devkitm1`。本板历史上关联失败时，`WiFi.begin()` 后设 `WIFI_POWER_8_5dBm` 曾恢复连接。

记录 `git rev-parse HEAD`、工作区差异、构建环境、镜像 SHA-256 和实机 `0x82`。握手能确认版本与分辨率，同版本的不同镜像仍需单独核对。构建资源应区分静态 RAM、堆栈共享区、PlatformIO Flash 统计和实际文件长度。

## 4. 无硬件回归测试

**Windows 伴侣。** 从根目录运行。检查最后的用例汇总及解释器退出时的后台异常。若需无窗口运行，可仅在测试终端设置 `$env:QT_QPA_PLATFORM = 'offscreen'`，图形伴侣另开普通终端启动。

```powershell
python -B -m unittest discover -s 04_pc_companion -v
```

**固件主机测试。** 下列命令在临时目录生成测试程序，使用 [mock_arduino](test_host/mock_arduino) 和真实解析逻辑，既不连接串口，也不写开发板。

```powershell
Push-Location '03_firmware/minstm32_bringup_test'
try {
    $out = Join-Path $env:TEMP ("seasons-" + [guid]::NewGuid().ToString("N"))
    New-Item -ItemType Directory -Path $out | Out-Null
    $cases = [ordered]@{
        env_core_replay = @("env_core")
        scd40_driver_replay = @("scd40_driver","env_core")
        pms5003_replay = @("pms5003_driver","env_core","env_backlog")
        session_protocol_replay = @("protocol_cdc")
        env_backlog_replay = @("env_backlog")
        ir_nec_replay = @("ir_nec_core")
        tetris_core = @("tetris_core")
    }
    foreach ($test in $cases.Keys) {
        $sources = $cases[$test] | ForEach-Object { "src/$_.cpp" }
        $bin = Join-Path $out "$test.exe"
        g++ -std=c++17 -Itest_host/mock_arduino "test_host/test_$test.cpp" $sources -o $bin
        if ($LASTEXITCODE -ne 0) { throw "$test 编译失败" }
        & $bin
        if ($LASTEXITCODE -ne 0) { throw "$test 未通过" }
        Remove-Item -LiteralPath $bin
    }
    Remove-Item -LiteralPath $out
} finally { Pop-Location }
```

## 5. 烧录与切换接线

按接线选择其中一种。沿用项目约定，修改固件代码并编译通过后按当前工作位置完成烧录及复位联调。纯文档更新和离线复核不触发上传。端口号是历史示例，先用 `python -m platformio device list` 核对本机枚举。

**日常 STM32 · Wi-Fi + ST-Link。** 保持 P4 拔帽、C3 接线和单一路径供电。SWD 复位后检查伴侣收到 `DEV_INFO` 并恢复推送。

```powershell
python -m platformio run -d 03_firmware/minstm32_bringup_test -e minstm32_f103rc -t upload
```

**备用 STM32 · CH340。** 先退出占用串口的伴侣和命令行程序。断电，隔离外设及电池，拔下 C3 收发线，装回 P4 两颗跳帽，仅接 `USB_232`。完成后重启伴侣，恢复无线位置也须先断电。

```powershell
python -m platformio run -d 03_firmware/minstm32_bringup_test -e minstm32_serial -t upload --upload-port COM3
```

`stm32flash` 所需 `-i rts,dtr,-rts,-dtr:dtr,rts,-dtr` 已在配置内。CH340 连接时若黑屏，检查程序是否在 `ser.open()` 前先将 `dtr` 和 `rts` 均设为 `False`。本板 `DTR=False` 且 `RTS=True` 会保持复位。

**单独烧录 C3。** 断开底板供电及串口线，C3 单独接电脑 Type-C。若空片反复枚举，按住 BOOT、短按 RST、再松开 BOOT，核对下载口（历史 `303A:1001`）。手动下载后按 RST 启动，再断电恢复接线。

```powershell
python -m platformio run -d 03_firmware/esp32c3_wifi_bridge -e esp32c3_supermini -t upload --upload-port COM5
```

## 6. 联调与现场记录

[桌面伴侣](../../04_pc_companion/README.md)优先使用托盘入口。调试时退出占用同一连接的程序，每次只运行下面一条命令。`192.168.31.137:9527` 是历史局域网地址，使用时按当前网络核对。

```powershell
pythonw 04_pc_companion/launch_companion.pyw
python 04_pc_companion/run_desktop_app.py
python -u 04_pc_companion/pc_monitor.py --tcp 192.168.31.137:9527 -v
python -u 04_pc_companion/pc_monitor.py --port COM3 -v
python 04_pc_companion/read_rtc_diag.py --tcp 192.168.31.137:9527
```

- 日常实机记录为局域网明文 TCP。使用 mTLS 时按[无线桥说明](../esp32c3_wifi_bridge/README.md)同步桥端证书与伴侣设置。Wi-Fi 凭据、`bridge_config.h`、`bridge_certs.h` 和 `04_pc_companion/certs/` 保持本地私有。
- 配置与历史库位于 `%LOCALAPPDATA%\PocketSeasons\config.json` 和 `env_history.db`。先检查 `0x01 → 0x82` 握手，再查 `0x83/0x88`。补传异常时核对 `0x86` 的 RTC 校时状态、是否复位、缓存条数及 `0x0C/0x87` 确认过程。
- 空气页用 KEY0 或点按卡片切通道，点趋势区换 1H/8H，长按 KEY1 约 5 秒切调试模式。空闲调暗后用触摸或 WK_UP 唤醒。开发新的红外交互前先确认握持方向和键位映射。

## 7. 桌面监测与装机试验环境

| 场景 | 准备和记录 |
|---|---|
| 日常插电 | 同一桌面位置，避开呼气直吹，保持 SCD40 侧窗和 PM 进排风口畅通。记录室温、屏幕亮度、无线、风扇和充电状态。比较裸板、合壳、回充及满电稳定后的读数。无参考仪时只报告趋势 |
| 电脑离线 | 保持外电有效，先确认 RTC 已校时。关闭伴侣，观察本地趋势与采样。重连后核对缓存、按采样时刻入库的记录及真实缺口 |
| 拔线移动 | 仅在内置电池与保护方案完成后做。断开外电，排除其他供电路径。记录熄屏、PM 停扇、最低电压、复位原因及至少 30 分钟的 CO₂ 和温湿度采样时间序列。可由无线端观察，另做无电脑移动测试 |
| 复装及合壳 | 内部线束就位，实测宽 × 深 × 高各不超过 120 × 65 × 100 mm，计入脚垫与固定凸起，外接线和插头伸出另计。记录单个模块拆换过程，复装后完成至少 24 小时合壳插电回归 |

按 [PRD R01～R08](../../00_specs/PRD_桌面四季.md)验收，使用[整机手册第 8 节](../../桌面四季_STM32整机指导手册.md)的表格保存记录。
