#include "../src/env_core.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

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

static void makeScd40Frame(uint16_t co2, uint16_t rawT, uint16_t rawRh, uint8_t out[9]) {
    out[0] = (uint8_t)(co2 >> 8);
    out[1] = (uint8_t)(co2 & 0xFF);
    out[2] = scd40Crc8(&out[0], 2);
    out[3] = (uint8_t)(rawT >> 8);
    out[4] = (uint8_t)(rawT & 0xFF);
    out[5] = scd40Crc8(&out[3], 2);
    out[6] = (uint8_t)(rawRh >> 8);
    out[7] = (uint8_t)(rawRh & 0xFF);
    out[8] = scd40Crc8(&out[6], 2);
}

static void testCrc8DatasheetVector() {
    const uint8_t vec[2] = { 0xBE, 0xEF };
    EXPECT_EQ(scd40Crc8(vec, 2), 0x92);
}

static void testDataReadyParsing() {
    uint8_t raw[3];
    bool ready = false;

    // Lower 11 bits == 0 -> not ready
    raw[0] = 0x80; raw[1] = 0x00; raw[2] = scd40Crc8(raw, 2);
    EXPECT_TRUE(scd40ParseDataReady(raw, ready));
    EXPECT_TRUE(!ready);

    // Lower 11 bits != 0 -> ready
    raw[0] = 0x80; raw[1] = 0x06; raw[2] = scd40Crc8(raw, 2);
    EXPECT_TRUE(scd40ParseDataReady(raw, ready));
    EXPECT_TRUE(ready);

    // Corrupt CRC8
    raw[2] ^= 0xFF;
    EXPECT_TRUE(!scd40ParseDataReady(raw, ready));
    EXPECT_TRUE(!ready);
}

static void testMeasurementDecodingAndNegTemp() {
    uint8_t frame[9];
    Scd40Sample s{};

    // Datasheet example: 500 ppm, 25.0 C (0x6667), 37.0 %RH (0x5EB9)
    makeScd40Frame(500, 0x6667, 0x5EB9, frame);
    EXPECT_TRUE(scd40ParseMeasurement(frame, s));
    EXPECT_EQ(s.co2Ppm, 500);
    EXPECT_EQ(s.tempX10, 250);
    EXPECT_EQ(s.humiX10, 370);

    // Negative temperature: 650 ppm, -3.5 C (rawT=15541), 45.6 %RH (rawRh=29884)
    makeScd40Frame(650, 15541, 29884, frame);
    EXPECT_TRUE(scd40ParseMeasurement(frame, s));
    EXPECT_EQ(s.co2Ppm, 650);
    EXPECT_EQ(s.tempX10, -35);
    EXPECT_EQ(s.humiX10, 456);

    // Zero CO2 must be rejected even with valid CRC
    makeScd40Frame(0, 0x6667, 0x5EB9, frame);
    EXPECT_TRUE(!scd40ParseMeasurement(frame, s));

    // Corrupt CRC on each of the 3 words
    makeScd40Frame(700, 0x6667, 0x5EB9, frame);
    frame[2] ^= 0x01;
    EXPECT_TRUE(!scd40ParseMeasurement(frame, s));

    makeScd40Frame(700, 0x6667, 0x5EB9, frame);
    frame[5] ^= 0x01;
    EXPECT_TRUE(!scd40ParseMeasurement(frame, s));

    makeScd40Frame(700, 0x6667, 0x5EB9, frame);
    frame[8] ^= 0x01;
    EXPECT_TRUE(!scd40ParseMeasurement(frame, s));
}

