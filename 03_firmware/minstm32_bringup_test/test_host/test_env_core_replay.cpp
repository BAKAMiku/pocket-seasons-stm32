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
    core.init(0, 5000UL, 3, 0UL, 0UL);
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
    EXPECT_EQ(slot.validMask,
              (uint8_t)(TREND_VALID_CO2 | TREND_VALID_TRH |
                        TREND_GAP_BEFORE_CO2 | TREND_GAP_BEFORE_TRH));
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
    core.init(0, 5000UL, 3, 0UL, 0UL);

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
    core.init(0, 5000UL, 3, 0UL, 0UL);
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

// P2-1-01: Adjacent buckets separated by a stale outage must preserve true averages
// and carry TREND_GAP_BEFORE_* so UI breaks the line instead of bridging the gap.
static void testAdjacentBucketGapBreaksLine() {
    EnvCore core;
    core.init(0, 5000UL, 3, 0UL, 0UL);

    uint8_t f700[9], f900[9];
    makeScd40Frame(700, 0x6667, 0x5EB9, f700);
    makeScd40Frame(900, 0x6667, 0x5EB9, f900);

    EXPECT_TRUE(core.ingestScd40Raw(f700, 1000UL));
    for (uint32_t t = 2000UL; t <= 300000UL; t += 1000UL) {
        core.tick(t);
    }
    EXPECT_EQ(core.snapshot().co2.state, ENV_STALE);

    // 8H adjacent bucket (t = 301000ms = 1000ms + 300000ms)
    EXPECT_TRUE(core.ingestScd40Raw(f900, 301000UL));
    EXPECT_EQ(core.getTrend8hCount(), 2);

    TrendSlot s0{}, s1{};
    EXPECT_TRUE(core.getTrend8hAt(0, s0));
    EXPECT_TRUE(core.getTrend8hAt(1, s1));
    EXPECT_EQ(s0.co2Ppm, 700);
    EXPECT_EQ(s0.validMask, (uint8_t)(TREND_VALID_CO2 | TREND_VALID_TRH));
    EXPECT_EQ(s1.co2Ppm, 900);
    EXPECT_EQ(s1.validMask,
              (uint8_t)(TREND_VALID_CO2 | TREND_VALID_TRH |
                        TREND_GAP_BEFORE_CO2 | TREND_GAP_BEFORE_TRH));

    // 1H: adjacent bucket gap (t=1000 -> tick past 15s -> t=61000)
    EnvCore core1h;
    core1h.init(0, 5000UL, 3, 0UL, 0UL);
    EXPECT_TRUE(core1h.ingestScd40Raw(f700, 1000UL));
    for (uint32_t t = 2000UL; t <= 60000UL; t += 1000UL) {
        core1h.tick(t);
    }
    EXPECT_EQ(core1h.snapshot().co2.state, ENV_STALE);
    EXPECT_TRUE(core1h.ingestScd40Raw(f900, 61000UL));
    EXPECT_EQ(core1h.getTrend1hCount(), 2);
    EXPECT_TRUE(core1h.getTrend1hAt(0, s0));
    EXPECT_TRUE(core1h.getTrend1hAt(1, s1));
    EXPECT_EQ(s0.co2Ppm, 700);
    EXPECT_EQ(s1.co2Ppm, 900);
    EXPECT_TRUE((s1.validMask & TREND_GAP_BEFORE_CO2) != 0);
    EXPECT_TRUE((s1.validMask & TREND_GAP_BEFORE_TRH) != 0);
}

