#pragma once

#include <stdint.h>
#include "protocol_cdc.h"

namespace ps_bridge {

constexpr uint32_t BRIDGE_ALIVE_TIMEOUT_MS = 10000UL;
constexpr uint8_t  BRIDGE_STATUS_PAYLOAD_VER = 1U;
constexpr uint16_t BRIDGE_STATUS_PAYLOAD_LEN = 4U;

struct EnvTelemetryRoute {
    bool sendUsb;
    bool sendUart;

    bool any() const { return sendUsb || sendUart; }
};

// 严格分离桥存活 (g_bridgeAlive)、Wi-Fi 连接态 (g_wifiConnected) 与 PC 会话 (g_app.online)
// 对应方案 v1.3 §3.1 & P1-3：
// - 仅接受来自 PORT_UART 的合法 4B 0x0D 帧（严禁 USB 端口伪造或刷新桥存活）
// - Wi-Fi 掉线时 C3 上报的合法离线状态同样刷新 bridgeAlive，绝不刷新 PC 心跳
class BridgeStatusTracker {
public:
    BridgeStatusTracker()
        : bridgeAlive_(false),
          wifiConnected_(false),
          lastBridgeRxMs_(0),
          lastRssi_(0),
          lastFlags_(0) {}

    void reset() {
        bridgeAlive_    = false;
        wifiConnected_  = false;
        lastBridgeRxMs_ = 0;
        lastRssi_       = 0;
        lastFlags_      = 0;
    }

    // 返回 true 表示帧格式、端口来源与载荷完全合法并已消费
    bool onBridgeStatusFrame(
        ps_proto::PortId portId,
        const ps_proto::Frame& f,
        uint32_t nowMs) {
        if (f.cmd != ps_proto::CMD_BRIDGE_STATUS) {
            return false;
        }
        if (portId != ps_proto::PortId::PORT_UART) {
            return false;
        }
        if (f.ver != ps_proto::PROTO_VER || f.len != BRIDGE_STATUS_PAYLOAD_LEN) {
            return false;
        }
        if (f.payload[0] != BRIDGE_STATUS_PAYLOAD_VER) {
            return false;
        }
        if (f.payload[1] > 1U) {
            return false;
        }

        bridgeAlive_    = true;
        wifiConnected_  = (f.payload[1] != 0U);
        lastRssi_       = static_cast<int8_t>(f.payload[2]);
        lastFlags_      = f.payload[3];
        lastBridgeRxMs_ = nowMs;
        return true;
    }

    void checkTimeout(uint32_t nowMs, uint32_t timeoutMs = BRIDGE_ALIVE_TIMEOUT_MS) {
        if (bridgeAlive_ && (uint32_t)(nowMs - lastBridgeRxMs_) > timeoutMs) {
            bridgeAlive_   = false;
            wifiConnected_ = false;
        }
    }

    bool     bridgeAlive()   const { return bridgeAlive_; }
    bool     wifiConnected() const { return wifiConnected_; }
    int8_t   lastRssi()      const { return lastRssi_; }
    uint8_t  lastFlags()     const { return lastFlags_; }
    uint32_t lastRxMs()      const { return lastBridgeRxMs_; }

private:
    bool     bridgeAlive_;
    bool     wifiConnected_;
    uint32_t lastBridgeRxMs_;
    int8_t   lastRssi_;
    uint8_t  lastFlags_;
};

// 0x83 环境遥测发送路由矩阵（对齐方案 v1.3 §3.2）：
// 1) 桥存活 + PC 离线（无论 Wi-Fi 在线或离线）-> Serial1 发 1 份
// 2) PC 经 Serial1 在线 -> Serial1 发 1 份（共用单一定时器，禁止重复发帧）
// 3) PC 经 USB 在线 + 桥存活 -> USB 与 Serial1 各发 1 份（同快照）
// 4) 桥离线 + 仅 USB 在线 -> 仅 USB 发 1 份
// 5) 桥和 PC 均离线 -> 不发串口
inline EnvTelemetryRoute computeEnvTelemetryRoute(
    bool pcOnline,
    ps_proto::PortId activePort,
    bool bridgeAlive) {
    EnvTelemetryRoute r = {false, false};
    if (pcOnline) {
        if (activePort == ps_proto::PortId::PORT_USB) {
            r.sendUsb  = true;
            r.sendUart = bridgeAlive;
        } else if (activePort == ps_proto::PortId::PORT_UART) {
            r.sendUsb  = false;
            r.sendUart = true;
        }
    } else {
        r.sendUsb  = false;
        r.sendUart = bridgeAlive;
    }
    return r;
}

} // namespace ps_bridge
