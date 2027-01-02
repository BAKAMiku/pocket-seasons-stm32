#include <cassert>
#include <cstdio>
#include "../src/bridge_telemetry_router.h"

using namespace ps_proto;
using namespace ps_bridge;

static Frame makeBridgeFrame(uint8_t ver, uint16_t len, uint8_t payVer, uint8_t wifiOk, int8_t rssi, uint8_t flags) {
    Frame f = {};
    f.ver = ver;
    f.cmd = CMD_BRIDGE_STATUS;
    f.seq = 1;
    f.len = len;
    f.payload[0] = payVer;
    f.payload[1] = wifiOk;
    f.payload[2] = static_cast<uint8_t>(rssi);
    f.payload[3] = flags;
    return f;
}

int main() {
    BridgeStatusTracker tracker;

    // 1. USB port MUST NOT refresh bridgeAlive (CR19 / P1-3)
    Frame usbFake = makeBridgeFrame(PROTO_VER, 4, 1, 1, -55, 0);
    assert(!tracker.onBridgeStatusFrame(PortId::PORT_USB, usbFake, 1000));
    assert(!tracker.bridgeAlive());
    assert(!tracker.wifiConnected());

    // 2. Malformed length (2B instead of 4B) or invalid wifi state (>1) rejected
    Frame shortFrame = makeBridgeFrame(PROTO_VER, 2, 1, 1, 0, 0);
    assert(!tracker.onBridgeStatusFrame(PortId::PORT_UART, shortFrame, 1000));
    Frame badWifiVal = makeBridgeFrame(PROTO_VER, 4, 1, 2, 0, 0);
    assert(!tracker.onBridgeStatusFrame(PortId::PORT_UART, badWifiVal, 1000));
    assert(!tracker.bridgeAlive());

    // 3. Valid UART frame with Wi-Fi OFFLINE still sets bridgeAlive=true (CR01)
    Frame uartWifiDown = makeBridgeFrame(PROTO_VER, 4, 1, 0, 0, 0x04);
    assert(tracker.onBridgeStatusFrame(PortId::PORT_UART, uartWifiDown, 2000));
    assert(tracker.bridgeAlive());
    assert(!tracker.wifiConnected());

    // 4. Timeout clears both bridgeAlive and wifiConnected
    tracker.checkTimeout(2000 + BRIDGE_ALIVE_TIMEOUT_MS, BRIDGE_ALIVE_TIMEOUT_MS);
    assert(tracker.bridgeAlive()); // exactly at boundary: still alive
    tracker.checkTimeout(2000 + BRIDGE_ALIVE_TIMEOUT_MS + 1, BRIDGE_ALIVE_TIMEOUT_MS);
    assert(!tracker.bridgeAlive());
    assert(!tracker.wifiConnected());

    // 5. 5-row 0x83 routing matrix (CR02 / v1.3 §3.2)
    // Case A: Bridge alive, PC offline -> Serial1 only
    auto rA = computeEnvTelemetryRoute(false, PortId::PORT_NONE, true);
    assert(!rA.sendUsb && rA.sendUart);

    // Case B: PC online via Serial1, bridge alive -> Serial1 once (no USB)
    auto rB = computeEnvTelemetryRoute(true, PortId::PORT_UART, true);
    assert(!rB.sendUsb && rB.sendUart);

    // Case C: PC online via USB, bridge alive -> BOTH USB and Serial1
    auto rC = computeEnvTelemetryRoute(true, PortId::PORT_USB, true);
    assert(rC.sendUsb && rC.sendUart);

    // Case D: Bridge offline, PC online via USB -> USB only
    auto rD = computeEnvTelemetryRoute(true, PortId::PORT_USB, false);
    assert(rD.sendUsb && !rD.sendUart);

    // Case E: Both offline -> neither
    auto rE = computeEnvTelemetryRoute(false, PortId::PORT_NONE, false);
    assert(!rE.sendUsb && !rE.sendUart && !rE.any());

    std::printf("test_bridge_telemetry_router: ALL PASSED\n");
    return 0;
}