// P2-1-02: Large single-step time jump (cap-1, cap, cap+1, and with remainder)
// must match step-by-step bucket ticks with zero stale points left behind.
static void testLargeTimeJumpMatchesSteppedTicks() {
    uint8_t f800[9], f550[9];
    makeScd40Frame(800, 0x6667, 0x5EB9, f800);
    makeScd40Frame(550, 0x6667, 0x5EB9, f550);

    const uint32_t jumps8h[] = { 95UL, 96UL, 97UL };
    const uint32_t rems[]    = { 0UL, 12345UL };

    for (uint32_t j : jumps8h) {
        for (uint32_t rem : rems) {
            EnvCore jumpCore, stepCore;
            jumpCore.init(0, 5000UL, 3, 0UL, 0UL);
            stepCore.init(0, 5000UL, 3, 0UL, 0UL);

            EXPECT_TRUE(jumpCore.ingestScd40Raw(f800, 1000UL));
            EXPECT_TRUE(stepCore.ingestScd40Raw(f800, 1000UL));

            uint32_t target = 1000UL + j * TREND_8H_BUCKET_MS + rem;
            jumpCore.tick(target);
            for (uint32_t s = 1; s <= j; s++) {
                stepCore.tick(1000UL + s * TREND_8H_BUCKET_MS);
            }
            if (rem > 0) {
                stepCore.tick(target);
            }

            EXPECT_EQ(jumpCore.getTrend8hCount(), stepCore.getTrend8hCount());
            uint8_t n = jumpCore.getTrend8hCount();
            uint8_t validCount = 0;
            for (uint8_t i = 0; i < n; i++) {
                TrendSlot a{}, b{};
                EXPECT_TRUE(jumpCore.getTrend8hAt(i, a));
                EXPECT_TRUE(stepCore.getTrend8hAt(i, b));
                EXPECT_EQ(a.validMask, b.validMask);
                EXPECT_EQ(a.co2Ppm, b.co2Ppm);
                if (a.validMask != 0) validCount++;
            }
            if (j > TREND_8H_LEN) {
                EXPECT_EQ(validCount, 0);
            } else {
                EXPECT_EQ(validCount, 1);
            }

            // Verify bucket boundary preserved: ingest near end of bucket vs next bucket
            uint32_t nextBoundary = 1000UL + (j + 1UL) * TREND_8H_BUCKET_MS;
            EXPECT_TRUE(jumpCore.ingestScd40Raw(f550, nextBoundary - 1000UL));
            EXPECT_TRUE(stepCore.ingestScd40Raw(f550, nextBoundary - 1000UL));
            jumpCore.tick(nextBoundary);
            stepCore.tick(nextBoundary);
            EXPECT_EQ(jumpCore.getTrend8hCount(), stepCore.getTrend8hCount());
            TrendSlot lastJ{}, lastS{};
            EXPECT_TRUE(jumpCore.getTrend8hAt(jumpCore.getTrend8hCount() - 1, lastJ));
            EXPECT_TRUE(stepCore.getTrend8hAt(stepCore.getTrend8hCount() - 1, lastS));
            EXPECT_EQ(lastJ.co2Ppm, lastS.co2Ppm);
            EXPECT_EQ(lastJ.validMask, lastS.validMask);
        }
    }

    // Same check for 1H cap+1 (61 buckets + remainder)
    EnvCore c1h;
    c1h.init(0, 5000UL, 3, 0UL, 0UL);
    EXPECT_TRUE(c1h.ingestScd40Raw(f800, 1000UL));
    c1h.tick(1000UL + 61UL * TREND_1H_BUCKET_MS + 7777UL);
    EXPECT_EQ(c1h.getTrend1hCount(), TREND_1H_LEN);
    for (uint8_t i = 0; i < TREND_1H_LEN; i++) {
        TrendSlot s{};
        EXPECT_TRUE(c1h.getTrend1hAt(i, s));
        EXPECT_EQ(s.validMask, 0);
    }
}

