# 桌面四季（Pocket Seasons）Windows PC 伴侣端（`04_pc_companion`）

遵循 [SSOT_机电软接口契约.md](file:///e:/TMP/下载/学习/PCB/00_specs/SSOT_机电软接口契约.md) 第 4 节二进制紧凑帧协议，配合 **正点原子 MiniSTM32 V3.5（FW v2.7.0+）** 运行：

- **页面 1（`0x05` / `0x07`）**：1 Hz 推送 CPU 占用/主频、内存总量与 Top5 进程、网卡上下行速率与系统时钟。
- **页面 2（`0x06` / `0x81`）**：同步 Windows 系统主音量/静音状态与 SMTC 正在播放媒体详情，并响应开发板 `KEY0`/`KEY1` 反向调节系统音量。
- **页面 4（`0x08`）**：定时推送实时天气、温湿度、风速与城市信息（由 `data_feeds.py` 拉取）。
- **页面 5（`0x09`）**：定时推送 6 标的全球金融行情与 10 点走势（由 `data_feeds.py` 拉取）。

> **防误复位提醒**：`pc_monitor.py` 在打开 CH340 串口前已固化 `DTR=False, RTS=False`，避免触发正点原子底板一键下载复位电路导致黑屏。烧录固件前请先停止 `pc_monitor.py` 释放 COM 口。

## 文件说明

- `launch_companion.pyw` / `run_desktop_app.py` / `desktop_app/`：**Windows 桌面伴侣 App（PySide6 + PyQtGraph + SQLite）**，支持 Win10 系统托盘常驻、开机自启、24 小时同图多纵轴/归一化趋势图（温度/湿度/CO₂，离线缺口不补零、悬停准星读数、CSV 导出），并完整集成 PC 推送与反向控音。
- `companion_engine.py`：可复用后台通信与推送引擎（Wi-Fi 无线桥 / 有线串口热切换、`0x81` 控音、`0x83` 环境遥测入库）。
- `env_store.py`：SQLite WAL 历史数据库（默认 `%LOCALAPPDATA%\PocketSeasons\env_history.db`），支持长区间降采样与离线缺口 `NaN` 断线。
- `app_config.py`：配置持久化与 Windows 注册表（`HKCU\...\Run`）开机自启管理。
- `pc_monitor.py`：命令行版伴侣程序（串口自动探测 / 局域网 TCP & mTLS 无线桥连接、断线重连、多页数据推送、反向控音）。
- `transport.py`：统一非阻塞字节流传输抽象（`SerialTransport` + `TcpTlsTransport`）。
- `gen_mtls_certs.py`：阶段 2 本地 mTLS 双向认证自签证书生成工具（同时生成 ESP32-C3 `bridge_certs.h`）。
- `data_feeds.py`：天气与金融行情网络数据源采集模块。
- `protocol.py`：二进制紧凑帧编解码与 CRC-16/CCITT-FALSE 校验（含 `0x83 CMD_ENV_TELEMETRY`）。
- `test_protocol.py` / `test_env_store.py` / `test_handshake.py` / `test_feeds.py` / `test_transport_loopback.py`：协议、SQLite 存储、握手、数据源与无线桥回环单元测试。
- `requirements.txt`：Python 依赖清单。

## 快速运行

```powershell
# 0. 启动 Windows 桌面伴侣 App（推荐日常：无黑框托盘常驻 + 24h 环境趋势图 + 自动推送 PC 数据）
& 'C:\Users\zachary\AppData\Local\Programs\Python\Python310\pythonw.exe' 'e:\TMP\下载\学习\PCB\04_pc_companion\launch_companion.pyw'

# 0b. 调试模式启动桌面伴侣 App（带控制台输出；加 --minimized 可直接进托盘）
& 'C:\Users\zachary\AppData\Local\Programs\Python\Python310\python.exe' 'e:\TMP\下载\学习\PCB\04_pc_companion\run_desktop_app.py'

# 1. 运行全部单元测试（含 0x83 环境协议、SQLite WAL 存储与 TCP/mTLS 回环测试）
& 'C:\Users\zachary\AppData\Local\Programs\Python\Python310\python.exe' -m unittest discover -s 'e:\TMP\下载\学习\PCB\04_pc_companion' -v

# 2. 有线模式：自动探测 COM 口或指定串口启动
& 'C:\Users\zachary\AppData\Local\Programs\Python\Python310\python.exe' -u 'e:\TMP\下载\学习\PCB\04_pc_companion\pc_monitor.py' -v
& 'C:\Users\zachary\AppData\Local\Programs\Python\Python310\python.exe' -u 'e:\TMP\下载\学习\PCB\04_pc_companion\pc_monitor.py' --port COM3 -v

# 3. 阶段 2 无线模式（明文 TCP 首次联调；失败绝不回退抢占下载串口）
& 'C:\Users\zachary\AppData\Local\Programs\Python\Python310\python.exe' -u 'e:\TMP\下载\学习\PCB\04_pc_companion\pc_monitor.py' --tcp 192.168.1.88:9527 -v

# 4. 阶段 2 无线模式（推荐日常：mTLS 双向证书认证）
& 'C:\Users\zachary\AppData\Local\Programs\Python\Python310\python.exe' -u 'e:\TMP\下载\学习\PCB\04_pc_companion\pc_monitor.py' --tcp 192.168.1.88:9527 --ca 'e:\TMP\下载\学习\PCB\04_pc_companion\certs\ca.crt' --cert 'e:\TMP\下载\学习\PCB\04_pc_companion\certs\pc_client.crt' --key 'e:\TMP\下载\学习\PCB\04_pc_companion\certs\pc_client.key' --tls-server-name pocket-seasons-bridge.local -v
```

## 安装依赖（如需在新环境配置）

```powershell
& 'C:\Users\zachary\AppData\Local\Programs\Python\Python310\python.exe' -m pip install -r 'e:\TMP\下载\学习\PCB\04_pc_companion\requirements.txt'
```

## 阶段 2 无线桥说明
- 已完成 `transport.py` 传输层抽离、`pc_monitor.py` `--tcp`/`--tls`/mTLS 接入、`gen_mtls_certs.py` 证书生成与 `test_transport_loopback.py` 回环验证；ESP32-C3 桥接固件位于 `03_firmware/esp32c3_wifi_bridge/`。后续按需接入 `0x83` 室内环境上报日志记录。
