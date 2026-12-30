#include "env_core.h"

#include <string.h>

namespace env_core {

uint8_t scd40Crc8(const uint8_t* data, size_t len) {
    uint8_t crc = 0xFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (uint8_t bit = 0; bit < 8; bit++) {
            if (crc & 0x80u) {
                crc = (uint8_t)((crc << 1) ^ 0x31u);
            } else {
                crc = (uint8_t)(crc << 1);
            }
        }
    }
    return crc;
}

bool scd40ParseDataReady(const uint8_t raw[3], bool& outReady) {
    outReady = false;
    if (!raw) return false;
    if (scd40Crc8(raw, 2) != raw[2]) {
        return false;
    }
    uint16_t word = ((uint16_t)raw[0] << 8) | raw[1];
    outReady = ((word & 0x07FFu) != 0u);
    return true;
}

bool scd40ParseMeasurement(const uint8_t raw[9], Scd40Sample& outSample) {
    if (!raw) return false;
    if (scd40Crc8(&raw[0], 2) != raw[2]) return false;
    if (scd40Crc8(&raw[3], 2) != raw[5]) return false;
    if (scd40Crc8(&raw[6], 2) != raw[8]) return false;

    uint16_t co2   = ((uint16_t)raw[0] << 8) | raw[1];
    uint16_t rawT  = ((uint16_t)raw[3] << 8) | raw[4];
    uint16_t rawRh = ((uint16_t)raw[6] << 8) | raw[7];

    // Datasheet & manual: CO2 == 0 is invalid and must not be published
    if (co2 == 0u) {
        return false;
    }

    // T = -45 + 175 * rawT / 65535 -> 0.1 C fixed-point with rounding
    int32_t tScaled = ((int32_t)rawT * 1750 + 32767) / 65535;
    int32_t tempX10 = -450 + tScaled;
    if (tempX10 < -450) tempX10 = -450;
    if (tempX10 > 1300) tempX10 = 1300;

    // RH = 100 * rawRh / 65535 -> 0.1 %RH fixed-point with rounding
    uint32_t rhScaled = ((uint32_t)rawRh * 1000UL + 32767UL) / 65535UL;
    if (rhScaled > 1000UL) rhScaled = 1000UL;

    outSample.co2Ppm  = co2;
    outSample.tempX10 = (int16_t)tempX10;
    outSample.humiX10 = (uint16_t)rhScaled;
    return true;
}

const char* stateLabel(EnvState st) {
    switch (st) {
        case ENV_WARMUP:   return "WARM";
        case ENV_WAIT:     return "WAIT";
        case ENV_OK:       return "OK";
        case ENV_SLEEPING: return "SLEEP";
        case ENV_STALE:    return "STALE";
        case ENV_FAULT:    return "FAULT";
        default:           return "WAIT";
    }
}

EnvCore::EnvCore()
    : snap_{}, acc1h_{}, acc8h_{} {}

void EnvCore::resetAccum(BucketAccum& acc, uint32_t nowMs) {
    memset(&acc, 0, sizeof(acc));
    acc.startMs = nowMs;
}

void EnvCore::init(uint32_t nowMs, uint32_t periodMs, uint8_t allowedMisses) {
    memset(&snap_, 0, sizeof(snap_));
    snap_.periodMs      = (periodMs > 0UL) ? periodMs : DEFAULT_PERIOD_MS;
    snap_.allowedMisses = (allowedMisses > 0) ? allowedMisses : DEFAULT_ALLOWED_MISS;
#if defined(ENV_DEMO_MODE) && (ENV_DEMO_MODE != 0)
    snap_.demoMode = true;
#else
    snap_.demoMode = false;
#endif

    snap_.co2.source = SRC_SCD40;
    snap_.co2.state  = ENV_WAIT;

    snap_.trH.source = SRC_SCD40;
    snap_.trH.state  = ENV_WAIT;

    snap_.pm.source  = SRC_NONE;
    snap_.pm.state   = ENV_WAIT;

    resetAccum(acc1h_, nowMs);
    resetAccum(acc8h_, nowMs);
}