// P2-1-03: 48-hour continuous simulation across 32-bit millis() wraparound
static void test48hWraparoundRegression() {
    EnvCore core;
    uint32_t t0 = 0xFFF00000UL;
    core.init(t0, 5000UL, 3, 0UL, 0UL);

    uint8_t f[9];
    constexpr uint32_t totalSamples = 48UL * 3600UL / 5UL; // 34,560 samples
    for (uint32_t i = 0; i < totalSamples; i++) {
        uint32_t now = t0 + i * 5000UL;
        uint16_t co2 = (uint16_t)(400U + (i / 60U) * 2U); // monotonically increasing per 5-min bucket
        makeScd40Frame(co2, 0x6667, 0x5EB9, f);
        EXPECT_TRUE(core.ingestScd40Raw(f, now));

        if (i % 60U == 0U || i == totalSamples - 1U) {
            uint8_t cnt8 = core.getTrend8hCount();
            EXPECT_TRUE(cnt8 >= 1 && cnt8 <= TREND_8H_LEN);
            uint16_t prevCo2 = 0;
            for (uint8_t k = 0; k < cnt8; k++) {
                TrendSlot s{};
                EXPECT_TRUE(core.getTrend8hAt(k, s));
                EXPECT_EQ(s.validMask, (uint8_t)(TREND_VALID_CO2 | TREND_VALID_TRH));
                EXPECT_TRUE(s.co2Ppm >= prevCo2);
                prevCo2 = s.co2Ppm;
            }
            uint8_t cnt1 = core.getTrend1hCount();
            EXPECT_TRUE(cnt1 >= 1 && cnt1 <= TREND_1H_LEN);
        }
    }
}

// P2-1-04: Negative temp rounding, bad CRC / zero CO2 exclusion, empty bucket,
// and exact live-vs-archived mean equality.
static void testNegTempBadSamplesAndArchiveParity() {
    EnvCore core;
    core.init(0, 5000UL, 3, 0UL, 0UL);

    uint8_t neg1[9], neg2[9], badCrc[9], zeroCo2[9];
    // -3.5 C (rawT=15541 -> -35), -3.4 C (rawT=15579 -> -34) -> mean = -34.5 -> rounds to -35
    makeScd40Frame(501, 15541, 29884, neg1);
    makeScd40Frame(502, 15579, 29885, neg2);
    makeScd40Frame(999, 0x6667, 0x5EB9, badCrc);
    badCrc[2] ^= 0xFF;
    makeScd40Frame(0, 0x6667, 0x5EB9, zeroCo2);

    EXPECT_TRUE(core.ingestScd40Raw(neg1, 1000UL));
    EXPECT_TRUE(!core.ingestScd40Raw(badCrc, 2000UL));
    EXPECT_TRUE(!core.ingestScd40Raw(zeroCo2, 3000UL));
    EXPECT_TRUE(core.ingestScd40Raw(neg2, 4000UL));

    TrendSlot live1h{}, live8h{};
    EXPECT_TRUE(core.getTrend1hAt(0, live1h));
    EXPECT_TRUE(core.getTrend8hAt(0, live8h));
    EXPECT_EQ(live1h.co2Ppm, 502);   // (501+502+1)/2 = 502
    EXPECT_EQ(live1h.tempX10, -35);  // (-35 + -34 - 1)/2 = -35
    EXPECT_EQ(live8h.co2Ppm, 502);
    EXPECT_EQ(live8h.tempX10, -35);

    // Advance past 1 bucket + 1 empty bucket
    core.tick(1000UL + TREND_1H_BUCKET_MS * 2UL);
    TrendSlot arch1h{}, empty1h{};
    EXPECT_TRUE(core.getTrend1hAt(0, arch1h));
    EXPECT_TRUE(core.getTrend1hAt(1, empty1h));
    EXPECT_EQ(arch1h.co2Ppm, live1h.co2Ppm);
    EXPECT_EQ(arch1h.tempX10, live1h.tempX10);
    EXPECT_EQ(arch1h.humiX10, live1h.humiX10);
    EXPECT_EQ(arch1h.validMask, live1h.validMask);
    EXPECT_EQ(empty1h.validMask, 0);

    core.tick(1000UL + TREND_8H_BUCKET_MS * 2UL);
    TrendSlot arch8h{}, empty8h{};
    EXPECT_TRUE(core.getTrend8hAt(0, arch8h));
    EXPECT_TRUE(core.getTrend8hAt(1, empty8h));
    EXPECT_EQ(arch8h.co2Ppm, live8h.co2Ppm);
    EXPECT_EQ(arch8h.tempX10, live8h.tempX10);
    EXPECT_EQ(arch8h.humiX10, live8h.humiX10);
    EXPECT_EQ(arch8h.validMask, live8h.validMask);
    EXPECT_EQ(empty8h.validMask, 0);
}

