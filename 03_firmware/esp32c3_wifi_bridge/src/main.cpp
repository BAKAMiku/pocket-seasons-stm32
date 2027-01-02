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
#include <HTTPClient.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <lwip/sockets.h>
#include <time.h>

#if __has_include("bridge_config.h")
#include "bridge_config.h"
#else
#include "bridge_config.example.h"
#endif

#include "cloud_uplink.h"

#ifndef BRIDGE_CLIENT_IDLE_TIMEOUT_MS
#define BRIDGE_CLIENT_IDLE_TIMEOUT_MS 15000UL
#endif

#ifndef CLOUD_SYNC_ENABLE
#define CLOUD_SYNC_ENABLE 0
#endif
#ifndef CLOUD_QUEUE_CAP
#define CLOUD_QUEUE_CAP 720
#endif
#ifndef CLOUD_UPLOAD_INTERVAL_MS
#define CLOUD_UPLOAD_INTERVAL_MS 60000UL
#endif
#ifndef CLOUD_HOST
#define CLOUD_HOST "8.235.86.75"
#endif
#ifndef CLOUD_PORT
#define CLOUD_PORT 443
#endif
#ifndef CLOUD_BATCH_PATH
#define CLOUD_BATCH_PATH "/api/v1/env/batch"
#endif
#ifndef CLOUD_DEVICE_ID
#define CLOUD_DEVICE_ID "pocket-seasons-01"
#endif
#ifndef CLOUD_INGEST_TOKEN
#define CLOUD_INGEST_TOKEN ""
#endif
#ifndef CLOUD_ROOT_CA_PEM
#define CLOUD_ROOT_CA_PEM ""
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
uint8_t  g_bridgeStatusSeq   = 0;
bool     g_lastSentWifiOk    = false;
bool     g_bridgeStatusSent  = false;
uint32_t g_lastBridgeTxMs    = 0;

// 动态 Wi-Fi 凭据（NVS 持久化，预留 STM32 触屏配网 CMD_WIFI_CONFIG 0x89）
Preferences g_prefs;
char        g_wifiSsid[33]  = {0};
char        g_wifiPass[65]  = {0};
bool        g_usingNvsCreds = false;

constexpr uint8_t  PS_SOF0              = 0xAA;
constexpr uint8_t  PS_SOF1              = 0x55;
constexpr uint8_t  PS_PROTO_VER         = 0x01;
constexpr uint8_t  PS_CMD_BRIDGE_STATUS = 0x0D;
constexpr uint8_t  PS_CMD_WIFI_CONFIG   = 0x89;
constexpr uint8_t  WIFI_CFG_SET_CONNECT = 0;
constexpr uint8_t  WIFI_CFG_CLEAR_DEF   = 1;
constexpr uint8_t  WIFI_CFG_RECONNECT   = 2;
constexpr uint32_t BRIDGE_STATUS_MS     = 2000UL;
constexpr uint32_t BRIDGE_QUIET_GAP_MS  = 120UL;

