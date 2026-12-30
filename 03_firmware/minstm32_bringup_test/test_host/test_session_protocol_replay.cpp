#include "../src/protocol_cdc.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vector>

using namespace ps_proto;

static int g_failures = 0;

#define EXPECT_TRUE(cond)                                                              \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            fprintf(stderr, "[FAIL] %s:%d: expected true: %s\n", __FILE__, __LINE__, #cond); \
            g_failures++;                                                              \
        }                                                                              \
    } while (0)

#define EXPECT_EQ(a, b)                                                                \
    do {                                                                               \
        long _a = (long)(a);                                                           \
        long _b = (long)(b);                                                           \
        if (_a != _b) {                                                                \
            fprintf(stderr, "[FAIL] %s:%d: %s (%ld) != %s (%ld)\n",                    \
                    __FILE__, __LINE__, #a, _a, #b, _b);                               \
            g_failures++;                                                              \
        }                                                                              \
    } while (0)

class MemStream : public Stream {
public:
    std::vector<uint8_t> tx;
    size_t write(const uint8_t* buf, size_t len) override {
        tx.insert(tx.end(), buf, buf + len);
        return len;
    }
};

static std::vector<uint8_t> buildRawFrame(uint8_t cmd, uint8_t seq, const uint8_t* payload, uint16_t len) {
    MemStream ms;
    sendFrame(ms, cmd, seq, payload, len);
    return ms.tx;
}

static uint32_t countFramesInBuffer(const std::vector<uint8_t>& buf, uint8_t expectedCmd) {
    FrameParser p;
    Frame f{};
    uint32_t cnt = 0;
    for (uint8_t b : buf) {
        if (p.feed(b, f) && f.cmd == expectedCmd) {
            cnt++;
        }
    }
    return cnt;
}

// P1-3-01: Cold offline start + single empty 0x01 heartbeat -> exactly ONE 0x82 DEV_INFO
static void testSingleDevInfoOnColdHeartbeat() {
    SessionState sess;
    FrameParser parser;
    MemStream uart;
    uint8_t txSeq = 0;

    auto hb = buildRawFrame(CMD_HEARTBEAT, 1, nullptr, 0);
    Frame f{};
    bool parsed = false;
    for (uint8_t b : hb) {
        if (parser.feed(b, f, 1000UL)) {
            parsed = true;
            SessionDecision d = sess.onFrame(PortId::PORT_UART, f, 1000UL);
            EXPECT_EQ((int)d.action, (int)FrameAction::ACCEPT_SESSION);
            EXPECT_TRUE(d.becameOnline);
            EXPECT_TRUE(d.sendDevInfo);
            if (d.sendDevInfo) {
                sendDevInfo(uart, txSeq, 2, 9, 0, 320, 240);
            }
        }
    }
    EXPECT_TRUE(parsed);
    EXPECT_TRUE(sess.online());
    EXPECT_EQ((int)sess.activePort(), (int)PortId::PORT_UART);
    EXPECT_EQ(countFramesInBuffer(uart.tx, CMD_DEV_INFO), 1);
}

// P1-3-02: Session timeout > 10s releases activePort, clears online, resets parsers
static void testSessionTimeoutReleasesPort() {
    SessionState sess;
    FrameParser parser;
    auto hb = buildRawFrame(CMD_HEARTBEAT, 1, nullptr, 0);
    Frame f{};
    for (uint8_t b : hb) {
        if (parser.feed(b, f, 1000UL)) {
            (void)sess.onFrame(PortId::PORT_USB, f, 1000UL);
        }
    }
    EXPECT_TRUE(sess.online());
    EXPECT_EQ((int)sess.activePort(), (int)PortId::PORT_USB);

    // At 11000ms (delta == 10000ms) still online
    EXPECT_TRUE(!sess.checkTimeout(11000UL));
    EXPECT_TRUE(sess.online());

    // At 11001ms (delta > 10000ms) times out and releases activePort
    EXPECT_TRUE(sess.checkTimeout(11001UL));
    EXPECT_TRUE(!sess.online());
    EXPECT_EQ((int)sess.activePort(), (int)PortId::PORT_NONE);
}

// P1-3-03: Offline USB receives CRC-valid 0-length CMD_SYS_STATS (0x05) -> dropped, stays offline
static void testInvalidLengthSysStatsIgnoredOffline() {
    SessionState sess;
    FrameParser parser;
    auto bad05 = buildRawFrame(CMD_SYS_STATS, 2, nullptr, 0);
    Frame f{};
    bool parsed = false;
    for (uint8_t b : bad05) {
        if (parser.feed(b, f, 2000UL)) {
            parsed = true;
            SessionDecision d = sess.onFrame(PortId::PORT_USB, f, 2000UL);
            EXPECT_EQ((int)d.action, (int)FrameAction::IGNORE);
            EXPECT_TRUE(!d.becameOnline);
            EXPECT_TRUE(!d.sendDevInfo);
        }
    }
    EXPECT_TRUE(parsed);
    EXPECT_TRUE(!sess.online());
    EXPECT_EQ((int)sess.activePort(), (int)PortId::PORT_NONE);
    EXPECT_EQ(sess.lastCommMs(), 0);
}

// P1-3-04: UART handshake, then 7-byte truncated 175B CMD_MARKETS frame, 15s silence, then empty heartbeat
static void testTruncatedFrameExpiresAndReconnectHeartbeatSucceeds() {
    SessionState sess;
    FrameParser uartParser;
    MemStream uart;
    uint8_t txSeq = 0;

    // Step 1: Initial UART handshake at t=1000ms
    auto hb1 = buildRawFrame(CMD_HEARTBEAT, 1, nullptr, 0);
    Frame f{};
    for (uint8_t b : hb1) {
        if (uartParser.feed(b, f, 1000UL)) {
            auto d = sess.onFrame(PortId::PORT_UART, f, 1000UL);
            EXPECT_TRUE(d.sendDevInfo);
        }
    }
    EXPECT_TRUE(sess.online());

    // Step 2: Feed first 7 bytes of a 175-byte CMD_MARKETS (0x09) frame at t=1500ms
    uint8_t mktPayload[175] = { 6 };
    auto mkt = buildRawFrame(CMD_MARKETS, 2, mktPayload, sizeof(mktPayload));
    for (size_t i = 0; i < 7; i++) {
        EXPECT_TRUE(!uartParser.feed(mkt[i], f, 1500UL));
    }
    EXPECT_TRUE(uartParser.hasPartial());

    // Step 3: 15s silence (t=16500ms) -> partial expires, session times out
    uartParser.expirePartial(16500UL);
    EXPECT_TRUE(!uartParser.hasPartial());
    EXPECT_TRUE(sess.checkTimeout(16500UL));
    EXPECT_TRUE(!sess.online());

    // Step 4: Send complete empty heartbeat at t=16500ms -> parsed, online restored, single 0x82
    auto hb2 = buildRawFrame(CMD_HEARTBEAT, 3, nullptr, 0);
    bool gotHb2 = false;
    for (uint8_t b : hb2) {
        if (uartParser.feed(b, f, 16500UL)) {
            gotHb2 = true;
            auto d = sess.onFrame(PortId::PORT_UART, f, 16500UL);
            EXPECT_EQ((int)d.action, (int)FrameAction::ACCEPT_SESSION);
            EXPECT_TRUE(d.becameOnline);
            EXPECT_TRUE(d.sendDevInfo);
            if (d.sendDevInfo) {
                sendDevInfo(uart, txSeq, 2, 9, 0, 320, 240);
            }
        }
    }
    EXPECT_TRUE(gotHb2);
    EXPECT_TRUE(sess.online());
    EXPECT_EQ(countFramesInBuffer(uart.tx, CMD_DEV_INFO), 1);
}

// P1-3-05: Diag 0x0B on secondary port replies on source without hijacking/extending session;
// offline port independently expires partial frame.
static void testDiagIsolationAndOfflinePortPartialExpiry() {
    SessionState sess;
    FrameParser usbParser, uartParser;
    Frame f{};

    // Establish USB session at t=1000ms
    auto hb = buildRawFrame(CMD_HEARTBEAT, 1, nullptr, 0);
    for (uint8_t b : hb) {
        if (usbParser.feed(b, f, 1000UL)) {
            (void)sess.onFrame(PortId::PORT_USB, f, 1000UL);
        }
    }
    EXPECT_TRUE(sess.online());
    EXPECT_EQ((int)sess.activePort(), (int)PortId::PORT_USB);
    EXPECT_EQ(sess.lastCommMs(), 1000UL);

    // UART sends CMD_GET_DIAG at t=8000ms -> DIAG_ONLY, does not hijack or extend lastCommMs
    uint8_t diagTopic[1] = { 0 };
    auto diag = buildRawFrame(CMD_GET_DIAG, 2, diagTopic, 1);
    for (uint8_t b : diag) {
        if (uartParser.feed(b, f, 8000UL)) {
            auto d = sess.onFrame(PortId::PORT_UART, f, 8000UL);
            EXPECT_EQ((int)d.action, (int)FrameAction::DIAG_ONLY);
            EXPECT_TRUE(!d.becameOnline);
            EXPECT_TRUE(!d.sendDevInfo);
        }
    }
    EXPECT_EQ((int)sess.activePort(), (int)PortId::PORT_USB);
    EXPECT_EQ(sess.lastCommMs(), 1000UL);

    // USB session still times out at t=11001ms (not extended by UART diag at 8000ms)
    EXPECT_TRUE(sess.checkTimeout(11001UL));
    EXPECT_TRUE(!sess.online());

    // Offline port receives partial frame at t=12000ms, expires by t=12600ms, then parses clean frame
    auto partialSrc = buildRawFrame(CMD_SYS_STATS, 3, nullptr, 0); // 9 bytes
    for (size_t i = 0; i < 5; i++) {
        EXPECT_TRUE(!uartParser.feed(partialSrc[i], f, 12000UL));
    }
    EXPECT_TRUE(uartParser.hasPartial());
    uartParser.expirePartial(12600UL);
    EXPECT_TRUE(!uartParser.hasPartial());

    bool okAfterExpire = false;
    for (uint8_t b : hb) {
        if (uartParser.feed(b, f, 12600UL)) {
            okAfterExpire = true;
        }
    }
    EXPECT_TRUE(okAfterExpire);
}

// P1-3-06: CMD_ENV_TELEMETRY (0x83) 12B golden vector & invalid-channel zeroing
static void testEnvTelemetryGoldenVectorAndInvalidMasking() {
    MemStream ms;
    uint8_t seq = 0x2A;
    sendEnvTelemetry(ms,
                     seq,
                     ENV_STATUS_PM_VALID | ENV_STATUS_CO2_VALID | ENV_STATUS_TRH_VALID,
                     12,
                     22,
                     650,
                     -35,
                     456);
    EXPECT_EQ(seq, 0x2B);
    const uint8_t expected[21] = {
        0xAA, 0x55, 0x01, 0x83, 0x2A, 0x0C, 0x00,
        0x01, 0x07, 0x0C, 0x00, 0x16, 0x00, 0x8A, 0x02, 0xDD, 0xFF, 0xC8, 0x01,
        0x26, 0x61
    };
    EXPECT_EQ(ms.tx.size(), sizeof(expected));
    if (ms.tx.size() == sizeof(expected)) {
        EXPECT_EQ(memcmp(ms.tx.data(), expected, sizeof(expected)), 0);
    }

    // Invalid channels must be zeroed in payload even when non-zero values are passed
    MemStream ms2;
    uint8_t seq2 = 1;
    sendEnvTelemetry(ms2, seq2, ENV_STATUS_CO2_VALID, 99, 88, 720, 250, 500);
    FrameParser parser;
    Frame f{};
    bool parsed = false;
    for (uint8_t b : ms2.tx) {
        if (parser.feed(b, f)) {
            parsed = true;
        }
    }
    EXPECT_TRUE(parsed);
    EXPECT_EQ(f.cmd, CMD_ENV_TELEMETRY);
    EXPECT_EQ(f.len, 12);
    EXPECT_EQ(f.payload[0], ENV_TELEMETRY_VER);
    EXPECT_EQ(f.payload[1], ENV_STATUS_CO2_VALID);
    // pm25/pm10 == 0, co2 == 720 (0x02D0), temp/humi == 0
    EXPECT_EQ(f.payload[2], 0);
    EXPECT_EQ(f.payload[3], 0);
    EXPECT_EQ(f.payload[4], 0);
    EXPECT_EQ(f.payload[5], 0);
    EXPECT_EQ((uint16_t)(f.payload[6] | (f.payload[7] << 8)), 720);
    EXPECT_EQ(f.payload[8], 0);
    EXPECT_EQ(f.payload[9], 0);
    EXPECT_EQ(f.payload[10], 0);
    EXPECT_EQ(f.payload[11], 0);
}

int main() {
    testSingleDevInfoOnColdHeartbeat();
    testSessionTimeoutReleasesPort();
    testInvalidLengthSysStatsIgnoredOffline();
    testTruncatedFrameExpiresAndReconnectHeartbeatSucceeds();
    testDiagIsolationAndOfflinePortPartialExpiry();
    testEnvTelemetryGoldenVectorAndInvalidMasking();

    if (g_failures == 0) {
        printf("[PASS] All 6 session_protocol replay test suites passed!\n");
        return 0;
    }
    fprintf(stderr, "[FAIL] %d assertion(s) failed.\n", g_failures);
    return 1;
}
