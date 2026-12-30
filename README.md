# 桌面四季（Pocket Seasons）— MiniSTM32 V3.5 整机项目总览

> **文档用途**：本项目根目录总入口，面向个人开发与新接手 AI Agent 的快速上下文文档。  
> **最后同步时间**：`2026-12-30`  
> **当前技术路线**：**全面转向正点原子 MiniSTM32 V3.5 开发板整机方案**（原 ESP32-S3 定制画板方案已废弃，历史资料统一归档于 `_archive_esp32_pcb/`）。  
> **核心执行手册**：[桌面四季_STM32整机指导手册.md](file:///e:/TMP/下载/学习/PCB/桌面四季_STM32整机指导手册.md)（[可打印 PDF](file:///e:/TMP/下载/学习/PCB/output/pdf/桌面四季_STM32整机指导手册.pdf)）

---

## 1. 给 AI / 协作者的接手协议

1. **权威文档优先级（冲突时按此顺序裁决）**：
   1. [桌面四季_STM32整机指导手册.md](file:///e:/TMP/下载/学习/PCB/桌面四季_STM32整机指导手册.md)（整机四阶段推进路线、硬件选型、接线红线与验收清单）
   2. [00_specs/SSOT_机电软接口契约.md](file:///e:/TMP/下载/学习/PCB/00_specs/SSOT_机电软接口契约.md)（MiniSTM32 V3.5 引脚契约、供电约束、协议帧与结构基准）
   3. [00_specs/PRD_桌面四季.md](file:///e:/TMP/下载/学习/PCB/00_specs/PRD_桌面四季.md)（整机产品场景、功能矩阵与验收标准）
   4. [03_firmware/minstm32_bringup_test/STM32_ENV_STATUS.md](file:///e:/TMP/下载/学习/PCB/03_firmware/minstm32_bringup_test/STM32_ENV_STATUS.md)（本机编译/烧录环境与踩坑快照）
2. **源码与实物优先原则**：涉及引脚归属（特别是 P4 跳帽与 P5 EEPROM 共线）和板卡版本，以 **V3.5 实物万用表实测** 与 **实机 `0x82` 版本回报**为准，不可仅凭 V3.3 原理图或旧文档推断。
3. **忽略历史归档目录**：`_archive_esp32_pcb/` 仅存放已废弃的 ESP32-S3 定制 PCB、SPI 屏与 EC11 旧资料，不参与当前开发。
4. **开发游戏 / 遥控器交互前的必确认规范**：**凡是开发支持红外遥控器操作的游戏或交互页面，动工前必须先向用户确认遥控器的握持朝向（竖直拿取还是横置，如左旋 90° 横握）及方向/动作键位映射，严禁自行假设。**
5. **固件修改后自动烧录闭环铁律**：**每次修改固件代码并编译通过后，必须直接自动执行烧录闭环，无需逐次询问确认：**
   - **当前常驻模式（Wi-Fi + ST-Link）**：直接执行 `pio run -e minstm32_f103rc -t upload`（经 20-Pin SWD 烧录，全程无需停掉无线 `pc_monitor.py` 或拔插 `P4` 跳帽，复位后无线伴侣会自动触发 `DEV_INFO` 全页补推）；
   - **纯串口维护模式（`P4` 插回 CH340 跳帽时）**：停掉 `pc_monitor.py` → `pio run -e minstm32_serial -t upload --upload-port COM3` → 重启 `pc_monitor.py`。

---

## 2. 项目定位与当前基线

**桌面四季（Pocket Seasons）** 是基于现有 **正点原子 MiniSTM32 V3.5（STM32F103RCT6）+ 2.8" 320×240 ILI9341 电阻触摸屏** 构建的独立桌面智能摆件，按三大使用场景设计：

- **插电 · 电脑在线**：保留五页桌面功能（PC 系统监控、媒体控制、赛博鱼缸、复古时钟与天气、全球行情）并新增第 6 页室内空气监测；阶段 2 后通过 Wi-Fi 无线串口桥替代 USB 数据线，按键仍可反向控音。
- **插电 · 电脑离线**：本地空气页与鱼缸持续工作，电脑数据自动标记离线，CO₂ / 温湿度 / PM 照常采样更新。
- **拔线移动**：内置电池与电源路径管理保障切换不断电不重启；熄屏休眠并暂停 PM 风扇，CO₂ 与温湿度继续更新，点亮即可查看。

### 当前源码实况（`fix/gpt-review-opt`，基线自 `main` `f28a663`）
- **固件工程**：`03_firmware/minstm32_bringup_test/`（PlatformIO + `framework-arduinoststm32`），协议 `0x82` 回报 **`FW v2.9.3`**（唯一定位镜像仍须核对 Git 提交 SHA 与构建 `.bin` SHA256，不可仅凭旧版 `0x82` 推断是否含 1H/8H 趋势）。已实现 **8 页 UI**（P1 赛博鱼缸 / P2 PC 系统监控 / P3 媒体控制 / P4 时钟天气 / P5 行情 `1D/1Y` / P6 室内空气监测 `PAGE_ENV=5`，含 `1H 60×1m` 与 `8H 96×5m` 纯 SRAM 趋势图与跨失效期断线 / P7 红外遥控测试 `PAGE_IR=6`，点击进入**坦克大战** / P8 俄罗斯方块 `PAGE_TETRIS=7`，`PAGE_COUNT=8`）、板载 NEC 红外遥控（`PA1 / TIM5_CH2` 32 位时间戳）、`CMD_GET_DIAG`/`CMD_IR_DIAG`/`CMD_IR_PULSES` 调试接口、底部 16 px MCU 资源条与 `SERIAL_RX_BUFFER_SIZE=512`。
- **实测静态资源**（`minstm32_serial`，`2026-12-30` 编译实测）：Flash **`98,032 B` / 262,144 B**（`37.4%`），静态 RAM **`16,620 B` / 49,152 B**（`33.8%`，剩余 `32,532 B` 供栈与堆；历史 `29,444 B` 为早期未优化基线）。
- **主机端回归测试**：`test_env_core_replay` 12/12、`test_scd40_driver_replay` 3/3、`test_session_protocol_replay` 5/5、`test_ir_nec_replay` 6/6、`test_tetris_core` 4/4、`04_pc_companion` unittest 10/10。
- **PC 伴侣端**：`04_pc_companion/pc_monitor.py`（配合 `data_feeds.py`、`protocol.py`、`read_ir_diag.py`），严格 `0x82` 握手门禁、`DTR=False & RTS=False` 防误复位、1 Hz 系统指标、变化推送媒体与音量、城市地理编码/显式坐标天气与逐标的行情过期判定、响应 `0x81` 控音。
- **Git / GitHub 版本管理**：`origin` → `git@github.com:BAKAMiku/pocket-seasons-stm32.git`；主分支 `main`（`f28a663`），当前评审修复分支 `fix/gpt-review-opt`；里程碑标签 **`v2.9.1`** / **`v2.9.2`**。

---

## 3. 工作区目录结构

```text
e:\TMP\下载\学习\PCB\
├── README.md                                  # [本文件] 项目总览与 AI 快速接手入口
├── 桌面四季_STM32整机指导手册.md                 # 核心整机指导手册（含 4 阶段路线与验收清单）
├── output/pdf/桌面四季_STM32整机指导手册.pdf     # 可打印 PDF（第 9 页附 1:1 试摆纸样）
├── 00_specs/                                  # [核心规范与芯片资料区]
│   ├── PRD_桌面四季.md                         # 产品需求文档（MiniSTM32 V3.5 整机版 v2.0）
│   ├── SSOT_机电软接口契约.md                   # 机电软接口契约（MiniSTM32 V3.5 整机版 v2.0）
│   ├── 录音与SD存储扩展方案_v1.0_外部评审版.md    # [仅本机未纳入 Git 附件] 录音+板载SD探索草案（内部实现待定）
│   ├── 录音与SD存储扩展方案_v1.0_工程与架构评审意见.md # [仅本机未纳入 Git 附件] 外部工程与架构评审意见
│   └── minstm32_refs/                         # 正点原子 MiniSTM32 原理图、尺寸图、芯片手册与排障
├── 02_mechanical/                             # [仅本机未纳入 Git 附件 · 草稿 v1.1] 主模型为 fusion_enclosure_v1/*.step，缺失时不得假定已检查
│   ├── fusion_enclosure_v1/                   # [主模型] Fusion STEP/STL 与 release_manifest.json（待卡尺复核）
│   ├── pocket_seasons_3d_draft.html           # 浏览器交互式 3D 预览（已对齐 Fusion v1.1 坐标）
│   └── pocket_seasons_draft.scad              # OpenSCAD 参数化外壳草稿（已对齐 Fusion v1.1 坐标）
├── 03_firmware/
│   └── minstm32_bringup_test/                 # [现役固件] PlatformIO 工程 (FW v2.9.3, 8 页 UI)
│       ├── platformio.ini                     # CH340 一键串口烧录 + ST-Link 备用配置
│       ├── STM32_ENV_STATUS.md                # 本机工具链、烧录命令与已踩坑记录
│       ├── src/                               # 源码（8 页 UI、LCD/触摸/SCD40/IR 驱动、二进制协议）
│       ├── test_host/                         # PC 端 C++17 离线回放与单元测试
│       └── *.md                               # 环境监测扩展方案、独立审查报告与架构评审
├── 04_pc_companion/                           # [现役伴侣端] Windows 监控/媒体/天气/行情推送端
│   ├── pc_monitor.py                          # 主力伴侣程序（0x82 握手门禁 + 串口推送 + 反向控音）
│   ├── data_feeds.py                          # 天气（地理编码/坐标一致性+过期）与全球金融行情采集
│   ├── protocol.py                            # 二进制紧凑帧协议编解码（对齐 SSOT）
│   ├── test_protocol.py                       # 协议单元测试
│   ├── test_handshake.py                      # 握手门禁与端口探测单元测试
│   ├── test_feeds.py                          # 城市坐标与数据过期单元测试
│   ├── requirements.txt                       # Python 依赖清单
│   └── README.md                              # 运行与联调说明
├── output/review/                             # [仅本机未纳入 Git 附件] 评审交接文档与离线证据包
└── _archive_esp32_pcb/                        # [已废弃归档] 原 ESP32-S3 画板方案、EDA/Gerber/旧屏资料
```

---

## 4. 四阶段推进路线（按顺序投入与验证）

| 阶段 | 目标 | 当前状态 | 关键出口标准 |
| :---: | :--- | :---: | :--- |
| **基线** | 现有固件 + PC 有线伴侣 | ✅ 已实机验证 | 实机 `0x82` 确认 `FW v2.9.0` (`320×240`)，8 页 UI + GitHub 仓库已同步；ZT102A 已测供电 `5V=5.2V`、`3V3=3.25V` 与 `P4` 拔帽隔离通过；裸板电流待 USB 功率计/外接供电补测 |
| **阶段 1** | **CO₂ + 温湿度（SCD40）** | ✅ 已实机验证 | 已完成 `env_core`、P5 软 I²C、SCD40 驱动、`PAGE_ENV=5` 与 7/7 PC 回放测试；ZT102A 核验通过且紫色无 LDO SCD40 已焊针接线、上电实测正常 |
| **阶段 2** | **Wi-Fi 无线串口桥（ESP32-C3）** | ✅ 已实机验证（明文 TCP；mTLS 随时可切） | 已完成 ESP32-C3 SuperMini（`21=TX/20=RX`，`WIFI_POWER_8_5dBm`，`dio` 模式，TCP Keepalive + 15s 空闲清理）与 `pc_monitor.py --tcp` / `transport.py` / `gen_mtls_certs.py`（13/13 单测）；实机已跑通 `192.168.31.137:9527` 无线握手、多页实时推送、无线反向控音与 **ST-Link 不断 Wi-Fi 一键烧录无缝恢复** |
| **阶段 3** | **PM2.5/PM10（PMS5003）** | ⬜ 待开始 | 接 USART2 只收（PA3）+ SET 控休眠（PA4）；分隔风道，风扇停启与 30 s 预热提示正常 |
| **阶段 4** | **内置电池电源路径 + 3D 打印外壳** | 🟡 草稿 v1.1（外壳预留就绪） | 已完成 `v1.1` 3D 外壳草稿（按外部评审修正 SCD40 净空、PM 进排风隔板，并提前预留机顶 SD 导向槽+盲盖与右上空心麦位；录音/SD 内部硬件待定）；待实物卡尺复核、电池定容与三轮试装 |

---

## 5. 常用构建与联调命令

```powershell
# 1. 编译固件（默认方案 A：CH340 单线一键串口烧录环境）
Set-Location -LiteralPath 'e:\TMP\下载\学习\PCB\03_firmware\minstm32_bringup_test'; & 'C:\Users\zachary\AppData\Local\Programs\Python\Python310\Scripts\pio.exe' run

# 2. ST-Link V2 一键烧录（推荐日常：Wi-Fi 常驻不断线，无需停无线 pc_monitor.py）
Set-Location -LiteralPath 'e:\TMP\下载\学习\PCB\03_firmware\minstm32_bringup_test'; & 'C:\Users\zachary\AppData\Local\Programs\Python\Python310\Scripts\pio.exe' run -e minstm32_f103rc -t upload

# 2b. 串口一键烧录（仅在拔掉 ESP32 并插回 P4 跳帽时使用；烧录前先停止 pc_monitor.py）
Set-Location -LiteralPath 'e:\TMP\下载\学习\PCB\03_firmware\minstm32_bringup_test'; & 'C:\Users\zachary\AppData\Local\Programs\Python\Python310\Scripts\pio.exe' run -e minstm32_serial -t upload --upload-port COM3

# 3. 运行 PC 伴侣协议与无线桥回环单元测试（13/13）
& 'C:\Users\zachary\AppData\Local\Programs\Python\Python310\python.exe' -m unittest discover -s 'e:\TMP\下载\学习\PCB\04_pc_companion' -v

# 4. 启动 Windows 伴侣端（无线 Wi-Fi 桥模式）
& 'C:\Users\zachary\AppData\Local\Programs\Python\Python310\python.exe' -u 'e:\TMP\下载\学习\PCB\04_pc_companion\pc_monitor.py' --tcp 192.168.31.137:9527 -v
```
