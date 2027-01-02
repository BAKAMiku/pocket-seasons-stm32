#include "../src/env_backlog.h"
#include "../src/env_core.h"
#include "../src/pms5003_driver.h"
#include "../src/protocol_cdc.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

using namespace env_core;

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

static void makePms5003Frame(uint16_t cfPm1, uint16_t cfPm25, uint16_t cfPm10,
                             uint16_t atmPm1, uint16_t atmPm25, uint16_t atmPm10,
                             uint8_t out[PMS5003_FRAME_LEN]) {
    memset(out, 0, PMS5003_FRAME_LEN);
    out[0]  = 0x42u;
    out[1]  = 0x4Du;
    out[2]  = 0x00u;
    out[3]  = 0x1Cu; // Frame length = 28
    out[4]  = (uint8_t)(cfPm1 >> 8);
    out[5]  = (uint8_t)(cfPm1 & 0xFFu);
    out[6]  = (uint8_t)(cfPm25 >> 8);
    out[7]  = (uint8_t)(cfPm25 & 0xFFu);
    out[8]  = (uint8_t)(cfPm10 >> 8);
    out[9]  = (uint8_t)(cfPm10 & 0xFFu);
    out[10] = (uint8_t)(atmPm1 >> 8);
    out[11] = (uint8_t)(atmPm1 & 0xFFu);
    out[12] = (uint8_t)(atmPm25 >> 8);
    out[13] = (uint8_t)(atmPm25 & 0xFFu);
    out[14] = (uint8_t)(atmPm10 >> 8);
    out[15] = (uint8_t)(atmPm10 & 0xFFu);

    uint16_t sum = 0;
    for (size_t i = 0; i < 30; i++) {
        sum = (uint16_t)(sum + out[i]);
    }
    out[30] = (uint8_t)(sum >> 8);
    out[31] = (uint8_t)(sum & 0xFFu);
}

static void feedWholeFrame(Pms5003Driver& drv, const uint8_t frame[PMS5003_FRAME_LEN], uint32_t nowMs) {
    for (size_t i = 0; i < PMS5003_FRAME_LEN; i++) {
        drv.feedByte(frame[i], nowMs);
    }
}

static void testFrameParsingAtmosphericFields() {
    uint8_t raw[PMS5003_FRAME_LEN];
    makePms5003Frame(10, 20, 30, 15, 38, 52, raw);

    Pms5003Sample s{};
    EXPECT_TRUE(pms5003ParseFrame(raw, s));
    // Must extract atmospheric environment fields (not CF=1 fields)
    EXPECT_EQ(s.pm1_0Ug, 15);
    EXPECT_EQ(s.pm25Ug, 38);
    EXPECT_EQ(s.pm10Ug, 52);

    // Zero is a legal atmospheric value
    makePms5003Frame(0, 0, 0, 0, 0, 0, raw);
    EXPECT_TRUE(pms5003ParseFrame(raw, s));
    EXPECT_EQ(s.pm25Ug, 0);
    EXPECT_EQ(s.pm10Ug, 0);

    // Bad header
    makePms5003Frame(1, 2, 3, 4, 5, 6, raw);
    raw[0] = 0x41u;
    EXPECT_TRUE(!pms5003ParseFrame(raw, s));

    // Bad frame length
    makePms5003Frame(1, 2, 3, 4, 5, 6, raw);
    raw[3] = 0x1Bu;
    EXPECT_TRUE(!pms5003ParseFrame(raw, s));

    // Bad checksum
    makePms5003Frame(1, 2, 3, 4, 5, 6, raw);
    raw[31] ^= 0x01u;
    EXPECT_TRUE(!pms5003ParseFrame(raw, s));
}