void EnvCore::setPeriodMs(uint32_t periodMs) {
    if (periodMs > 0UL) {
        snap_.periodMs = periodMs;
    }
}

void EnvCore::setBusProbeResult(bool eepromAck, bool scd40Ack) {
    snap_.diag.probed        = true;
    snap_.diag.eeprom0x50Ack = eepromAck;
    snap_.diag.scd400x62Ack  = scd40Ack;
}

void EnvCore::setScd40Sleeping(bool sleeping, uint32_t nowMs) {
    (void)nowMs;
    if (sleeping) {
        snap_.co2.state = ENV_SLEEPING;
        snap_.trH.state = ENV_SLEEPING;
    } else {
        if (snap_.co2.state == ENV_SLEEPING) {
            snap_.co2.state = ENV_WAIT;
            snap_.co2.consecutiveFail = 0;
        }
        if (snap_.trH.state == ENV_SLEEPING) {
            snap_.trH.state = ENV_WAIT;
            snap_.trH.consecutiveFail = 0;
        }
    }
}

void EnvCore::recordChannelFailure(ChannelMeta& ch) {
    ch.errCount++;
    if (ch.consecutiveFail < 255) {
        ch.consecutiveFail++;
    }
    if (ch.state != ENV_SLEEPING && ch.consecutiveFail >= FAULT_FAIL_THRESHOLD) {
        ch.state = ENV_FAULT;
    }
}

bool EnvCore::ingestScd40Raw(const uint8_t raw[9], uint32_t nowMs) {
    if (!raw) {
        snap_.diag.crcErrCount++;
        recordChannelFailure(snap_.co2);
        recordChannelFailure(snap_.trH);
        return false;
    }

    bool crcOk = (scd40Crc8(&raw[0], 2) == raw[2]) &&
                 (scd40Crc8(&raw[3], 2) == raw[5]) &&
                 (scd40Crc8(&raw[6], 2) == raw[8]);
    if (!crcOk) {
        snap_.diag.crcErrCount++;
        recordChannelFailure(snap_.co2);
        recordChannelFailure(snap_.trH);
        return false;
    }

    Scd40Sample sample{};
    if (!scd40ParseMeasurement(raw, sample)) {
        // CRC passed, so CO2 == 0
        snap_.diag.zeroCo2Count++;
        recordChannelFailure(snap_.co2);
        recordChannelFailure(snap_.trH);
        return false;
    }

    uint32_t limitMs = timeoutMs();
    bool co2Gap = snap_.co2.everValid &&
                  (snap_.co2.state != ENV_OK ||
                   (uint32_t)(nowMs - snap_.co2.lastValidMs) >= limitMs);
    bool trhGap = snap_.trH.everValid &&
                  (snap_.trH.state != ENV_OK ||
                   (uint32_t)(nowMs - snap_.trH.lastValidMs) >= limitMs);

    snap_.co2Ppm  = sample.co2Ppm;
    snap_.tempX10 = sample.tempX10;
    snap_.humiX10 = sample.humiX10;

    snap_.co2.source          = snap_.demoMode ? SRC_DEMO : SRC_SCD40;
    snap_.co2.state           = ENV_OK;
    snap_.co2.sampleMs        = nowMs;
    snap_.co2.lastValidMs     = nowMs;
    snap_.co2.consecutiveFail = 0;
    snap_.co2.everValid       = true;

    snap_.trH.source          = snap_.demoMode ? SRC_DEMO : SRC_SCD40;
    snap_.trH.state           = ENV_OK;
    snap_.trH.sampleMs        = nowMs;
    snap_.trH.lastValidMs     = nowMs;
    snap_.trH.consecutiveFail = 0;
    snap_.trH.everValid       = true;

    // Accumulate into 1h (1 min/bucket) and 8h (5 min/bucket) pure-SRAM ring buffers
    auto feedAccum = [&](BucketAccum& acc, TrendSlot* ring, uint8_t cap,
                         uint8_t& head, uint8_t& count, uint32_t bucketMs) {
        if (!acc.hasAnchor) {
            acc.startMs   = nowMs;
            acc.hasAnchor = true;
        } else {
            advanceBuckets(acc, ring, cap, head, count, bucketMs, nowMs);
        }
        if (acc.co2Cnt == 0 && co2Gap) {
            acc.gapBeforeMask |= TREND_GAP_BEFORE_CO2;
        }
        if (acc.trhCnt == 0 && trhGap) {
            acc.gapBeforeMask |= TREND_GAP_BEFORE_TRH;
        }
        if (acc.co2Cnt < 65000U) {
            acc.co2Sum += sample.co2Ppm;
            acc.co2Cnt++;
        }
        if (acc.trhCnt < 65000U) {
            acc.tempSum += sample.tempX10;
            acc.humiSum += sample.humiX10;
            acc.trhCnt++;
        }
    };

    feedAccum(acc1h_, snap_.trend1h, TREND_1H_LEN, snap_.trend1hHead, snap_.trend1hCount, TREND_1H_BUCKET_MS);
    feedAccum(acc8h_, snap_.trend8h, TREND_8H_LEN, snap_.trend8hHead, snap_.trend8hCount, TREND_8H_BUCKET_MS);

    return true;
}

