# 桌面四季（Pocket Seasons）Windows PC 伴侣端（`04_pc_companion`）

遵循 [SSOT_机电软接口契约.md](../00_specs/SSOT_机电软接口契约.md) 第 4 节二进制紧凑帧协议与 [离线环境数据缓存与断联补传方案_v1.0.md](../00_specs/离线环境数据缓存与断联补传方案_v1.0.md) §7（R01–R10），配合 **正点原子 MiniSTM32 V3.5（FW v2.9.6 基线）** 运行。

## 页面与协议映射（对齐现役固件 8 页 UI）

| 设备页面 | 方向与命令 | 说明 |
| :--- | :--- | :--- |
| **P1 赛博鱼缸** | 本地渲染 | 离线可独立运行，不依赖 PC 推送 |
| **P2 PC 系统监控** | PC → MCU `0x05` / `0x07` | 可配置周期推送 CPU/内存/网速/时钟；`0x07` Top5 进程由 `sys_slow_collector.py` 后台隔离采集并错峰推送 |
| **P3 媒体控音** | 双向 `0x06` / `0x81` | 同步 Windows 主音量、静音与 SMTC 媒体详情；响应开发板 `KEY0`/`KEY1` 反向调音 |
| **P4 时钟天气** | PC → MCU `0x08` | 定时推送天气与校时信息（STM32 具 LSE 硬件 RTC 离线走时） |
| **P5 全球行情** | PC → MCU `0x09` / `0x0A` | 定时推送 6 标的日内 (`0x09`) 与年线 (`0x0A`) 行情 |
| **P6 室内空气** | MCU → PC `0x83` / `0x0C`↔`0x87` / `0x88` | 每 5 s 上报环境遥测 (`0x83`, 12 B) 与单片机状态 (`0x88`, 16 B)；FW ≥ 2.9.6 重连自动停等补传（先 HOT 180×5 s 后 COLD 600×60 s，SQLite WAL 事务提交后 ACK） |

> **兼容与维护边界**：
> - **防误复位**：打开 CH340 串口前已固化 `DTR=False, RTS=False`；无线桥失败绝不自动回退抢占串口。
> - **旧固件兼容**：`0x01 → 合法 0x82` 握手门禁始终生效；FW `< 2.9.6` 自动跳过 `0x0C/0x87` 补传，并在状态卡中标注不支持 `0x88`，不影响实时推送与 `0x81` 控音。
> - **补传说明**：热环（180×5 s）与冷环（600×60 s）存在时间重叠，不可相加承诺离线时长；设备断电/硬件复位会清空纯 SRAM 环。

## 入口与模块说明

- **GUI 主力入口**：`launch_companion.pyw`（Windows 无黑框托盘启动器）与 `run_desktop_app.py`（带控制台调试启动，支持 `--minimized`），实际驱动 `desktop_app/app.py`。
- **CLI 调试入口**：`pc_monitor.py`（纯终端调试备用，支持 `--port` / `--tcp` / `--ca` / `--cert` / `--key` / `--tls-server-name`）。
- **核心模块**：
  - `companion_engine.py`：后台通信引擎与独立有界异步写线程（`StorageWriteWorker`），数据库写入失败时不中断推送、控音与实时显示。
  - `backfill_client.py`：非阻塞停等补传状态机（支持异步提交确认、设备复位废弃旧会话与跨重连递增会话号）。
  - `env_store.py`：SQLite WAL 双表存储（`env_samples` + `env_buckets`），支持等权分钟归一化、独立只读连接快照查询与原子分块 CSV 导出。
  - `desktop_app/`：`app.py`（单实例锁与托盘）、`main_window.py`（响应式主窗与脱敏诊断详情）、`env_chart.py`（三轴/归一化趋势图与缺口感知悬停）、`display_state.py`（实时/历史/15 s 过期共享状态模型）、`history_jobs.py`（后台只读查询与导出调度）、`settings_dialog.py`（串口手填保护、明文 TCP/TLS/mTLS 配置校验与开机自启回读）。
  - `app_config.py` / `transport.py` / `protocol.py` / `data_feeds.py` / `sys_slow_collector.py` / `gen_mtls_certs.py`：配置原子保存、传输层、二进制协议、网络数据源、慢采集隔离与 mTLS 证书工具。

## 快速运行与测试（从仓库根目录执行）

```powershell
# 1. 启动 Windows 桌面伴侣 App（主力，无黑框托盘常驻）
pythonw 04_pc_companion/launch_companion.pyw

# 1b. 调试模式启动桌面伴侣 App（带控制台输出；加 --minimized 直接进托盘）
python 04_pc_companion/run_desktop_app.py

# 2. 运行全部单元测试（2027-01-02 基准 50 项，以实际 discover 发现结果为准）
python -B -m unittest discover -s 04_pc_companion -v

# 3. CLI 调试模式（有线串口 / 明文 TCP / mTLS 无线桥）
python -u 04_pc_companion/pc_monitor.py -v
python -u 04_pc_companion/pc_monitor.py --port COM3 -v
python -u 04_pc_companion/pc_monitor.py --tcp 192.168.31.137:9527 -v
python -u 04_pc_companion/pc_monitor.py --tcp 192.168.31.137:9527 --ca 04_pc_companion/certs/ca.crt --cert 04_pc_companion/certs/pc_client.crt --key 04_pc_companion/certs/pc_client.key --tls-server-name pocket-seasons-bridge.local -v

# 4. 安装依赖
python -m pip install -r 04_pc_companion/requirements.txt
```

## 阶段 2 无线桥说明

- `transport.py`、`pc_monitor.py`、`desktop_app/settings_dialog.py` 与 `gen_mtls_certs.py` 已支持明文 TCP、TLS 单向认证与 mTLS 双向认证，ESP32-C3 桥接固件位于 `03_firmware/esp32c3_wifi_bridge/`。`0x83` 环境遥测、`0x88` 单片机状态与 `0x0C/0x87` 断联补传均已上线并纳入单元测试覆盖。