static void testStreamParserResyncAndTimeout() {
    Pms5003StreamParser parser;
    uint8_t raw[PMS5003_FRAME_LEN];
    uint8_t out[PMS5003_FRAME_LEN];
    makePms5003Frame(5, 10, 15, 12, 24, 36, raw);

    // Leading noise including repeated 0x42 before 0x42 0x4D
    const uint8_t noise[] = { 0x00, 0xFF, 0x42, 0x42, 0x11, 0x42 };
    for (uint8_t b : noise) {
        EXPECT_EQ(parser.feedByte(b, 100UL, out), Pms5003StreamParser::FEED_NEED_MORE);
    }

    // Feed real frame starting right after trailing 0x42 -> 0x42 stays in pos=1, next is 0x42 then 0x4D
    Pms5003StreamParser::FeedResult last = Pms5003StreamParser::FEED_NEED_MORE;
    for (size_t i = 0; i < PMS5003_FRAME_LEN; i++) {
        last = parser.feedByte(raw[i], 105UL, out);
    }
    EXPECT_EQ(last, Pms5003StreamParser::FEED_FRAME_OK);
    Pms5003Sample s{};
    EXPECT_TRUE(pms5003ParseFrame(out, s));
    EXPECT_EQ(s.pm25Ug, 24);
    EXPECT_EQ(s.pm10Ug, 36);

    // Partial frame timeout (> 500 ms) must discard old bytes and accept fresh frame
    for (size_t i = 0; i < 10; i++) {
        EXPECT_EQ(parser.feedByte(raw[i], 200UL, out), Pms5003StreamParser::FEED_NEED_MORE);
    }
    makePms5003Frame(1, 2, 3, 7, 88, 120, raw);
    for (size_t i = 0; i < PMS5003_FRAME_LEN; i++) {
        last = parser.feedByte(raw[i], 900UL, out);
    }
    EXPECT_EQ(last, Pms5003StreamParser::FEED_FRAME_OK);
    EXPECT_TRUE(pms5003ParseFrame(out, s));
    EXPECT_EQ(s.pm25Ug, 88);
    EXPECT_EQ(s.pm10Ug, 120);
}

static void testWarmupSleepAndRecoveryGaps() {
    EnvCore core;
    core.init(0, 5000UL, 3);
    Pms5003Driver drv;
    drv.init(core, 1000UL);

    EXPECT_EQ(core.snapshot().pm.state, ENV_WARMUP);
    EXPECT_EQ(core.pmWarmupRemainSec(1000UL), 30);

    uint8_t f1[PMS5003_FRAME_LEN];
    makePms5003Frame(10, 20, 30, 11, 22, 33, f1);

    // Valid frame during 30s warmup must NOT publish ENV_OK or expose PM values
    feedWholeFrame(drv, f1, 15000UL);
    EXPECT_EQ(core.snapshot().pm.state, ENV_WARMUP);
    EXPECT_EQ(core.snapshot().pm25Ug, 0);
    EXPECT_EQ(core.snapshot().diag.pmFrameCount, 1);
    EXPECT_EQ(core.getTrend1hCount(), 0);

    // At t = 31000 (30s elapsed), tick() transitions WARMUP -> WAIT (still not OK until new valid frame)
    core.tick(31000UL);
    EXPECT_EQ(core.snapshot().pm.state, ENV_WAIT);
    EXPECT_EQ(core.pmWarmupRemainSec(31000UL), 0);

    // First valid frame after warmup -> ENV_OK
    uint8_t f2[PMS5003_FRAME_LEN];
    makePms5003Frame(10, 20, 30, 14, 35, 50, f2);
    feedWholeFrame(drv, f2, 32000UL);
    EXPECT_EQ(core.snapshot().pm.state, ENV_OK);
    EXPECT_EQ(core.snapshot().pm25Ug, 35);
    EXPECT_EQ(core.snapshot().pm10Ug, 50);
    EXPECT_EQ(core.getTrend1hCount(), 1);

    // Sleep clears PM values and ignores incoming frames
    drv.setSleeping(true, 35000UL);
    EXPECT_EQ(core.snapshot().pm.state, ENV_SLEEPING);
    EXPECT_EQ(core.snapshot().pm25Ug, 0);
    EXPECT_EQ(core.snapshot().pm10Ug, 0);
    feedWholeFrame(drv, f2, 36000UL);
    EXPECT_EQ(core.snapshot().pm.state, ENV_SLEEPING);

    // Advance 2 minutes while sleeping -> no false stale
    core.tick(155000UL);
    EXPECT_EQ(core.snapshot().pm.state, ENV_SLEEPING);

    // Wake -> enters 30s warmup again without showing old PM values
    drv.setSleeping(false, 155000UL);
    EXPECT_EQ(core.snapshot().pm.state, ENV_WARMUP);
    EXPECT_EQ(core.snapshot().pm25Ug, 0);
    feedWholeFrame(drv, f2, 170000UL);
    EXPECT_EQ(core.snapshot().pm.state, ENV_WARMUP);

    // After 30s warmup (t = 186000), new valid frame restores ENV_OK with gap marker
    uint8_t f3[PMS5003_FRAME_LEN];
    makePms5003Frame(10, 20, 30, 20, 62, 88, f3);
    feedWholeFrame(drv, f3, 186000UL);
    EXPECT_EQ(core.snapshot().pm.state, ENV_OK);
    EXPECT_EQ(core.snapshot().pm25Ug, 62);
    EXPECT_EQ(core.snapshot().pm10Ug, 88);

    TrendSlot last{};
    EXPECT_TRUE(core.getTrend1hAt(core.getTrend1hCount() - 1, last));
    EXPECT_TRUE((last.validMask & TREND_VALID_PM) != 0);
    EXPECT_TRUE((last.validMask & TREND_GAP_BEFORE_PM) != 0);
    EXPECT_EQ(last.pm25Ug, 62);
    EXPECT_EQ(last.pm10Ug, 88);
}