// Post-boot stabilization gates (CO2: 1 min, TRH: 3 min):
// - Live snapshot CO2/temp/humi update immediately for P6 numeric cards
// - isCo2PublishReady() stays false for < 60s; isTrhPublishReady() stays false for < 180s
// - 1H/8H trend slots exclude CO2 for < 60s and TRH for < 180s
// - After respective warmups, CO2 & TRH enter 1H/8H trends cleanly (no false gap), and subsequent real faults still set gap flags
static void testTrhBootWarmup3MinGate() {
    EnvCore core;
    const uint32_t t0 = 0xFFFF0000UL; // also tests 32-bit millis() wraparound across 3 min
    core.init(t0, 5000UL, 3);         // defaults: TRH_WARMUP_MS=180000, CO2_WARMUP_MS=60000

    EXPECT_EQ(CO2_WARMUP_MS, 60000UL);
    EXPECT_EQ(TRH_WARMUP_MS, 180000UL);
    EXPECT_TRUE(!core.isCo2PublishReady(t0));
    EXPECT_EQ(core.co2WarmupRemainSec(t0), 60);
    EXPECT_TRUE(!core.isTrhPublishReady(t0));
    EXPECT_EQ(core.trhWarmupRemainSec(t0), 180);

    uint8_t fWarm[9], fReady[9], fAfterGap[9];
    makeScd40Frame(520, 0x6667, 0x5EB9, fWarm);      // 25.0 C, 37.0 %RH
    makeScd40Frame(540, 0x6667, 0x5EB9, fReady);     // 25.0 C, 37.0 %RH
    makeScd40Frame(560, 0x6667, 0x5EB9, fAfterGap);

    // Phase 1 (< 60s): neither CO2 nor TRH enters trend/publish, but live cards update
    EXPECT_TRUE(core.ingestScd40Raw(fWarm, t0 + 5000UL));
    EXPECT_TRUE(core.ingestScd40Raw(fWarm, t0 + 55000UL));
    EXPECT_EQ(core.snapshot().co2.state, ENV_OK);
    EXPECT_EQ(core.snapshot().co2Ppm, 520);
    EXPECT_EQ(core.snapshot().trH.state, ENV_OK);
    EXPECT_EQ(core.snapshot().tempX10, 250);
    EXPECT_TRUE(!core.isCo2PublishReady(t0 + 55000UL));
    EXPECT_TRUE(!core.isTrhPublishReady(t0 + 55000UL));
    EXPECT_EQ(core.getTrend1hCount(), 0);
    EXPECT_EQ(core.getTrend8hCount(), 0);

    // Phase 2 (60s..179s): CO2 ready, TRH still gated (continuous 5s sampling)
    EXPECT_TRUE(core.isCo2PublishReady(t0 + CO2_WARMUP_MS));
    EXPECT_EQ(core.co2WarmupRemainSec(t0 + CO2_WARMUP_MS), 0);
    for (uint32_t off = 65000UL; off <= 175000UL; off += 5000UL) {
        uint32_t now = t0 + off;
        EXPECT_TRUE(core.ingestScd40Raw(fWarm, now));
        EXPECT_TRUE(core.isCo2PublishReady(now));
        EXPECT_TRUE(!core.isTrhPublishReady(now));
    }

    // All 1H/8H slots recorded during 60s..179s must have CO2 only (no false gap), NO TRH
    uint8_t cnt1h = core.getTrend1hCount();
    EXPECT_TRUE(cnt1h >= 2);
    for (uint8_t i = 0; i < cnt1h; i++) {
        TrendSlot s{};
        EXPECT_TRUE(core.getTrend1hAt(i, s));
        EXPECT_TRUE((s.validMask & TREND_VALID_CO2) != 0);
        EXPECT_TRUE((s.validMask & TREND_GAP_BEFORE_CO2) == 0);
        EXPECT_TRUE((s.validMask & TREND_VALID_TRH) == 0);
    }
    TrendSlot s8{};
    EXPECT_TRUE(core.getTrend8hAt(0, s8));
    EXPECT_TRUE((s8.validMask & TREND_VALID_CO2) != 0);
    EXPECT_TRUE((s8.validMask & TREND_GAP_BEFORE_CO2) == 0);
    EXPECT_TRUE((s8.validMask & TREND_VALID_TRH) == 0);

    // Phase 3 (>= 180s): TRH gate opens
    uint32_t tReady = t0 + TRH_WARMUP_MS;
    EXPECT_TRUE(core.isTrhPublishReady(tReady));
    EXPECT_EQ(core.trhWarmupRemainSec(tReady), 0);

    EXPECT_TRUE(core.ingestScd40Raw(fReady, tReady + 5000UL));
    TrendSlot s1Ready{}, s8Ready{};
    EXPECT_TRUE(core.getTrend1hAt(core.getTrend1hCount() - 1, s1Ready));
    EXPECT_TRUE((s1Ready.validMask & TREND_VALID_TRH) != 0);
    EXPECT_TRUE((s1Ready.validMask & TREND_GAP_BEFORE_TRH) == 0);
    EXPECT_EQ(s1Ready.tempX10, 250);
    EXPECT_EQ(s1Ready.humiX10, 370);

    EXPECT_TRUE(core.getTrend8hAt(core.getTrend8hCount() - 1, s8Ready));
    EXPECT_TRUE((s8Ready.validMask & TREND_VALID_TRH) != 0);
    EXPECT_TRUE((s8Ready.validMask & TREND_GAP_BEFORE_TRH) == 0);

    // After warmups, a real stale outage still produces TREND_GAP_BEFORE_CO2 and TREND_GAP_BEFORE_TRH
    uint32_t tStale = tReady + 5000UL + TREND_1H_BUCKET_MS;
    core.tick(tStale);
    EXPECT_EQ(core.snapshot().co2.state, ENV_STALE);
    EXPECT_EQ(core.snapshot().trH.state, ENV_STALE);
    EXPECT_TRUE(core.ingestScd40Raw(fAfterGap, tStale + 5000UL));
    TrendSlot s1Gap{};
    EXPECT_TRUE(core.getTrend1hAt(core.getTrend1hCount() - 1, s1Gap));
    EXPECT_TRUE((s1Gap.validMask & TREND_VALID_CO2) != 0);
    EXPECT_TRUE((s1Gap.validMask & TREND_GAP_BEFORE_CO2) != 0);
    EXPECT_TRUE((s1Gap.validMask & TREND_VALID_TRH) != 0);
    EXPECT_TRUE((s1Gap.validMask & TREND_GAP_BEFORE_TRH) != 0);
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
    testAdjacentBucketGapBreaksLine();
    testLargeTimeJumpMatchesSteppedTicks();
    test48hWraparoundRegression();
    testNegTempBadSamplesAndArchiveParity();
    testTrhBootWarmup3MinGate();

    if (g_failures == 0) {
        printf("[PASS] All 13 env_core replay test suites passed!\n");
        return 0;
    }
    fprintf(stderr, "[FAIL] %d assertion(s) failed.\n", g_failures);
    return 1;
}
