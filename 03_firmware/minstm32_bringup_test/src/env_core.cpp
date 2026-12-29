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
    : snap_{},
      lastTrendMs_(0),
      hasTrendAnchor_(false),
      bucket24hStartMs_(0),
      has24hAnchor_(false),
      accCo2Sum_(0),
      accTempSum_(0),
      accHumiSum_(0),
      accCo2Cnt_(0),
      accTrhCnt_(0),
      accPm25Sum_(0),
      accPm10Sum_(0),
      accPmCnt_(0) {}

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

    lastTrendMs_      = nowMs;
    hasTrendAnchor_   = false;
    bucket24hStartMs_ = nowMs;
    has24hAnchor_     = false;
    accCo2Sum_        = 0;
    accTempSum_       = 0;
    accHumiSum_       = 0;
    accCo2Cnt_        = 0;
    accTrhCnt_        = 0;
    accPm25Sum_       = 0;
    accPm10Sum_       = 0;
    accPmCnt_         = 0;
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
        lastTrendMs_ = nowMs;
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

    bool wasInvalid = (snap_.co2.state != ENV_OK);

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

    if (!hasTrendAnchor_ || wasInvalid || (uint32_t)(nowMs - lastTrendMs_) >= snap_.periodMs) {
        pushTrend(sample.co2Ppm, sample.tempX10, sample.humiX10,
                  (uint8_t)(TREND_VALID_CO2 | TREND_VALID_TRH), nowMs);
        hasTrendAnchor_ = true;
    }

    // Accumulate into 24-hour 15-minute SRAM bucket
    if (!has24hAnchor_) {
        bucket24hStartMs_ = nowMs;
        has24hAnchor_ = true;
    } else {
        advance24hBuckets(nowMs);
    }
    if (accCo2Cnt_ < 65000U) {
        accCo2Sum_ += sample.co2Ppm;
        accCo2Cnt_++;
    }
    if (accTrhCnt_ < 65000U) {
        accTempSum_ += sample.tempX10;
        accHumiSum_ += sample.humiX10;
        accTrhCnt_++;
    }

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

    // Record trend gaps on schedule when sensor is not OK (never zero-fill gaps)
    if (hasTrendAnchor_ &&
        snap_.co2.state != ENV_OK &&
        (uint32_t)(nowMs - lastTrendMs_) >= snap_.periodMs) {
        pushTrend(0, 0, 0, 0, nowMs);
    }

    if (has24hAnchor_) {
        advance24hBuckets(nowMs);
    }
}

void EnvCore::advance24hBuckets(uint32_t nowMs) {
    uint8_t steps = 0;
    while ((uint32_t)(nowMs - bucket24hStartMs_) >= TREND_24H_BUCKET_MS && steps < TREND_24H_LEN) {
        flush24hBucket();
        bucket24hStartMs_ += TREND_24H_BUCKET_MS;
        steps++;
    }
    if ((uint32_t)(nowMs - bucket24hStartMs_) >= TREND_24H_BUCKET_MS) {
        bucket24hStartMs_ = nowMs;
    }
}

void EnvCore::flush24hBucket() {
    Trend24hSlot slot{};
    if (accCo2Cnt_ > 0) {
        slot.co2Ppm = (uint16_t)((accCo2Sum_ + (accCo2Cnt_ / 2U)) / accCo2Cnt_);
        slot.validMask |= TREND_VALID_CO2;
    }
    if (accTrhCnt_ > 0) {
        int32_t half = (accTempSum_ >= 0) ? (int32_t)(accTrhCnt_ / 2U) : -(int32_t)(accTrhCnt_ / 2U);
        slot.tempX10 = (int16_t)((accTempSum_ + half) / (int32_t)accTrhCnt_);
        slot.humiX10 = (uint16_t)((accHumiSum_ + (accTrhCnt_ / 2U)) / accTrhCnt_);
        slot.validMask |= TREND_VALID_TRH;
    }
    if (accPmCnt_ > 0) {
        slot.pm25Ug = (uint16_t)((accPm25Sum_ + (accPmCnt_ / 2U)) / accPmCnt_);
        slot.pm10Ug = (uint16_t)((accPm10Sum_ + (accPmCnt_ / 2U)) / accPmCnt_);
        slot.validMask |= TREND_VALID_PM;
    }
    pushTrend24h(slot);

    accCo2Sum_  = 0;
    accTempSum_ = 0;
    accHumiSum_ = 0;
    accCo2Cnt_  = 0;
    accTrhCnt_  = 0;
    accPm25Sum_ = 0;
    accPm10Sum_ = 0;
    accPmCnt_   = 0;
}

