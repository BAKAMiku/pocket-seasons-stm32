# Pocket Seasons · ESP32-C3 Wi-Fi 无线串口桥（阶段 2）

本工程为 MiniSTM32 V3.5 提供独立 2.4 GHz 局域网无线串口透传桥：

```text
Windows PC 伴侣 (pc_monitor.py --tcp/--tls)
   ⇄ 局域网 TCP / mTLS (9527)
   ⇄ ESP32-C3 (本固件)
   ⇄ 115200 8N1 (3.3 V 交叉 TX/RX + 共地)
   ⇄ MiniSTM32 USART1 (PA9/PA10，须先拔除 P4 CH340 跳帽)
```

## 1. 接线说明（与 SSOT §2.2 / §2.3 对齐）

1. **断电并拔除 MiniSTM32 的 `P4` 两颗 CH340 跳帽**（`TBD-03` 已测隔离通过），严禁 CH340 与 ESP32-C3 同时驱动 `PA10`。
2. 3.3 V 串口交叉连接：
   - ESP32-C3 `TX`（SuperMini 默认 `GPIO21`）→ MiniSTM32 `PA10 (USART1_RX)`
   - ESP32-C3 `RX`（SuperMini 默认 `GPIO20`）→ MiniSTM32 `PA9 (USART1_TX)`
   - `GND` ⇄ `GND`（独立 5 V / 3.3 V ≥ 500 mA 稳压供电，严禁与电脑 USB 5 V 并联）

## 2. 配置与证书生成

1. 复制 `include/bridge_config.example.h` 为 `include/bridge_config.h`（已加入 `.gitignore`），填入 2.4 GHz Wi-Fi SSID/密码。
2. 如启用双向认证 mTLS（推荐日常）：
   ```powershell
   python 04_pc_companion/gen_mtls_certs.py --out-dir 04_pc_companion/certs --bridge-ip 192.168.1.88
   Copy-Item 04_pc_companion/certs/bridge_certs.h 03_firmware/esp32c3_wifi_bridge/include/bridge_certs.h
   ```
   并将 `bridge_config.h` 中的 `BRIDGE_ENABLE_MTLS` 设为 `1`。

## 3. 编译烧录与 PC 伴侣启动

```powershell
# 编译烧录 ESP32-C3（SuperMini 默认环境）
Set-Location 03_firmware/esp32c3_wifi_bridge
pio run -e esp32c3_supermini -t upload

# PC 伴侣端（mTLS 双向认证）
python -u 04_pc_companion/pc_monitor.py --tcp 192.168.1.88:9527 --ca 04_pc_companion/certs/ca.crt --cert 04_pc_companion/certs/pc_client.crt --key 04_pc_companion/certs/pc_client.key --tls-server-name pocket-seasons-bridge.local -v

# PC 伴侣端（首次明文联调）
python -u 04_pc_companion/pc_monitor.py --tcp 192.168.1.88:9527 -v
```