static void testDynamicTimeout5sAnd30s() {
    EnvCore core;
    core.init(0, 5000UL, 3);
    EXPECT_EQ(core.snapshot().co2.state, ENV_WAIT);
    EXPECT_TRUE(!core.snapshot().demoMode);

    uint8_t good[9], bad[9];
    makeScd40Frame(620, 0x6667, 0x5EB9, good);
    makeScd40Frame(620, 0x6667, 0x5EB9, bad);
    bad[2] ^= 0x55;

    EXPECT_TRUE(core.ingestScd40Raw(good, 5000UL));
    EXPECT_EQ(core.snapshot().co2.state, ENV_OK);
    EXPECT_EQ(core.snapshot().co2.lastValidMs, 5000UL);

    // Bad CRC at t=15000 must NOT refresh lastValidMs
    EXPECT_TRUE(!core.ingestScd40Raw(bad, 15000UL));
    EXPECT_EQ(core.snapshot().co2.lastValidMs, 5000UL);
    EXPECT_EQ(core.snapshot().diag.crcErrCount, 1);

    core.tick(19999UL);
    EXPECT_EQ(core.snapshot().co2.state, ENV_OK);

    // At t=20000 (15s since lastValidMs=5000), dynamic timeout triggers STALE
    core.tick(20000UL);
    EXPECT_EQ(core.snapshot().co2.state, ENV_STALE);
    EXPECT_EQ(core.snapshot().trH.state, ENV_STALE);

    // Switch to 30s low-power period -> 90s timeout
    core.setPeriodMs(30000UL);
    EXPECT_TRUE(core.ingestScd40Raw(good, 30000UL));
    EXPECT_EQ(core.snapshot().co2.state, ENV_OK);

    core.tick(119999UL);
    EXPECT_EQ(core.snapshot().co2.state, ENV_OK);

    core.tick(120000UL);
    EXPECT_EQ(core.snapshot().co2.state, ENV_STALE);
}

static void testFaultRecoveryAndTrendGaps() {
    EnvCore core;
    core.init(0, 5000UL, 3);
    core.setBusProbeResult(true, true);

    uint8_t f1[9], f2[9];
    makeScd40Frame(500, 0x6667, 0x5EB9, f1);
    makeScd40Frame(820, 0x6667, 0x5EB9, f2);

    EXPECT_TRUE(core.ingestScd40Raw(f1, 5000UL));
    EXPECT_EQ(core.getTrend1hCount(), 1);

    // 3 consecutive NACKs -> FAULT
    core.reportScd40BusError(10000UL);
    EXPECT_EQ(core.snapshot().co2.state, ENV_OK);
    core.reportScd40BusError(11000UL);
    EXPECT_EQ(core.snapshot().co2.state, ENV_OK);
    core.reportScd40BusError(12000UL);
    EXPECT_EQ(core.snapshot().co2.state, ENV_FAULT);
    EXPECT_EQ(core.snapshot().diag.i2cNackCount, 3);

    // Tick past 2 one-minute buckets -> 1h trend must record gap slot (validMask == 0)
    core.tick(5000UL + TREND_1H_BUCKET_MS * 2UL);
    EXPECT_EQ(core.getTrend1hCount(), 2);

    TrendSlot slot{};
    EXPECT_TRUE(core.getTrend1hAt(0, slot));
    EXPECT_EQ(slot.validMask, TREND_VALID_CO2 | TREND_VALID_TRH);
    EXPECT_EQ(slot.co2Ppm, 500);

    EXPECT_TRUE(core.getTrend1hAt(1, slot));
    EXPECT_EQ(slot.validMask, 0);

    // Recovery with fresh valid frame
    core.reportScd40Recover();
    EXPECT_TRUE(core.ingestScd40Raw(f2, 5000UL + TREND_1H_BUCKET_MS * 2UL + 5000UL));
    EXPECT_EQ(core.snapshot().co2.state, ENV_OK);
    EXPECT_EQ(core.snapshot().co2.consecutiveFail, 0);
    EXPECT_EQ(core.getTrend1hCount(), 3);

    EXPECT_TRUE(core.getTrend1hAt(2, slot));
    EXPECT_EQ(slot.validMask, TREND_VALID_CO2 | TREND_VALID_TRH);
    EXPECT_EQ(slot.co2Ppm, 820);
}

static void testSleepModeNoFalseStale() {
    EnvCore core;
    core.init(0, 5000UL, 3);
    core.setScd40Sleeping(true, 1000UL);
    EXPECT_EQ(core.snapshot().co2.state, ENV_SLEEPING);

    core.tick(3600000UL);
    EXPECT_EQ(core.snapshot().co2.state, ENV_SLEEPING);

    core.setScd40Sleeping(false, 3601000UL);
    EXPECT_EQ(core.snapshot().co2.state, ENV_WAIT);
}