uint16_t psCrc16CcittFalse(const uint8_t* data, size_t len) {
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint16_t)data[i] << 8;
        for (uint8_t b = 0; b < 8; b++) {
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

void loadWifiCredentials() {
    g_prefs.begin("ps_wifi", true);
    String savedSsid = g_prefs.getString("ssid", "");
    String savedPass = g_prefs.getString("pass", "");
    g_prefs.end();

    if (savedSsid.length() > 0 && savedSsid.length() <= 32 && savedPass.length() <= 64) {
        strncpy(g_wifiSsid, savedSsid.c_str(), sizeof(g_wifiSsid) - 1);
        g_wifiSsid[sizeof(g_wifiSsid) - 1] = '\0';
        strncpy(g_wifiPass, savedPass.c_str(), sizeof(g_wifiPass) - 1);
        g_wifiPass[sizeof(g_wifiPass) - 1] = '\0';
        g_usingNvsCreds = true;
        Serial.printf("[WIFI] Loaded NVS credentials for SSID=%s\n", g_wifiSsid);
    } else {
        strncpy(g_wifiSsid, BRIDGE_WIFI_SSID, sizeof(g_wifiSsid) - 1);
        g_wifiSsid[sizeof(g_wifiSsid) - 1] = '\0';
        strncpy(g_wifiPass, BRIDGE_WIFI_PASSWORD, sizeof(g_wifiPass) - 1);
        g_wifiPass[sizeof(g_wifiPass) - 1] = '\0';
        g_usingNvsCreds = false;
        Serial.printf("[WIFI] Using compile-time SSID=%s\n", g_wifiSsid);
    }
}

void saveWifiCredentialsToNvs(const char* ssid, const char* pass) {
    g_prefs.begin("ps_wifi", false);
    g_prefs.putString("ssid", ssid);
    g_prefs.putString("pass", pass);
    g_prefs.end();
}

void clearWifiCredentialsInNvs() {
    g_prefs.begin("ps_wifi", false);
    g_prefs.remove("ssid");
    g_prefs.remove("pass");
    g_prefs.end();
}

void triggerWifiReconnect(uint32_t nowMs) {
    WiFi.disconnect(false, false);
    g_lastWifiAttemptMs = 0; // 允许立即重连
    g_bridgeStatusSent  = false; // 触发立即向 STM32 上报状态变化
    (void)nowMs;
}

void applyWifiConfigPayload(const uint8_t* payload, uint16_t len, uint32_t nowMs) {
    if (len < 4 || payload[0] != 1u) return;
    uint8_t op      = payload[1];
    uint8_t ssidLen = payload[2];
    uint8_t passLen = payload[3];

    if (op == WIFI_CFG_SET_CONNECT) {
        if (ssidLen == 0 || ssidLen > 32 || passLen > 64) return;
        if ((uint16_t)(4u + ssidLen + passLen) != len) return;
        memcpy(g_wifiSsid, &payload[4], ssidLen);
        g_wifiSsid[ssidLen] = '\0';
        if (passLen > 0) {
            memcpy(g_wifiPass, &payload[4 + ssidLen], passLen);
        }
        g_wifiPass[passLen] = '\0';
        g_usingNvsCreds = true;
        saveWifiCredentialsToNvs(g_wifiSsid, g_wifiPass);
        Serial.printf("[WIFI] Updated SSID via STM32 CMD_WIFI_CONFIG: %s (passLen=%u)\n",
                      g_wifiSsid, (unsigned)passLen);
        triggerWifiReconnect(nowMs);
    } else if (op == WIFI_CFG_CLEAR_DEF) {
        clearWifiCredentialsInNvs();
        loadWifiCredentials();
        Serial.println("[WIFI] Cleared NVS credentials, reverted to default");
        triggerWifiReconnect(nowMs);
    } else if (op == WIFI_CFG_RECONNECT) {
        Serial.println("[WIFI] Reconnect requested via STM32");
        triggerWifiReconnect(nowMs);
    }
}

// 轻量级 STM32->C3 上行帧过滤器：
// 仅拦截 CMD_WIFI_CONFIG (0x89) 在 C3 本地消费（绝不向 TCP 泄露 Wi-Fi 密码），
// 其余所有字节/帧（0x81..0x88）原样透传给 PC。
struct StmUplinkFilter {
    enum State : uint8_t { IDLE, GOT_AA, GOT_55, GOT_VER, CFG_HDR, CFG_PAY, CFG_CRC0, CFG_CRC1 };
    State    st       = IDLE;
    uint8_t  hdr[5]   = {0}; // VER, CMD, SEQ, LEN_LO, LEN_HI
    uint8_t  hdrIdx   = 0;
    uint16_t payLen   = 0;
    uint16_t payIdx   = 0;
    uint8_t  pay[112] = {0};
    uint8_t  crcLo    = 0;

    // 喂入 1 字节；若产生了应转发给 TCP 的字节，写入 outBuf 并累加 outLen
    void feed(uint8_t b, uint8_t* outBuf, size_t outCap, size_t& outLen, uint32_t nowMs) {
        auto emit = [&](uint8_t v) {
            if (outBuf && outLen < outCap) outBuf[outLen++] = v;
        };
        switch (st) {
            case IDLE:
                if (b == PS_SOF0) st = GOT_AA;
                else emit(b);
                break;
            case GOT_AA:
                if (b == PS_SOF1) st = GOT_55;
                else {
                    emit(PS_SOF0);
                    if (b == PS_SOF0) st = GOT_AA;
                    else { emit(b); st = IDLE; }
                }
                break;
            case GOT_55:
                if (b == PS_PROTO_VER) st = GOT_VER;
                else {
                    emit(PS_SOF0); emit(PS_SOF1);
                    if (b == PS_SOF0) st = GOT_AA;
                    else { emit(b); st = IDLE; }
                }
                break;
            case GOT_VER:
                if (b == PS_CMD_WIFI_CONFIG) {
                    hdr[0] = PS_PROTO_VER;
                    hdr[1] = PS_CMD_WIFI_CONFIG;
                    hdrIdx = 2;
                    st = CFG_HDR;
                } else {
                    emit(PS_SOF0); emit(PS_SOF1); emit(PS_PROTO_VER); emit(b);
                    st = IDLE;
                }
                break;
            case CFG_HDR:
                hdr[hdrIdx++] = b;
                if (hdrIdx >= 5) {
                    payLen = (uint16_t)hdr[3] | ((uint16_t)hdr[4] << 8);
                    if (payLen > sizeof(pay)) {
                        st = IDLE;
                    } else {
                        payIdx = 0;
                        st = (payLen > 0) ? CFG_PAY : CFG_CRC0;
                    }
                }
                break;
            case CFG_PAY:
                pay[payIdx++] = b;
                if (payIdx >= payLen) st = CFG_CRC0;
                break;
            case CFG_CRC0:
                crcLo = b;
                st = CFG_CRC1;
                break;
            case CFG_CRC1: {
                uint16_t rxCrc = (uint16_t)crcLo | ((uint16_t)b << 8);
                uint16_t calc = 0xFFFF;
                for (uint8_t i = 0; i < 5; i++) {
                    calc ^= (uint16_t)hdr[i] << 8;
                    for (uint8_t bit = 0; bit < 8; bit++) {
                        calc = (calc & 0x8000) ? (uint16_t)((calc << 1) ^ 0x1021) : (uint16_t)(calc << 1);
                    }
                }
                for (uint16_t i = 0; i < payLen; i++) {
                    calc ^= (uint16_t)pay[i] << 8;
                    for (uint8_t bit = 0; bit < 8; bit++) {
                        calc = (calc & 0x8000) ? (uint16_t)((calc << 1) ^ 0x1021) : (uint16_t)(calc << 1);
                    }
                }
                if (calc == rxCrc) {
                    applyWifiConfigPayload(pay, payLen, nowMs);
                }
                st = IDLE;
                break;
            }
        }
    }
};

StmUplinkFilter g_uplinkFilter;

#if CLOUD_SYNC_ENABLE
ps_cloud::EnvTelemetrySniffer               g_envSniffer;
ps_cloud::CloudEnvQueue<CLOUD_QUEUE_CAP>    g_cloudQueue;
SemaphoreHandle_t                           g_cloudMutex      = nullptr;
bool                                        g_ntpConfigured   = false;
uint32_t                                    g_lastNtpCheckUtc = 0;

void feedCloudEnvByte(uint8_t b, uint32_t nowMs) {
    ps_cloud::CloudEnvPoint pt = {};
    if (!g_envSniffer.feed(b, nowMs, pt)) {
        return;
    }
    time_t utcNow = time(nullptr);
    if (utcNow >= (time_t)ps_cloud::MIN_VALID_UTC) {
        pt.ts = (uint32_t)utcNow;
    } else {
        pt.ts = 0; // wait for first NTP anchor backfill
    }
    if (g_cloudMutex && xSemaphoreTake(g_cloudMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
        g_cloudQueue.push(pt);
        xSemaphoreGive(g_cloudMutex);
    }
}

void cloudUploadTask(void* /*arg*/) {
    static char jsonBuf[7168];
    uint32_t lastUploadMs  = 0;
    uint32_t lastDiagMs    = 0;
    uint32_t backoffMs     = 0;
    uint32_t nextRetryMs   = 0;
    size_t   batchLimit    = ps_cloud::MAX_BATCH_POINTS;

    for (;;) {
        const uint32_t nowMs = millis();
        const bool wifiOk = (WiFi.status() == WL_CONNECTED);

        if (wifiOk && !g_ntpConfigured) {
            configTime(0, 0, "ntp.aliyun.com", "pool.ntp.org", "time.google.com");
            g_ntpConfigured = true;
            Serial.println("[CLOUD] NTP configured (multi-source UTC)");
        }

        // Check NTP anchor & detect large jumps/rollbacks
        time_t utcNow = time(nullptr);
        if (utcNow >= (time_t)ps_cloud::MIN_VALID_UTC) {
            const uint32_t curUtc = (uint32_t)utcNow;
            if (g_cloudMutex && xSemaphoreTake(g_cloudMutex, pdMS_TO_TICKS(20)) == pdTRUE) {
                if (!g_cloudQueue.hasNtpAnchor()) {
                    size_t filled = g_cloudQueue.applyNtpAnchor(curUtc, nowMs);
                    Serial.printf("[CLOUD] NTP anchor acquired utc=%lu backfilled=%u\n",
                                  (unsigned long)curUtc, (unsigned)filled);
                } else if (g_lastNtpCheckUtc > 0 && curUtc + 10UL < g_lastNtpCheckUtc) {
                    g_cloudQueue.noteClockJump();
                    Serial.printf("[CLOUD] Clock rollback detected prev=%lu cur=%lu\n",
                                  (unsigned long)g_lastNtpCheckUtc, (unsigned long)curUtc);
                }
                g_lastNtpCheckUtc = curUtc;
                xSemaphoreGive(g_cloudMutex);
            }
        }

        // Periodic Stage-0 / runtime diagnostics (every 60s)
        if ((uint32_t)(nowMs - lastDiagMs) >= 60000UL) {
            lastDiagMs = nowMs;
            size_t qDepth = 0;
            uint32_t ov = 0, rej = 0, ret = 0, okTs = 0, oldAge = 0;
            if (g_cloudMutex && xSemaphoreTake(g_cloudMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
                qDepth = g_cloudQueue.size();
                ov     = g_cloudQueue.overwrittenCount();
                rej    = g_cloudQueue.rejectedCount();
                ret    = g_cloudQueue.retryCount();
                okTs   = g_cloudQueue.lastOkTs();
                oldAge = g_cloudQueue.oldestAgeSec(nowMs);
                xSemaphoreGive(g_cloudMutex);
            }
            Serial.printf(
                "[CLOUD][DIAG] heap=%u min_heap=%u max_blk=%u stk_hwm=%u q=%u/%u old=%lus ov=%lu rej=%lu ret=%lu ok_ts=%lu\n",
                (unsigned)ESP.getFreeHeap(),
                (unsigned)ESP.getMinFreeHeap(),
                (unsigned)ESP.getMaxAllocHeap(),
                (unsigned)uxTaskGetStackHighWaterMark(nullptr),
                (unsigned)qDepth,
                (unsigned)CLOUD_QUEUE_CAP,
                (unsigned long)oldAge,
                (unsigned long)ov,
                (unsigned long)rej,
                (unsigned long)ret,
                (unsigned long)okTs);
        }

        const bool inBackoff = (nextRetryMs != 0 && (int32_t)(nowMs - nextRetryMs) < 0);
        if (!wifiOk || inBackoff || CLOUD_INGEST_TOKEN[0] == '\0' || CLOUD_ROOT_CA_PEM[0] == '\0') {
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        // Peek ready batch under short critical section
        ps_cloud::CloudEnvPoint batch[ps_cloud::MAX_BATCH_POINTS];
        size_t batchCount = 0;
        size_t totalDepth = 0;
        if (g_cloudMutex && xSemaphoreTake(g_cloudMutex, pdMS_TO_TICKS(20)) == pdTRUE) {
            totalDepth = g_cloudQueue.size();
            const bool due = (lastUploadMs == 0) ||
                             ((uint32_t)(nowMs - lastUploadMs) >= CLOUD_UPLOAD_INTERVAL_MS) ||
                             (totalDepth >= batchLimit);
            if (due && totalDepth > 0) {
                batchCount = g_cloudQueue.peekReadyBatch(batch, batchLimit);
            }
            xSemaphoreGive(g_cloudMutex);
        }

        if (batchCount == 0) {
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        // Serialize JSON outside mutex lock
        int off = snprintf(jsonBuf, sizeof(jsonBuf),
                           "{\"device_id\":\"%s\",\"points\":[", CLOUD_DEVICE_ID);
        uint32_t batchSeqs[ps_cloud::MAX_BATCH_POINTS];
        for (size_t i = 0; i < batchCount && off > 0 && (size_t)off < sizeof(jsonBuf) - 128; i++) {
            const ps_cloud::CloudEnvPoint& p = batch[i];
            batchSeqs[i] = p.seq;
            off += snprintf(
                jsonBuf + off,
                sizeof(jsonBuf) - (size_t)off,
                "%s{\"seq\":%lu,\"ts\":%lu,\"pm25\":%u,\"pm10\":%u,\"co2\":%u,"
                "\"temp_x10\":%d,\"humi_x10\":%u,\"st\":%u,\"est\":%u}",
                (i == 0) ? "" : ",",
                (unsigned long)p.seq,
                (unsigned long)p.ts,
                (unsigned)p.pm25,
                (unsigned)p.pm10,
                (unsigned)p.co2,
                (int)p.temp_x10,
                (unsigned)p.humi_x10,
                (unsigned)p.status_mask,
                (unsigned)(p.flags & ps_cloud::FLAG_TS_ESTIMATED));
        }
        off += snprintf(jsonBuf + off, sizeof(jsonBuf) - (size_t)off, "]}");

        // HTTPS POST with strict Root CA verification (NEVER setInsecure!)
        WiFiClientSecure tlsClient;
        tlsClient.setCACert(CLOUD_ROOT_CA_PEM);
        tlsClient.setTimeout(8);

        HTTPClient http;
        char url[192];
        snprintf(url, sizeof(url), "https://%s:%u%s",
                 CLOUD_HOST, (unsigned)CLOUD_PORT, CLOUD_BATCH_PATH);

        int httpCode = -1;
        String respBody;
        if (http.begin(tlsClient, url)) {
            http.setTimeout(8000);
            http.addHeader("Content-Type", "application/json");
            String auth = String("Bearer ") + CLOUD_INGEST_TOKEN;
            http.addHeader("Authorization", auth);
            httpCode = http.POST((uint8_t*)jsonBuf, (size_t)off);
            if (httpCode > 0) {
                respBody = http.getString();
            }
            http.end();
        }

        if (httpCode == 200) {
            ps_cloud::BatchAckResult ack;
            if (ps_cloud::parseBatchAckJson(respBody.c_str(), ack)) {
                size_t popped = 0;
                size_t remain = 0;
                if (g_cloudMutex && xSemaphoreTake(g_cloudMutex, pdMS_TO_TICKS(20)) == pdTRUE) {
                    popped = g_cloudQueue.applyServerAck(batchSeqs, batchCount, ack);
                    remain = g_cloudQueue.size();
                    xSemaphoreGive(g_cloudMutex);
                }
                if (popped > 0) {
                    lastUploadMs = millis();
                    backoffMs    = 0;
                    nextRetryMs  = 0;
                    batchLimit   = ps_cloud::MAX_BATCH_POINTS;
                    // Drain backlog continuously while yielding to UART bridge task
                    vTaskDelay(pdMS_TO_TICKS(remain > 0 ? 50 : 500));
                    continue;
                }
            }
            // Malformed or incomplete ack -> treat as retryable
            if (g_cloudMutex && xSemaphoreTake(g_cloudMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
                g_cloudQueue.noteRetry();
                xSemaphoreGive(g_cloudMutex);
            }
            backoffMs   = (backoffMs == 0) ? 10000UL : (backoffMs < 120000UL ? backoffMs * 2UL : 120000UL);
            nextRetryMs = millis() + backoffMs;
            Serial.printf("[CLOUD] Invalid ack payload, retry in %lu ms\n", (unsigned long)backoffMs);
        } else if (httpCode == 413 && batchLimit > 1) {
            batchLimit = (batchLimit / 2 > 0) ? (batchLimit / 2) : 1;
            Serial.printf("[CLOUD] HTTP 413 payload too large -> split batchLimit=%u\n", (unsigned)batchLimit);
            vTaskDelay(pdMS_TO_TICKS(200));
        } else if (httpCode == 401 || httpCode == 403) {
            if (g_cloudMutex && xSemaphoreTake(g_cloudMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
                g_cloudQueue.noteRetry();
                xSemaphoreGive(g_cloudMutex);
            }
            backoffMs   = 300000UL; // 5 min long backoff on credential error
            nextRetryMs = millis() + backoffMs;
            Serial.printf("[CLOUD] Auth error HTTP %d! Backing off 5 min.\n", httpCode);
        } else {
            if (g_cloudMutex && xSemaphoreTake(g_cloudMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
                g_cloudQueue.noteRetry();
                xSemaphoreGive(g_cloudMutex);
            }
            if (backoffMs == 0) backoffMs = 10000UL;
            else if (backoffMs == 10000UL) backoffMs = 30000UL;
            else if (backoffMs == 30000UL) backoffMs = 60000UL;
            else backoffMs = 120000UL;
            nextRetryMs = millis() + backoffMs;
            Serial.printf("[CLOUD] Upload failed code=%d, retry in %lu ms\n",
                          httpCode, (unsigned long)backoffMs);
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
}
#else
inline void feedCloudEnvByte(uint8_t /*b*/, uint32_t /*nowMs*/) {}
#endif

// 向 STM32 上报独立 Wi-Fi 状态帧（0x0D，4B 负载）；
// 正常在串口下行静默空隙发送，但若连续下行超过 4 s（强制帧边界保活）则立即插入，防止 STM32 10 s 桥存活超时（v1.3 P1-3 / CR19）
void maybeSendBridgeWifiStatus(uint32_t nowMs, bool clientConnected, bool hasPendingNetData) {
    constexpr uint32_t BRIDGE_STATUS_FORCE_MS = 4000UL;
    bool wifiOk   = (WiFi.status() == WL_CONNECTED);
    bool changed  = (!g_bridgeStatusSent || wifiOk != g_lastSentWifiOk);
    bool periodic = (g_bridgeStatusSent && (uint32_t)(nowMs - g_lastBridgeTxMs) >= BRIDGE_STATUS_MS);
    bool forced   = (g_bridgeStatusSent && (uint32_t)(nowMs - g_lastBridgeTxMs) >= BRIDGE_STATUS_FORCE_MS);
    if (!changed && !periodic) {
        return;
    }
    if (clientConnected && !forced) {
        if (hasPendingNetData) return;
        if ((uint32_t)(nowMs - g_lastClientRxMs) < BRIDGE_QUIET_GAP_MS) return;
    }

    int8_t rssi = wifiOk ? (int8_t)WiFi.RSSI() : 0;
    uint8_t flags = (clientConnected ? 0x01u : 0x00u) |
                    (g_usingNvsCreds ? 0x02u : 0x00u) |
                    ((!wifiOk && g_wifiSsid[0] != '\0') ? 0x04u : 0x00u);

    uint8_t frame[7 + 4 + 2];
    frame[0] = PS_SOF0;
    frame[1] = PS_SOF1;
    frame[2] = PS_PROTO_VER;
    frame[3] = PS_CMD_BRIDGE_STATUS;
    frame[4] = g_bridgeStatusSeq++;
    frame[5] = 4u;
    frame[6] = 0u;
    frame[7] = 1u; // ver
    frame[8] = wifiOk ? 1u : 0u;
    frame[9] = (uint8_t)rssi;
    frame[10] = flags;
    uint16_t crc = psCrc16CcittFalse(&frame[2], 9);
    frame[11] = (uint8_t)(crc & 0xFFu);
    frame[12] = (uint8_t)((crc >> 8) & 0xFFu);

    StmUart.write(frame, sizeof(frame));
    g_lastUartChunkMs  = nowMs;
    g_lastBridgeTxMs   = nowMs;
    g_lastSentWifiOk   = wifiOk;
    g_bridgeStatusSent = true;
}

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
    if (g_wifiSsid[0] == '\0') {
        return;
    }
    if (g_lastWifiAttemptMs != 0 && (uint32_t)(nowMs - g_lastWifiAttemptMs) < 15000UL) {
        return;
    }
    g_lastWifiAttemptMs = nowMs;
    Serial.printf("[WIFI] Connecting to %s ...\n", g_wifiSsid);
    WiFi.mode(WIFI_STA);
    WiFi.setHostname(BRIDGE_HOSTNAME);
    WiFi.setSleep(false); // 禁用 Wi-Fi 调制解调器休眠以降低 0x81 控音抖动
    WiFi.begin(g_wifiSsid, g_wifiPass);
    // ESP32-C3 SuperMini 陶瓷天线经典硬件适配：默认 20dBm 易因射频反射/供电跌落导致关联失败，降至 8.5dBm
    WiFi.setTxPower(WIFI_POWER_8_5dBm);
}

void drainStmUartToDiscard() {
    uint32_t now = millis();
    while (StmUart.available() > 0) {
        int ch = StmUart.read();
        if (ch < 0) break;
        const uint8_t b = (uint8_t)ch;
        size_t dummy = 0;
        g_uplinkFilter.feed(b, nullptr, 0, dummy, now);
        feedCloudEnvByte(b, now);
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

    // 3. 上行：STM32 UART1 -> mTLS（带 2 s 写超时防对端假死卡住主循环，本地拦截 0x89 配网帧）
    int avail = StmUart.available();
    if (avail > 0) {
        uint8_t raw[256];
        uint8_t fwd[264];
        size_t toRead = (size_t)avail > sizeof(raw) ? sizeof(raw) : (size_t)avail;
        size_t got    = StmUart.readBytes(raw, toRead);
        size_t fwdLen = 0;
        uint32_t nowMs = millis();
        for (size_t i = 0; i < got; i++) {
            g_uplinkFilter.feed(raw[i], fwd, sizeof(fwd), fwdLen, nowMs);
        }
        size_t sent    = 0;
        uint32_t wStart = millis();
        while (sent < fwdLen) {
            int w = mbedtls_ssl_write(&g_mtls.ssl, fwd + sent, fwdLen - sent);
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

    loadWifiCredentials();
    connectWifiIfNeeded(millis());

#if CLOUD_SYNC_ENABLE
    g_cloudMutex = xSemaphoreCreateMutex();
    xTaskCreate(cloudUploadTask, "cloud_uplink", 8192, nullptr, 1, nullptr);
    Serial.printf("[CLOUD] Enabled: https://%s:%u%s (cap=%u, interval=%lums)\n",
                  CLOUD_HOST, (unsigned)CLOUD_PORT, CLOUD_BATCH_PATH,
                  (unsigned)CLOUD_QUEUE_CAP, (unsigned long)CLOUD_UPLOAD_INTERVAL_MS);
#endif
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
                          (int)WiFi.status(), g_wifiSsid);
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
        maybeSendBridgeWifiStatus(now, false, false);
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
        maybeSendBridgeWifiStatus(now, false, false);
        drainStmUartToDiscard();
        delay(20);
        return;
    }

#if BRIDGE_ENABLE_MTLS
    mtlsPoll();
    maybeSendBridgeWifiStatus(now, g_mtls.active, false);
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
        maybeSendBridgeWifiStatus(now, false, false);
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
        // 连续下行时也在块边界检查是否到达 4 s 强制保活阈值，防止 STM32 桥存活超时
        maybeSendBridgeWifiStatus(now, true, true);
    } else {
        maybeSendBridgeWifiStatus(now, true, false);
    }

    // 上行：STM32 UART1 -> TCP（本地拦截 0x89 配网帧，其余原样转发 0x81..0x88）
    int uartAvail = StmUart.available();
    if (uartAvail > 0) {
        uint8_t fwd[264];
        size_t toRead = (size_t)uartAvail > sizeof(buf) ? sizeof(buf) : (size_t)uartAvail;
        size_t got    = StmUart.readBytes(buf, toRead);
        size_t fwdLen = 0;
        for (size_t i = 0; i < got; i++) {
            g_uplinkFilter.feed(buf[i], fwd, sizeof(fwd), fwdLen, now);
            feedCloudEnvByte(buf[i], now);
        }
        if (fwdLen > 0) {
            size_t written = g_client.write(fwd, fwdLen);
            g_sessionTxBytes += (uint32_t)written;
            if (written == 0) {
                g_client.stop();
                Serial.println("[TCP]  Client write_error, closed");
            }
        }
    }
#endif
}