static void testStaleFaultAndPmOnlyBacklog() {
    EnvCore core;
    core.init(0, 5000UL, 3);
    Pms5003Driver drv;
    drv.init(core, 0UL);

    uint8_t good[PMS5003_FRAME_LEN];
    uint8_t bad[PMS5003_FRAME_LEN];
    makePms5003Frame(5, 10, 15, 8, 19, 27, good);
    makePms5003Frame(5, 10, 15, 8, 19, 27, bad);
    bad[31] ^= 0xFFu;

    // Warmup done -> ingest good frame (SCD40 remains WAIT/invalid)
    feedWholeFrame(drv, good, 30000UL);
    EXPECT_EQ(core.snapshot().pm.state, ENV_OK);
    EXPECT_EQ(core.snapshot().co2.state, ENV_WAIT);

    // PM-only backlog ingest (SCD40 invalid -> CO2/TRH bits cleared and zeroed)
    env_backlog::EnvBacklogManager backlog;
    const EnvSnapshot& es = core.snapshot();
    uint8_t st = ps_proto::ENV_STATUS_PM_VALID;
    EXPECT_TRUE(backlog.ingestMeasurement(820000000UL, true, st, es.pm25Ug, es.pm10Ug, 0, 0, 0));
    EXPECT_EQ(backlog.hotCount(), 1);

    // 15s without valid frame -> ENV_STALE
    core.tick(44999UL);
    EXPECT_EQ(core.snapshot().pm.state, ENV_OK);
    core.tick(45000UL);
    EXPECT_EQ(core.snapshot().pm.state, ENV_STALE);

    // 3 consecutive bad frames -> ENV_FAULT
    feedWholeFrame(drv, bad, 46000UL);
    feedWholeFrame(drv, bad, 47000UL);
    feedWholeFrame(drv, bad, 48000UL);
    EXPECT_EQ(core.snapshot().pm.state, ENV_FAULT);
    EXPECT_EQ(core.snapshot().diag.pmCrcErrCount, 3);

    // Recovery on valid frame
    feedWholeFrame(drv, good, 49000UL);
    EXPECT_EQ(core.snapshot().pm.state, ENV_OK);
    EXPECT_EQ(core.snapshot().pm.consecutiveFail, 0);
}

int main() {
    testFrameParsingAtmosphericFields();
    testStreamParserResyncAndTimeout();
    testWarmupSleepAndRecoveryGaps();
    testStaleFaultAndPmOnlyBacklog();

    if (g_failures == 0) {
        printf("[PASS] All 4 pms5003 replay test suites passed!\n");
        return 0;
    }
    fprintf(stderr, "[FAIL] %d assertion(s) failed.\n", g_failures);
    return 1;
}