void EnvCore::pushTrend24h(const Trend24hSlot& slot) {
    uint8_t idx = snap_.trend24hHead;
    snap_.trend24h[idx] = slot;
    snap_.trend24hHead = (uint8_t)((idx + 1U) % TREND_24H_LEN);
    if (snap_.trend24hCount < TREND_24H_LEN) {
        snap_.trend24hCount++;
    }
}

uint8_t EnvCore::getTrend24hCount() const {
    bool hasActive = (accCo2Cnt_ > 0 || accTrhCnt_ > 0 || accPmCnt_ > 0);
    uint8_t total = (uint8_t)(snap_.trend24hCount + (hasActive ? 1U : 0U));
    return (total > TREND_24H_LEN) ? TREND_24H_LEN : total;
}

bool EnvCore::getTrend24hAt(uint8_t idx, Trend24hSlot& outSlot) const {
    bool hasActive = (accCo2Cnt_ > 0 || accTrhCnt_ > 0 || accPmCnt_ > 0);
    uint8_t archivedUsed = snap_.trend24hCount;
    uint8_t dropOldest = 0;
    if (hasActive && archivedUsed >= TREND_24H_LEN) {
        archivedUsed = (uint8_t)(TREND_24H_LEN - 1U);
        dropOldest = 1U;
    }
    uint8_t total = (uint8_t)(archivedUsed + (hasActive ? 1U : 0U));
    if (idx >= total) {
        return false;
    }
    if (idx < archivedUsed) {
        uint8_t start = (snap_.trend24hCount < TREND_24H_LEN) ? 0 : snap_.trend24hHead;
        uint8_t pos   = (uint8_t)((start + dropOldest + idx) % TREND_24H_LEN);
        outSlot = snap_.trend24h[pos];
        return true;
    }
    // Live active bucket preview
    outSlot = Trend24hSlot{};
    if (accCo2Cnt_ > 0) {
        outSlot.co2Ppm = (uint16_t)((accCo2Sum_ + (accCo2Cnt_ / 2U)) / accCo2Cnt_);
        outSlot.validMask |= TREND_VALID_CO2;
    }
    if (accTrhCnt_ > 0) {
        int32_t half = (accTempSum_ >= 0) ? (int32_t)(accTrhCnt_ / 2U) : -(int32_t)(accTrhCnt_ / 2U);
        outSlot.tempX10 = (int16_t)((accTempSum_ + half) / (int32_t)accTrhCnt_);
        outSlot.humiX10 = (uint16_t)((accHumiSum_ + (accTrhCnt_ / 2U)) / accTrhCnt_);
        outSlot.validMask |= TREND_VALID_TRH;
    }
    if (accPmCnt_ > 0) {
        outSlot.pm25Ug = (uint16_t)((accPm25Sum_ + (accPmCnt_ / 2U)) / accPmCnt_);
        outSlot.pm10Ug = (uint16_t)((accPm10Sum_ + (accPmCnt_ / 2U)) / accPmCnt_);
        outSlot.validMask |= TREND_VALID_PM;
    }
    return true;
}

void EnvCore::pushTrend(uint16_t co2, int16_t tempX10, uint16_t humiX10, uint8_t validMask, uint32_t nowMs) {
    uint8_t idx = snap_.trendHead;
    snap_.co2Trend[idx]     = (validMask & TREND_VALID_CO2) ? co2 : 0;
    snap_.tempTrendX10[idx] = (validMask & TREND_VALID_TRH) ? tempX10 : 0;
    snap_.humiTrendX10[idx] = (validMask & TREND_VALID_TRH) ? humiX10 : 0;
    snap_.trendValid[idx]   = validMask;

    snap_.trendHead = (uint8_t)((idx + 1) % TREND_LEN);
    if (snap_.trendCount < TREND_LEN) {
        snap_.trendCount++;
    }
    lastTrendMs_ = nowMs;
}

bool EnvCore::getTrendAt(uint8_t idx,
                         uint16_t& outCo2,
                         int16_t& outTempX10,
                         uint16_t& outHumiX10,
                         uint8_t& outValidMask) const {
    if (idx >= snap_.trendCount) {
        return false;
    }
    uint8_t start = (snap_.trendCount < TREND_LEN) ? 0 : snap_.trendHead;
    uint8_t pos   = (uint8_t)((start + idx) % TREND_LEN);
    outCo2        = snap_.co2Trend[pos];
    outTempX10    = snap_.tempTrendX10[pos];
    outHumiX10    = snap_.humiTrendX10[pos];
    outValidMask  = snap_.trendValid[pos];
    return true;
}

} // namespace env_core