static void test1hRingWraparound() {
    EnvCore core;
    core.init(0, 5000UL, 3);

    uint8_t f[9];
    uint32_t t = 5000UL;
    for (uint16_t i = 0; i < 75; i++) {
        makeScd40Frame((uint16_t)(400 + i * 10), 0x6667, 0x5EB9, f);
        EXPECT_TRUE(core.ingestScd40Raw(f, t));
        t += TREND_1H_BUCKET_MS;
    }
    EXPECT_EQ(core.getTrend1hCount(), TREND_1H_LEN);

    TrendSlot slot{};
    // 75 pushed, capacity 60 -> oldest is index 15 (400 + 150 = 550), newest is index 74 (400 + 740 = 1140)
    EXPECT_TRUE(core.getTrend1hAt(0, slot));
    EXPECT_EQ(slot.co2Ppm, 550);

    EXPECT_TRUE(core.getTrend1hAt(TREND_1H_LEN - 1, slot));
    EXPECT_EQ(slot.co2Ppm, 1140);
}

static void test8hBucketAggregationAndWraparound() {
    EnvCore core;
    core.init(0, 5000UL, 3);
    EXPECT_EQ(core.getTrend8hCount(), 0);

    uint8_t f1[9], f2[9];
    makeScd40Frame(500, 0x6667, 0x5EB9, f1);
    makeScd40Frame(700, 0x6667, 0x5EB9, f2);

    // Same 5-min bucket -> live preview shows average (600 ppm)
    EXPECT_TRUE(core.ingestScd40Raw(f1, 1000UL));
    EXPECT_TRUE(core.ingestScd40Raw(f2, 6000UL));
    EXPECT_EQ(core.getTrend8hCount(), 1);

    TrendSlot slot{};
    EXPECT_TRUE(core.getTrend8hAt(0, slot));
    EXPECT_EQ(slot.co2Ppm, 600);
    EXPECT_EQ(slot.validMask, (uint8_t)(TREND_VALID_CO2 | TREND_VALID_TRH));

    // Advance 2 buckets (10 min) with no samples -> bucket 0 archived (600), bucket 1 is empty gap (validMask=0)
    core.tick(1000UL + TREND_8H_BUCKET_MS * 2UL);
    EXPECT_EQ(core.getTrend8hCount(), 2);
    EXPECT_TRUE(core.getTrend8hAt(0, slot));
    EXPECT_EQ(slot.co2Ppm, 600);
    EXPECT_TRUE(core.getTrend8hAt(1, slot));
    EXPECT_EQ(slot.validMask, 0);

    // Push 100 buckets (>96) to verify pure-SRAM ring wraparound
    uint32_t t = 1000UL + TREND_8H_BUCKET_MS * 2UL;
    for (uint16_t b = 0; b < 100; b++) {
        uint8_t f[9];
        makeScd40Frame((uint16_t)(400 + b * 10), 0x6667, 0x5EB9, f);
        EXPECT_TRUE(core.ingestScd40Raw(f, t));
        t += TREND_8H_BUCKET_MS;
    }
    EXPECT_EQ(core.getTrend8hCount(), TREND_8H_LEN);
    EXPECT_TRUE(core.getTrend8hAt(TREND_8H_LEN - 1, slot));
    EXPECT_EQ(slot.co2Ppm, 400 + 99 * 10);
}

int main() {
    testCrc8DatasheetVector();
    testDataReadyParsing();
    testMeasurementDecodingAndNegTemp();
    testDynamicTimeout5sAnd30s();
    testFaultRecoveryAndTrendGaps();
    testSleepModeNoFalseStale();
    test1hRingWraparound();
    test8hBucketAggregationAndWraparound();

    if (g_failures == 0) {
        printf("[PASS] All 8 env_core replay test suites passed!\n");
        return 0;
    }
    fprintf(stderr, "[FAIL] %d assertion(s) failed.\n", g_failures);
    return 1;
}
