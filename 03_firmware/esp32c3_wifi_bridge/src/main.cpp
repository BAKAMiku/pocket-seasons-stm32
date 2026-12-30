/**
 * 桌面四季（Pocket Seasons）阶段 2 · ESP32-C3 Wi-Fi 双向透明串口桥
 *
 * 设计红线（对齐《桌面四季_STM32整机指导手册》§05 & SSOT §4）：
 *   1. 一次只允许 1 台 PC 客户端连接（拒绝并发第二连接）。
 *   2. 纯透明双向转发（TCP/mTLS ⇄ UART1 115200 8N1），严禁替电脑伪造心跳 0x01。
 *   3. 下行分批写入 UART1（<= 128 B / 4 ms pacing），配合 STM32 512 B RX 环应对 603 B 突发。
 *   4. 支持 mTLS 双向认证（mbedTLS 服务端，校验客户端证书，拒绝未知对端）。
 */

#include <Arduino.h>
#include <HardwareSerial.h>
#include <WiFi.h>
#include <lwip/sockets.h>

#if __has_include("bridge_config.h")
#include "bridge_config.h"
#else
#include "bridge_config.example.h"
#endif

#ifndef BRIDGE_CLIENT_IDLE_TIMEOUT_MS
#define BRIDGE_CLIENT_IDLE_TIMEOUT_MS 15000UL
#endif

#if BRIDGE_ENABLE_MTLS
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/pk.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include "bridge_certs.h"
#endif