void EnvCore::reportScd40BusError(uint32_t nowMs) {
    (void)nowMs;
    snap_.diag.i2cNackCount++;
    recordChannelFailure(snap_.co2);
    recordChannelFailure(snap_.trH);
}

void EnvCore::reportScd40Recover() {
    snap_.diag.recoverCount++;
}

void EnvCore::tick(uint32_t nowMs) {
    uint32_t limitMs = timeoutMs();

    if (snap_.co2.state == ENV_OK && (uint32_t)(nowMs - snap_.co2.lastValidMs) >= limitMs) {
        snap_.co2.state = ENV_STALE;
    }
    if (snap_.trH.state == ENV_OK && (uint32_t)(nowMs - snap_.trH.lastValidMs) >= limitMs) {
        snap_.trH.state = ENV_STALE;
    }

    if (acc1h_.hasAnchor) {
        advanceBuckets(acc1h_, snap_.trend1h, TREND_1H_LEN, snap_.trend1hHead, snap_.trend1hCount, TREND_1H_BUCKET_MS, nowMs);
    }
    if (acc8h_.hasAnchor) {
        advanceBuckets(acc8h_, snap_.trend8h, TREND_8H_LEN, snap_.trend8hHead, snap_.trend8hCount, TREND_8H_BUCKET_MS, nowMs);
    }
}

TrendSlot EnvCore::buildSlotFromAccum(const BucketAccum& acc) {
    TrendSlot slot{};
    if (acc.co2Cnt > 0) {
        slot.co2Ppm = (uint16_t)((acc.co2Sum + (acc.co2Cnt / 2U)) / acc.co2Cnt);
        slot.validMask |= TREND_VALID_CO2;
        if (acc.gapBeforeMask & TREND_GAP_BEFORE_CO2) {
            slot.validMask |= TREND_GAP_BEFORE_CO2;
        }
    }
    if (acc.trhCnt > 0) {
        int32_t half = (acc.tempSum >= 0) ? (int32_t)(acc.trhCnt / 2U) : -(int32_t)(acc.trhCnt / 2U);
        slot.tempX10 = (int16_t)((acc.tempSum + half) / (int32_t)acc.trhCnt);
        slot.humiX10 = (uint16_t)((acc.humiSum + (acc.trhCnt / 2U)) / acc.trhCnt);
        slot.validMask |= TREND_VALID_TRH;
        if (acc.gapBeforeMask & TREND_GAP_BEFORE_TRH) {
            slot.validMask |= TREND_GAP_BEFORE_TRH;
        }
    }
    if (acc.pmCnt > 0) {
        slot.pm25Ug = (uint16_t)((acc.pm25Sum + (acc.pmCnt / 2U)) / acc.pmCnt);
        slot.pm10Ug = (uint16_t)((acc.pm10Sum + (acc.pmCnt / 2U)) / acc.pmCnt);
        slot.validMask |= TREND_VALID_PM;
        if (acc.gapBeforeMask & TREND_GAP_BEFORE_PM) {
            slot.validMask |= TREND_GAP_BEFORE_PM;
        }
    }
    return slot;
}

