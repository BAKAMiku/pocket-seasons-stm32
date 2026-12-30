#include "../src/scd40_driver.h"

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

struct MockBus {
    uint16_t lastCmd = 0;
    uint32_t startCount = 0;
    uint32_t stopCount = 0;
    uint32_t readyQueries = 0;
    uint32_t measReads = 0;
    bool     ackScd40 = true;
    bool     (*readyHook)(uint32_t queryIdx, uint32_t startCount) = nullptr;
    void     (*measHook)(uint32_t readIdx, uint32_t startCount, uint8_t out[9]) = nullptr;

    void reset() {
        lastCmd = 0;
        startCount = 0;
        stopCount = 0;
        readyQueries = 0;
        measReads = 0;
        ackScd40 = true;
        readyHook = nullptr;
        measHook = nullptr;
    }
};

static MockBus g_bus;

static void makeFrame(uint16_t co2, uint16_t rawT, uint16_t rawRh, uint8_t out[9]) {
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

// Host mock implementation of SoftI2c
SoftI2c::SoftI2c(uint32_t sdaPin, uint32_t sclPin, uint16_t halfPeriodUs)
    : sdaPin_(sdaPin), sclPin_(sclPin), halfUs_(halfPeriodUs) {}

void SoftI2c::begin() {}
void SoftI2c::recover() {}
bool SoftI2c::probeReadOnly(uint8_t addr7) { (void)addr7; return true; }
bool SoftI2c::probeWritePing(uint8_t addr7) {
    return (addr7 == Scd40Driver::ADDR_SCD40) ? g_bus.ackScd40 : true;
}

bool SoftI2c::writeBytes(uint8_t addr7, const uint8_t* data, size_t len) {
    if (addr7 != Scd40Driver::ADDR_SCD40 || !g_bus.ackScd40 || len != 2) return false;
    g_bus.lastCmd = ((uint16_t)data[0] << 8) | data[1];
    if (g_bus.lastCmd == 0x21B1u) g_bus.startCount++;
    if (g_bus.lastCmd == 0x3F86u) g_bus.stopCount++;
    if (g_bus.lastCmd == 0xE4B8u) g_bus.readyQueries++;
    return true;
}

bool SoftI2c::readBytes(uint8_t addr7, uint8_t* buf, size_t len) {
    if (addr7 != Scd40Driver::ADDR_SCD40 || !g_bus.ackScd40) return false;
    if (g_bus.lastCmd == 0xE4B8u && len == 3) {
        bool ready = g_bus.readyHook ? g_bus.readyHook(g_bus.readyQueries, g_bus.startCount) : false;
        buf[0] = 0x80;
        buf[1] = ready ? 0x06 : 0x00;
        buf[2] = scd40Crc8(buf, 2);
        return true;
    }
    if (g_bus.lastCmd == 0xEC05u && len == 9) {
        g_bus.measReads++;
        if (g_bus.measHook) {
            g_bus.measHook(g_bus.measReads, g_bus.startCount, buf);
        } else {
            makeFrame(650, 0x6667, 0x5EB9, buf);
        }
        return true;
    }
    return false;
}

// P1-1-01: I2C always ACKs, ready CRC valid, never ready for 120s -> rate-limited recoveries
static void testNeverReadyTriggersRateLimitedRecovery() {
    g_bus.reset();
    Scd40Driver drv;
    drv.init(0);

    for (uint32_t t = 0; t <= 120000UL; t += 10UL) {
        drv.poll(t);
    }

    const EnvSnapshot& s = drv.snapshot();
    EXPECT_TRUE(s.diag.recoverCount >= 3 && s.diag.recoverCount <= 6);
    EXPECT_TRUE(g_bus.startCount >= 4 && g_bus.startCount <= 7);
    EXPECT_EQ(s.co2.state, ENV_WAIT);
}

// P1-1-02: 5th query returns 1 good sample, then never ready for 120s
static void testStaleAt15sThenRecoversWithoutFalseOk() {
    g_bus.reset();
    g_bus.readyHook = [](uint32_t q, uint32_t) -> bool { return q == 5U; };
    g_bus.measHook  = [](uint32_t, uint32_t, uint8_t out[9]) {
        makeFrame(720, 0x6667, 0x5EB9, out);
    };

    Scd40Driver drv;
    drv.init(0);

    uint32_t validAtMs = 0;
    uint32_t staleAtMs = 0;
    uint32_t firstRecoverAtMs = 0;

    for (uint32_t t = 0; t <= 120000UL; t += 10UL) {
        drv.poll(t);
        const EnvSnapshot& s = drv.snapshot();
        if (validAtMs == 0 && s.co2.state == ENV_OK) {
            validAtMs = t;
        }
        if (validAtMs != 0 && staleAtMs == 0 && s.co2.state == ENV_STALE) {
            staleAtMs = t;
        }
        if (firstRecoverAtMs == 0 && s.diag.recoverCount > 0) {
            firstRecoverAtMs = t;
        }
        if (staleAtMs != 0) {
            // Without any new good sample, state must never flip back to ENV_OK
            EXPECT_TRUE(s.co2.state != ENV_OK);
        }
    }

    EXPECT_TRUE(validAtMs > 0);
    EXPECT_EQ(staleAtMs - validAtMs, 15000UL);
    EXPECT_TRUE(firstRecoverAtMs > staleAtMs);
    EXPECT_TRUE(drv.snapshot().diag.recoverCount >= 3);
    EXPECT_TRUE(g_bus.startCount >= 4);
    EXPECT_EQ(drv.snapshot().co2.state, ENV_STALE);
}

// P1-1-03: Normal 5s wait & planned sleep do not restart; bad CRC/zero CO2 do not renew;
// first valid sample after recovery restores ENV_OK.
static void testNormalSleepAndBadSamplesDuringRecovery() {
    // (a) Normal 5s periodic sampling over 60s -> 0 recoveries
    g_bus.reset();
    g_bus.readyHook = [](uint32_t q, uint32_t) -> bool { return (q % 5U) == 0U; };
    g_bus.measHook  = [](uint32_t, uint32_t, uint8_t out[9]) {
        makeFrame(600, 0x6667, 0x5EB9, out);
    };
    {
        Scd40Driver drv;
        drv.init(0);
        for (uint32_t t = 0; t <= 60000UL; t += 10UL) {
            drv.poll(t);
        }
        EXPECT_EQ(drv.snapshot().diag.recoverCount, 0);
        EXPECT_EQ(g_bus.startCount, 1);
        EXPECT_EQ(drv.snapshot().co2.state, ENV_OK);
    }

    // (b) Planned sleep over 120s -> 0 recoveries, stays ENV_SLEEPING
    g_bus.reset();
    {
        Scd40Driver drv;
        drv.init(0);
        for (uint32_t t = 0; t <= 3000UL; t += 10UL) {
            drv.poll(t);
        }
        drv.setSleeping(true, 3000UL);
        for (uint32_t t = 3010UL; t <= 120000UL; t += 10UL) {
            drv.poll(t);
        }
        EXPECT_EQ(drv.snapshot().diag.recoverCount, 0);
        EXPECT_EQ(drv.snapshot().co2.state, ENV_SLEEPING);
    }

    // (c) Recovery delivers bad CRC, then zero CO2, then valid sample -> restores OK only on valid
    g_bus.reset();
    g_bus.readyHook = [](uint32_t q, uint32_t starts) -> bool {
        if (starts == 1U) return q == 5U;          // initial good sample, then stall
        return (starts >= 2U) && ((q % 5U) == 0U); // after recovery, emit samples
    };
    g_bus.measHook = [](uint32_t r, uint32_t, uint8_t out[9]) {
        if (r == 1U) {
            makeFrame(640, 0x6667, 0x5EB9, out);
        } else if (r == 2U) {
            makeFrame(700, 0x6667, 0x5EB9, out);
            out[2] ^= 0xFF; // bad CRC
        } else if (r == 3U) {
            makeFrame(0, 0x6667, 0x5EB9, out); // zero CO2
        } else {
            makeFrame(810, 0x6667, 0x5EB9, out); // valid recovery sample
        }
    };
    {
        Scd40Driver drv;
        drv.init(0);
        bool sawStale = false;
        bool sawBadWhileNotOk = false;
        bool sawRecoveredOk = false;
        for (uint32_t t = 0; t <= 60000UL; t += 10UL) {
            drv.poll(t);
            const EnvSnapshot& s = drv.snapshot();
            if (s.co2.state == ENV_STALE) sawStale = true;
            if (sawStale && !sawBadWhileNotOk &&
                s.diag.crcErrCount == 1 && s.diag.zeroCo2Count == 1) {
                EXPECT_TRUE(s.co2.state != ENV_OK);
                sawBadWhileNotOk = true;
            }
            if (sawBadWhileNotOk && s.co2.state == ENV_OK && s.co2Ppm == 810) {
                sawRecoveredOk = true;
            }
        }
        EXPECT_TRUE(sawStale);
        EXPECT_TRUE(sawBadWhileNotOk);
        EXPECT_TRUE(sawRecoveredOk);
        EXPECT_EQ(drv.snapshot().diag.crcErrCount, 1);
        EXPECT_EQ(drv.snapshot().diag.zeroCo2Count, 1);
        EXPECT_TRUE(drv.snapshot().diag.recoverCount >= 1);
    }
}

int main() {
    testNeverReadyTriggersRateLimitedRecovery();
    testStaleAt15sThenRecoversWithoutFalseOk();
    testNormalSleepAndBadSamplesDuringRecovery();

    if (g_failures == 0) {
        printf("[PASS] All 3 scd40_driver replay test suites passed!\n");
        return 0;
    }
    fprintf(stderr, "[FAIL] %d assertion(s) failed.\n", g_failures);
    return 1;
}
