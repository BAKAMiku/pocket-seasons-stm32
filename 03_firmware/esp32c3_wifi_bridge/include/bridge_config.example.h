#pragma once

// 复制本文件为 include/bridge_config.h 后再填入你的 2.4 GHz Wi-Fi 凭据（bridge_config.h 已加入 .gitignore）

#define BRIDGE_WIFI_SSID       "YOUR_24G_WIFI_SSID"
#define BRIDGE_WIFI_PASSWORD   "YOUR_WIFI_PASSWORD"
#define BRIDGE_HOSTNAME        "pocket-seasons-bridge"
#define BRIDGE_TCP_PORT        9527

// 1 = 启用 mTLS 双向证书认证（推荐日常，需先运行 04_pc_companion/gen_mtls_certs.py 生成 include/bridge_certs.h）
// 0 = 仅局域网明文 TCP（便于首次硬件连线联调）
#define BRIDGE_ENABLE_MTLS     0

// 与 MiniSTM32 USART1 (PA9/PA10) 对接的串口参数（3.3 V 逻辑，TX/RX 交叉、共地）
#define BRIDGE_UART_BAUD       115200
#ifndef BRIDGE_UART_TX_PIN
#define BRIDGE_UART_TX_PIN     21
#endif
#ifndef BRIDGE_UART_RX_PIN
#define BRIDGE_UART_RX_PIN     20
#endif

// 下行分批节流：单次最多向 STM32 写入 128 B 后让出 4 ms，防止 603 B 切页突发撑爆接收环
#define BRIDGE_UART_CHUNK_MAX         128
#define BRIDGE_UART_PACE_MS           4

// 客户端无下行数据空闲超时（ms）：PC 伴侣默认 1 s 推一次数据、STM32 10 s 判离线；
// 若 15 s 无任何下行字节，主动关闭半开死连接，防止单客户端锁死阻止 PC 重连
#define BRIDGE_CLIENT_IDLE_TIMEOUT_MS 15000UL

// ===== 云端直传配置（方案 v1.3 · 阶段 0 / 阶段 B） =====
// 1 = 启用 ESP32-C3 旁路解析 0x83 + NTP 校时 + HTTPS 批量直传
// 0 = 仅保留局域网 TCP 桥接
#define CLOUD_SYNC_ENABLE             0
#define CLOUD_HOST                    "8.235.86.75"
#define CLOUD_PORT                    443
#define CLOUD_BATCH_PATH              "/api/v1/env/batch"
#define CLOUD_DEVICE_ID               "pocket-seasons-01"
#define CLOUD_INGEST_TOKEN            "YOUR_32BYTE_INGEST_TOKEN"

// 默认 60 s 批量上传（可配 30 s）；单批最多 30 条；队列阶梯可按阶段 0 实测选 360 / 720 / 1800
#define CLOUD_UPLOAD_INTERVAL_MS      60000UL
#define CLOUD_QUEUE_CAP               720

// 强制服务端根 CA 校验（严禁生产使用 setInsecure()）
// 将远端 /home/zachary/pocket-seasons-root-ca.crt 内容填入此宏（或 bridge_certs.h）
#define CLOUD_ROOT_CA_PEM \
"-----BEGIN CERTIFICATE-----\n" \
"REPLACE_WITH_POCKET_SEASONS_ROOT_CA_PEM\n" \
"-----END CERTIFICATE-----\n"