void EnvCore::pushSlot(TrendSlot* ring, uint8_t cap, uint8_t& head, uint8_t& count, const TrendSlot& slot) {
    ring[head] = slot;
    head = (uint8_t)((head + 1U) % cap);
    if (count < cap) {
        count++;
    }
}

void EnvCore::advanceBuckets(BucketAccum& acc,
                             TrendSlot* ring,
                             uint8_t cap,
                             uint8_t& head,
                             uint8_t& count,
                             uint32_t bucketMs,
                             uint32_t nowMs) {
    if (bucketMs == 0UL || cap == 0U) {
        return;
    }
    uint32_t elapsed = (uint32_t)(nowMs - acc.startMs);
    uint32_t buckets = elapsed / bucketMs;
    if (buckets == 0UL) {
        return;
    }
    uint32_t targetStart = acc.startMs + buckets * bucketMs;
    if (buckets > cap) {
        memset(ring, 0, sizeof(TrendSlot) * cap);
        head  = 0;
        count = cap;
        resetAccum(acc, targetStart);
        acc.hasAnchor = true;
        return;
    }
    for (uint32_t step = 0; step < buckets; step++) {
        pushSlot(ring, cap, head, count, buildSlotFromAccum(acc));
        uint32_t nextStart = acc.startMs + bucketMs;
        resetAccum(acc, nextStart);
        acc.hasAnchor = true;
    }
}

uint8_t EnvCore::calcSeriesCount(const BucketAccum& acc, uint8_t archivedCount, uint8_t cap) {
    bool hasActive = (acc.co2Cnt > 0 || acc.trhCnt > 0 || acc.pmCnt > 0);
    uint8_t total = (uint8_t)(archivedCount + (hasActive ? 1U : 0U));
    return (total > cap) ? cap : total;
}

bool EnvCore::readSeriesAt(const BucketAccum& acc,
                           const TrendSlot* ring,
                           uint8_t cap,
                           uint8_t head,
                           uint8_t archivedCount,
                           uint8_t idx,
                           TrendSlot& outSlot) {
    bool hasActive = (acc.co2Cnt > 0 || acc.trhCnt > 0 || acc.pmCnt > 0);
    uint8_t archivedUsed = archivedCount;
    uint8_t dropOldest = 0;
    if (hasActive && archivedUsed >= cap) {
        archivedUsed = (uint8_t)(cap - 1U);
        dropOldest = 1U;
    }
    uint8_t total = (uint8_t)(archivedUsed + (hasActive ? 1U : 0U));
    if (idx >= total) {
        return false;
    }
    if (idx < archivedUsed) {
        uint8_t start = (archivedCount < cap) ? 0 : head;
        uint8_t pos   = (uint8_t)((start + dropOldest + idx) % cap);
        outSlot = ring[pos];
        return true;
    }
    outSlot = buildSlotFromAccum(acc);
    return true;
}

uint8_t EnvCore::getTrend1hCount() const {
    return calcSeriesCount(acc1h_, snap_.trend1hCount, TREND_1H_LEN);
}

bool EnvCore::getTrend1hAt(uint8_t idx, TrendSlot& outSlot) const {
    return readSeriesAt(acc1h_, snap_.trend1h, TREND_1H_LEN, snap_.trend1hHead, snap_.trend1hCount, idx, outSlot);
}

uint8_t EnvCore::getTrend8hCount() const {
    return calcSeriesCount(acc8h_, snap_.trend8hCount, TREND_8H_LEN);
}

bool EnvCore::getTrend8hAt(uint8_t idx, TrendSlot& outSlot) const {
    return readSeriesAt(acc8h_, snap_.trend8h, TREND_8H_LEN, snap_.trend8hHead, snap_.trend8hCount, idx, outSlot);
}

} // namespace env_core