namespace {

HardwareSerial StmUart(1);
WiFiServer     g_server(BRIDGE_TCP_PORT);
WiFiClient     g_client;

uint32_t g_lastWifiAttemptMs = 0;
uint32_t g_lastUartChunkMs   = 0;
uint32_t g_lastClientRxMs    = 0;
uint32_t g_sessionRxBytes    = 0;
uint32_t g_sessionTxBytes    = 0;
uint32_t g_rejectedClients   = 0;

void configureClientSocket(int fd) {
    if (fd < 0) return;
    int one = 1;
    lwip_setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    lwip_setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
#ifdef TCP_KEEPIDLE
    int idle = 5;
    lwip_setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
#endif
#ifdef TCP_KEEPINTVL
    int intvl = 2;
    lwip_setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
#endif
#ifdef TCP_KEEPCNT
    int cnt = 3;
    lwip_setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
#endif
}

void connectWifiIfNeeded(uint32_t nowMs) {
    if (WiFi.status() == WL_CONNECTED) {
        return;
    }
    if (g_lastWifiAttemptMs != 0 && (uint32_t)(nowMs - g_lastWifiAttemptMs) < 15000UL) {
        return;
    }
    g_lastWifiAttemptMs = nowMs;
    Serial.printf("[WIFI] Connecting to %s ...\n", BRIDGE_WIFI_SSID);
    WiFi.mode(WIFI_STA);
    WiFi.setHostname(BRIDGE_HOSTNAME);
    WiFi.setSleep(false); // 禁用 Wi-Fi 调制解调器休眠以降低 0x81 控音抖动
    WiFi.begin(BRIDGE_WIFI_SSID, BRIDGE_WIFI_PASSWORD);
    // ESP32-C3 SuperMini 陶瓷天线经典硬件适配：默认 20dBm 易因射频反射/供电跌落导致关联失败，降至 8.5dBm
    WiFi.setTxPower(WIFI_POWER_8_5dBm);
}

void drainStmUartToDiscard() {
    while (StmUart.available() > 0) {
        (void)StmUart.read();
    }
}

void writeChunkToStmUart(const uint8_t* data, size_t len) {
    size_t off = 0;
    while (off < len) {
        size_t n = len - off;
        if (n > BRIDGE_UART_CHUNK_MAX) {
            n = BRIDGE_UART_CHUNK_MAX;
        }
        uint32_t now = millis();
        if (g_lastUartChunkMs != 0 && (uint32_t)(now - g_lastUartChunkMs) < BRIDGE_UART_PACE_MS) {
            delay(BRIDGE_UART_PACE_MS - (now - g_lastUartChunkMs));
        }
        StmUart.write(data + off, n);
        g_lastUartChunkMs = millis();
        off += n;
    }
}

#if BRIDGE_ENABLE_MTLS
// ===================== mTLS 双向认证服务端（mbedTLS） =====================
struct MtlsState {
    mbedtls_ssl_context      ssl;
    mbedtls_ssl_config       conf;
    mbedtls_x509_crt         srvCert;
    mbedtls_x509_crt         caCert;
    mbedtls_pk_context       pkey;
    mbedtls_entropy_context  entropy;
    mbedtls_ctr_drbg_context ctrDrbg;
    int                      listenFd = -1;
    int                      clientFd = -1;
    bool                     inited   = false;
    bool                     active   = false;
};

MtlsState g_mtls;

bool mtlsInit() {
    mbedtls_ssl_init(&g_mtls.ssl);
    mbedtls_ssl_config_init(&g_mtls.conf);
    mbedtls_x509_crt_init(&g_mtls.srvCert);
    mbedtls_x509_crt_init(&g_mtls.caCert);
    mbedtls_pk_init(&g_mtls.pkey);
    mbedtls_entropy_init(&g_mtls.entropy);
    mbedtls_ctr_drbg_init(&g_mtls.ctrDrbg);

    const char* pers = "ps_bridge_mtls";
    if (mbedtls_ctr_drbg_seed(&g_mtls.ctrDrbg, mbedtls_entropy_func, &g_mtls.entropy,
                              (const unsigned char*)pers, strlen(pers)) != 0) {
        Serial.println("[MTLS] ctr_drbg_seed failed");
        return false;
    }
    if (mbedtls_x509_crt_parse(&g_mtls.srvCert, (const unsigned char*)BRIDGE_SERVER_CERT_PEM,
                               sizeof(BRIDGE_SERVER_CERT_PEM)) != 0) {
        Serial.println("[MTLS] parse server cert failed");
        return false;
    }
    if (mbedtls_x509_crt_parse(&g_mtls.caCert, (const unsigned char*)BRIDGE_CA_CERT_PEM,
                               sizeof(BRIDGE_CA_CERT_PEM)) != 0) {
        Serial.println("[MTLS] parse CA cert failed");
        return false;
    }
    if (mbedtls_pk_parse_key(&g_mtls.pkey, (const unsigned char*)BRIDGE_SERVER_KEY_PEM,
                             sizeof(BRIDGE_SERVER_KEY_PEM), nullptr, 0) != 0) {
        Serial.println("[MTLS] parse server key failed");
        return false;
    }
    if (mbedtls_ssl_config_defaults(&g_mtls.conf, MBEDTLS_SSL_IS_SERVER,
                                    MBEDTLS_SSL_TRANSPORT_STREAM,
                                    MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
        Serial.println("[MTLS] config defaults failed");
        return false;
    }
    mbedtls_ssl_conf_rng(&g_mtls.conf, mbedtls_ctr_drbg_random, &g_mtls.ctrDrbg);
    mbedtls_ssl_conf_ca_chain(&g_mtls.conf, &g_mtls.caCert, nullptr);
    mbedtls_ssl_conf_authmode(&g_mtls.conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    if (mbedtls_ssl_conf_own_cert(&g_mtls.conf, &g_mtls.srvCert, &g_mtls.pkey) != 0) {
        Serial.println("[MTLS] conf_own_cert failed");
        return false;
    }
    if (mbedtls_ssl_setup(&g_mtls.ssl, &g_mtls.conf) != 0) {
        Serial.println("[MTLS] ssl_setup failed");
        return false;
    }

    g_mtls.listenFd = lwip_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (g_mtls.listenFd < 0) return false;
    int one = 1;
    lwip_setsockopt(g_mtls.listenFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port        = htons(BRIDGE_TCP_PORT);
    if (lwip_bind(g_mtls.listenFd, (sockaddr*)&addr, sizeof(addr)) != 0 ||
        lwip_listen(g_mtls.listenFd, 2) != 0) {
        Serial.println("[MTLS] bind/listen failed");
        return false;
    }
    int flags = lwip_fcntl(g_mtls.listenFd, F_GETFL, 0);
    lwip_fcntl(g_mtls.listenFd, F_SETFL, flags | O_NONBLOCK);
    g_mtls.inited = true;
    Serial.printf("[MTLS] Listening on port %d (mutual TLS required)\n", BRIDGE_TCP_PORT);
    return true;
}

void mtlsCloseClient(const char* reason = "disconnected") {
    if (g_mtls.active) {
        mbedtls_ssl_close_notify(&g_mtls.ssl);
    }
    if (g_mtls.clientFd >= 0) {
        lwip_close(g_mtls.clientFd);
        g_mtls.clientFd = -1;
    }
    g_mtls.active = false;
    mbedtls_ssl_session_reset(&g_mtls.ssl);
    Serial.printf("[MTLS] Client %s (rx=%luB tx=%luB rejected=%lu)\n",
                  reason, (unsigned long)g_sessionRxBytes, (unsigned long)g_sessionTxBytes,
                  (unsigned long)g_rejectedClients);
}

int mtlsBioSend(void* ctx, const unsigned char* buf, size_t len) {
    int fd = *(int*)ctx;
    int r  = lwip_send(fd, buf, len, 0);
    if (r < 0) {
        return (errno == EAGAIN || errno == EWOULDBLOCK) ? MBEDTLS_ERR_SSL_WANT_WRITE : MBEDTLS_ERR_NET_SEND_FAILED;
    }
    return r;
}

int mtlsBioRecv(void* ctx, unsigned char* buf, size_t len) {
    int fd = *(int*)ctx;
    int r  = lwip_recv(fd, buf, len, 0);
    if (r == 0) return MBEDTLS_ERR_NET_CONN_RESET;
    if (r < 0) {
        return (errno == EAGAIN || errno == EWOULDBLOCK) ? MBEDTLS_ERR_SSL_WANT_READ : MBEDTLS_ERR_NET_RECV_FAILED;
    }
    return r;
}

void mtlsPoll() {
    if (!g_mtls.inited) return;

    // 1. 接受新连接（仅单客户端）
    sockaddr_in cliAddr{};
    socklen_t cliLen = sizeof(cliAddr);
    int fd = lwip_accept(g_mtls.listenFd, (sockaddr*)&cliAddr, &cliLen);
    if (fd >= 0) {
        if (g_mtls.active) {
            // 已有活动 PC 连接，直接拒绝第二客户端
            g_rejectedClients++;
            lwip_close(fd);
        } else {
            configureClientSocket(fd);
            int flags = lwip_fcntl(fd, F_GETFL, 0);
            lwip_fcntl(fd, F_SETFL, flags | O_NONBLOCK);
            g_mtls.clientFd = fd;
            mbedtls_ssl_session_reset(&g_mtls.ssl);
            mbedtls_ssl_set_bio(&g_mtls.ssl, &g_mtls.clientFd, mtlsBioSend, mtlsBioRecv, nullptr);

            // 最多等待 3 秒完成 TLS 双向认证握手
            uint32_t t0 = millis();
            int ret = 0;
            while ((ret = mbedtls_ssl_handshake(&g_mtls.ssl)) != 0) {
                if (ret != MBEDTLS_ERR_SSL_WANT_READ && ret != MBEDTLS_ERR_SSL_WANT_WRITE) {
                    Serial.printf("[MTLS] Handshake rejected: -0x%04X\n", (unsigned)(-ret));
                    mtlsCloseClient("handshake_rejected");
                    break;
                }
                if ((uint32_t)(millis() - t0) > 3000UL) {
                    Serial.println("[MTLS] Handshake timeout");
                    mtlsCloseClient("handshake_timeout");
                    break;
                }
                delay(2);
            }
            if (ret == 0) {
                g_mtls.active    = true;
                g_lastClientRxMs = millis();
                g_sessionRxBytes = 0;
                g_sessionTxBytes = 0;
                drainStmUartToDiscard();
                Serial.println("[MTLS] Client authenticated & connected");
            }
        }
    }

    if (!g_mtls.active) {
        drainStmUartToDiscard();
        return;
    }

    // 1.5 半开死连接保护：超过空闲超时未收到 PC 下行字节则主动断开释放单客户端槽位
    if ((uint32_t)(millis() - g_lastClientRxMs) > BRIDGE_CLIENT_IDLE_TIMEOUT_MS) {
        mtlsCloseClient("idle_timeout");
        return;
    }

    // 2. 下行：mTLS -> STM32 UART1（分批节流）
    uint8_t buf[256];
    int n = mbedtls_ssl_read(&g_mtls.ssl, buf, sizeof(buf));
    if (n > 0) {
        g_lastClientRxMs = millis();
        g_sessionRxBytes += (uint32_t)n;
        writeChunkToStmUart(buf, (size_t)n);
    } else if (n != MBEDTLS_ERR_SSL_WANT_READ && n != MBEDTLS_ERR_SSL_WANT_WRITE) {
        mtlsCloseClient("closed");
        return;
    }

    // 3. 上行：STM32 UART1 -> mTLS（带 2 s 写超时防对端假死卡住主循环）
    int avail = StmUart.available();
    if (avail > 0) {
        size_t toRead  = (size_t)avail > sizeof(buf) ? sizeof(buf) : (size_t)avail;
        size_t got     = StmUart.readBytes(buf, toRead);
        size_t sent    = 0;
        uint32_t wStart = millis();
        while (sent < got) {
            int w = mbedtls_ssl_write(&g_mtls.ssl, buf + sent, got - sent);
            if (w > 0) {
                sent += (size_t)w;
                g_sessionTxBytes += (uint32_t)w;
                wStart = millis();
            } else if (w == MBEDTLS_ERR_SSL_WANT_WRITE || w == MBEDTLS_ERR_SSL_WANT_READ) {
                if ((uint32_t)(millis() - wStart) > 2000UL) {
                    mtlsCloseClient("write_timeout");
                    return;
                }
                delay(1);
            } else {
                mtlsCloseClient("write_error");
                return;
            }
        }
    }
}
#endif

} // namespace

void setup() {
    Serial.begin(115200);
    delay(200);
    Serial.println("\n=== Pocket Seasons ESP32-C3 Wi-Fi Serial Bridge (Stage 2) ===");

    WiFi.onEvent([](WiFiEvent_t event, WiFiEventInfo_t info) {
        if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
            Serial.printf("[WIFI] Disconnected, reason=%u\n", (unsigned)info.wifi_sta_disconnected.reason);
        } else if (event == ARDUINO_EVENT_WIFI_STA_GOT_IP) {
            Serial.printf("[WIFI] Got IP: %s (RSSI=%ddBm)\n",
                          WiFi.localIP().toString().c_str(), WiFi.RSSI());
        }
    });

    StmUart.setRxBufferSize(1024);
    StmUart.setTxBufferSize(1024);
    StmUart.begin(BRIDGE_UART_BAUD, SERIAL_8N1, BRIDGE_UART_RX_PIN, BRIDGE_UART_TX_PIN);

    connectWifiIfNeeded(millis());
}

void loop() {
    static bool     s_serverStarted = false;
    static uint32_t s_lastStatusMs  = 0;
    uint32_t now = millis();

    connectWifiIfNeeded(now);

    if ((uint32_t)(now - s_lastStatusMs) >= 5000UL) {
        s_lastStatusMs = now;
        if (WiFi.status() == WL_CONNECTED) {
            Serial.printf("[STAT] WiFi=OK IP=%s:%d RSSI=%ddBm\n",
                          WiFi.localIP().toString().c_str(), BRIDGE_TCP_PORT, WiFi.RSSI());
        } else {
            Serial.printf("[STAT] WiFi=CONNECTING status=%d ssid=%s\n",
                          (int)WiFi.status(), BRIDGE_WIFI_SSID);
        }
    }

    if (WiFi.status() == WL_CONNECTED && !s_serverStarted) {
        Serial.printf("[WIFI] Connected! IP=%s\n", WiFi.localIP().toString().c_str());
#if BRIDGE_ENABLE_MTLS
        s_serverStarted = mtlsInit();
#else
        g_server.begin();
        g_server.setNoDelay(true);
        s_serverStarted = true;
        Serial.printf("[TCP]  Listening on %s:%d (plaintext debug mode)\n",
                      WiFi.localIP().toString().c_str(), BRIDGE_TCP_PORT);
#endif
    }

    if (!s_serverStarted) {
        drainStmUartToDiscard();
        delay(20);
        return;
    }

    // Wi-Fi 掉线时立即清理活动客户端，避免残留半开连接
    if (WiFi.status() != WL_CONNECTED) {
#if BRIDGE_ENABLE_MTLS
        if (g_mtls.active) {
            mtlsCloseClient("wifi_lost");
        }
#else
        if (g_client) {
            g_client.stop();
            Serial.printf("[TCP]  Client closed (wifi_lost, rx=%luB tx=%luB)\n",
                          (unsigned long)g_sessionRxBytes, (unsigned long)g_sessionTxBytes);
        }
#endif
        drainStmUartToDiscard();
        delay(20);
        return;
    }

#if BRIDGE_ENABLE_MTLS
    mtlsPoll();
#else
    // 单客户端控制：若已有连接则拒绝新连接
    if (g_server.hasClient()) {
        WiFiClient incoming = g_server.accept();
        if (g_client && g_client.connected()) {
            g_rejectedClients++;
            incoming.stop();
        } else {
            g_client = incoming;
            g_client.setNoDelay(true);
            configureClientSocket(g_client.fd());
            g_lastClientRxMs = now;
            g_sessionRxBytes = 0;
            g_sessionTxBytes = 0;
            drainStmUartToDiscard();
            Serial.printf("[TCP]  Client connected from %s\n", g_client.remoteIP().toString().c_str());
        }
    }

    if (!g_client || !g_client.connected()) {
        if (g_client) {
            g_client.stop();
            Serial.printf("[TCP]  Client disconnected (rx=%luB tx=%luB rejected=%lu)\n",
                          (unsigned long)g_sessionRxBytes, (unsigned long)g_sessionTxBytes,
                          (unsigned long)g_rejectedClients);
        }
        drainStmUartToDiscard();
        delay(5);
        return;
    }

    // 半开死连接保护：超过空闲超时未收到 PC 下行字节则主动断开释放单客户端槽位
    if ((uint32_t)(now - g_lastClientRxMs) > BRIDGE_CLIENT_IDLE_TIMEOUT_MS) {
        g_client.stop();
        Serial.printf("[TCP]  Client idle_timeout (rx=%luB tx=%luB)\n",
                      (unsigned long)g_sessionRxBytes, (unsigned long)g_sessionTxBytes);
        drainStmUartToDiscard();
        return;
    }

    // 下行：TCP -> STM32 UART1（分批防 603 B 突发溢出）
    uint8_t buf[256];
    int netAvail = g_client.available();
    if (netAvail > 0) {
        size_t toRead = (size_t)netAvail > sizeof(buf) ? sizeof(buf) : (size_t)netAvail;
        size_t got    = g_client.read(buf, toRead);
        if (got > 0) {
            g_lastClientRxMs = now;
            g_sessionRxBytes += (uint32_t)got;
            writeChunkToStmUart(buf, got);
        }
    }

    // 上行：STM32 UART1 -> TCP（严禁伪造心跳，原样转发 0x82 / 0x81 / 0x84 / 0x85）
    int uartAvail = StmUart.available();
    if (uartAvail > 0) {
        size_t toRead = (size_t)uartAvail > sizeof(buf) ? sizeof(buf) : (size_t)uartAvail;
        size_t got    = StmUart.readBytes(buf, toRead);
        if (got > 0) {
            size_t written = g_client.write(buf, got);
            g_sessionTxBytes += (uint32_t)written;
            if (written == 0) {
                g_client.stop();
                Serial.println("[TCP]  Client write_error, closed");
            }
        }
    }
#endif
}
