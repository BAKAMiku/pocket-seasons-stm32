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
