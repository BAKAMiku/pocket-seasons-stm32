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

bool pms5003ParseFrame(const uint8_t raw[PMS5003_FRAME_LEN], Pms5003Sample& outSample) {
    if (!raw) return false;
    if (raw[0] != 0x42u || raw[1] != 0x4Du) return false;

    uint16_t frameLen = ((uint16_t)raw[2] << 8) | raw[3];
    if (frameLen != 28u) return false;

    uint16_t sum = 0;
    for (size_t i = 0; i < 30; i++) {
        sum = (uint16_t)(sum + raw[i]);
    }
    uint16_t expected = ((uint16_t)raw[30] << 8) | raw[31];
    if (sum != expected) return false;

    // Atmospheric environment fields (Data 4, 5, 6 in PMS5003 datasheet v2.3)
    outSample.pm1_0Ug = ((uint16_t)raw[10] << 8) | raw[11];
    outSample.pm25Ug  = ((uint16_t)raw[12] << 8) | raw[13];
    outSample.pm10Ug  = ((uint16_t)raw[14] << 8) | raw[15];
    return true;
}

Pms5003StreamParser::Pms5003StreamParser()
    : buf_{}, pos_(0), lastByteMs_(0) {}

void Pms5003StreamParser::reset() {
    pos_        = 0;
    lastByteMs_ = 0;
}

Pms5003StreamParser::FeedResult Pms5003StreamParser::feedByte(
    uint8_t byte, uint32_t nowMs, uint8_t outFrame[PMS5003_FRAME_LEN]) {
    if (pos_ > 0 && ((uint32_t)(nowMs - lastByteMs_) > PARTIAL_TIMEOUT_MS)) {
        pos_ = 0;
    }
    lastByteMs_ = nowMs;

    if (pos_ == 0) {
        if (byte == 0x42u) {
            buf_[0] = byte;
            pos_ = 1;
        }
        return FEED_NEED_MORE;
    }

    if (pos_ == 1) {
        if (byte == 0x4Du) {
            buf_[1] = byte;
            pos_ = 2;
        } else if (byte == 0x42u) {
            buf_[0] = byte;
            pos_ = 1;
        } else {
            pos_ = 0;
        }
        return FEED_NEED_MORE;
    }

    buf_[pos_++] = byte;

    if (pos_ == 4) {
        uint16_t frameLen = ((uint16_t)buf_[2] << 8) | buf_[3];
        if (frameLen != 28u) {
            pos_ = (byte == 0x42u) ? 1 : 0;
            if (pos_ == 1) buf_[0] = byte;
            return FEED_FRAME_ERR;
        }
    }

    if (pos_ >= PMS5003_FRAME_LEN) {
        pos_ = 0;
        Pms5003Sample check{};
        if (!pms5003ParseFrame(buf_, check)) {
            return FEED_FRAME_ERR;
        }
        if (outFrame) {
            memcpy(outFrame, buf_, PMS5003_FRAME_LEN);
        }
        return FEED_FRAME_OK;
    }

    return FEED_NEED_MORE;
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
      acc1h_{},
      acc8h_{},
      pmWarmupStartMs_(0),
      pmWarmupDone_(false),
      trhWarmupStartMs_(0),
      trhWarmupMs_(TRH_WARMUP_MS),
      trhWarmupDone_(false),
      trhTrendEverValid_(false),
      co2WarmupStartMs_(0),
      co2WarmupMs_(CO2_WARMUP_MS),
      co2WarmupDone_(false),
      co2TrendEverValid_(false) {}

void EnvCore::resetAccum(BucketAccum& acc, uint32_t nowMs) {
    memset(&acc, 0, sizeof(acc));
    acc.startMs = nowMs;
}

void EnvCore::init(uint32_t nowMs,
                   uint32_t periodMs,
                   uint8_t allowedMisses,
                   uint32_t trhWarmupMs,
                   uint32_t co2WarmupMs) {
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

    pmWarmupStartMs_   = nowMs;
    pmWarmupDone_      = false;
    trhWarmupStartMs_  = nowMs;
    trhWarmupMs_       = trhWarmupMs;
    trhWarmupDone_     = (trhWarmupMs == 0UL);
    trhTrendEverValid_ = false;
    co2WarmupStartMs_  = nowMs;
    co2WarmupMs_       = co2WarmupMs;
    co2WarmupDone_     = (co2WarmupMs == 0UL);
    co2TrendEverValid_ = false;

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

void EnvCore::initPm(uint32_t nowMs) {
    snap_.pm25Ug             = 0;
    snap_.pm10Ug             = 0;
    snap_.pm.source          = snap_.demoMode ? SRC_DEMO : SRC_PMS5003;
    snap_.pm.state           = ENV_WARMUP;
    snap_.pm.consecutiveFail = 0;
    pmWarmupStartMs_         = nowMs;
    pmWarmupDone_            = false;
}

void EnvCore::setPmSleeping(bool sleeping, uint32_t nowMs) {
    if (sleeping) {
        snap_.pm.state           = ENV_SLEEPING;
        snap_.pm.consecutiveFail = 0;
        snap_.pm25Ug             = 0;
        snap_.pm10Ug             = 0;
        pmWarmupDone_            = false;
    } else if (snap_.pm.state == ENV_SLEEPING) {
        snap_.pm.source          = snap_.demoMode ? SRC_DEMO : SRC_PMS5003;
        snap_.pm.state           = ENV_WARMUP;
        snap_.pm.consecutiveFail = 0;
        snap_.pm25Ug             = 0;
        snap_.pm10Ug             = 0;
        pmWarmupStartMs_         = nowMs;
        pmWarmupDone_            = false;
    }
}

uint8_t EnvCore::pmWarmupRemainSec(uint32_t nowMs) const {
    if (snap_.pm.state != ENV_WARMUP || pmWarmupDone_) {
        return 0;
    }
    uint32_t elapsed = (uint32_t)(nowMs - pmWarmupStartMs_);
    if (elapsed >= PM_WARMUP_MS) {
        return 0;
    }
    uint32_t remMs = PM_WARMUP_MS - elapsed;
    return (uint8_t)((remMs + 999UL) / 1000UL);
}

bool EnvCore::isCo2PublishReady(uint32_t nowMs) const {
    if (co2WarmupDone_) {
        return true;
    }
    return ((uint32_t)(nowMs - co2WarmupStartMs_) >= co2WarmupMs_);
}

uint16_t EnvCore::co2WarmupRemainSec(uint32_t nowMs) const {
    if (co2WarmupDone_) {
        return 0;
    }
    uint32_t elapsed = (uint32_t)(nowMs - co2WarmupStartMs_);
    if (elapsed >= co2WarmupMs_) {
        return 0;
    }
    uint32_t remMs = co2WarmupMs_ - elapsed;
    return (uint16_t)((remMs + 999UL) / 1000UL);
}

bool EnvCore::isTrhPublishReady(uint32_t nowMs) const {
    if (trhWarmupDone_) {
        return true;
    }
    return ((uint32_t)(nowMs - trhWarmupStartMs_) >= trhWarmupMs_);
}

uint16_t EnvCore::trhWarmupRemainSec(uint32_t nowMs) const {
    if (trhWarmupDone_) {
        return 0;
    }
    uint32_t elapsed = (uint32_t)(nowMs - trhWarmupStartMs_);
    if (elapsed >= trhWarmupMs_) {
        return 0;
    }
    uint32_t remMs = trhWarmupMs_ - elapsed;
    return (uint16_t)((remMs + 999UL) / 1000UL);
}

void EnvCore::reportPmFrameError(uint32_t nowMs) {
    (void)nowMs;
    snap_.diag.pmCrcErrCount++;
    recordChannelFailure(snap_.pm);
}

void EnvCore::reportPmRxOverflow() {
    snap_.diag.pmRxOverflowCount++;
}

bool EnvCore::ingestPms5003Raw(const uint8_t raw[PMS5003_FRAME_LEN], uint32_t nowMs) {
    if (snap_.pm.state == ENV_SLEEPING) {
        return false;
    }

    Pms5003Sample sample{};
    if (!pms5003ParseFrame(raw, sample)) {
        reportPmFrameError(nowMs);
        return false;
    }

    snap_.diag.pmFrameCount++;
    snap_.pm.consecutiveFail = 0;
    snap_.pm.source          = snap_.demoMode ? SRC_DEMO : SRC_PMS5003;

    // Enforce >= 30 s stabilization after cold start or wake before publishing valid PM values
    if (!pmWarmupDone_) {
        if ((uint32_t)(nowMs - pmWarmupStartMs_) < PM_WARMUP_MS) {
            snap_.pm.state = ENV_WARMUP;
            return false;
        }
        pmWarmupDone_ = true;
    }

    bool pmGap = snap_.pm.everValid &&
                 (snap_.pm.state != ENV_OK ||
                  (uint32_t)(nowMs - snap_.pm.lastValidMs) >= PM_TIMEOUT_MS);

    snap_.pm25Ug         = sample.pm25Ug;
    snap_.pm10Ug         = sample.pm10Ug;
    snap_.pm.state       = ENV_OK;
    snap_.pm.sampleMs    = nowMs;
    snap_.pm.lastValidMs = nowMs;
    snap_.pm.everValid   = true;

    auto feedPmAccum = [&](BucketAccum& acc, TrendSlot* ring, uint8_t cap,
                           uint8_t& head, uint8_t& count, uint32_t bucketMs) {
        if (!acc.hasAnchor) {
            acc.startMs   = nowMs;
            acc.hasAnchor = true;
        } else {
            advanceBuckets(acc, ring, cap, head, count, bucketMs, nowMs);
        }
        if (acc.pmCnt == 0 && pmGap) {
            acc.gapBeforeMask |= TREND_GAP_BEFORE_PM;
        }
        if (acc.pmCnt < 65000U) {
            acc.pm25Sum += sample.pm25Ug;
            acc.pm10Sum += sample.pm10Ug;
            acc.pmCnt++;
        }
    };

    feedPmAccum(acc1h_, snap_.trend1h, TREND_1H_LEN, snap_.trend1hHead, snap_.trend1hCount, TREND_1H_BUCKET_MS);
    feedPmAccum(acc8h_, snap_.trend8h, TREND_8H_LEN, snap_.trend8hHead, snap_.trend8hCount, TREND_8H_BUCKET_MS);

    return true;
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

    if (!co2WarmupDone_ && ((uint32_t)(nowMs - co2WarmupStartMs_) >= co2WarmupMs_)) {
        co2WarmupDone_ = true;
    }
    if (!trhWarmupDone_ && ((uint32_t)(nowMs - trhWarmupStartMs_) >= trhWarmupMs_)) {
        trhWarmupDone_ = true;
    }
    const bool co2Published = co2WarmupDone_;
    const bool trhPublished = trhWarmupDone_;

    uint32_t limitMs = timeoutMs();
    bool co2Gap = co2Published && co2TrendEverValid_ &&
                  (snap_.co2.state != ENV_OK ||
                   (uint32_t)(nowMs - snap_.co2.lastValidMs) >= limitMs);
    bool trhGap = trhPublished && trhTrendEverValid_ &&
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

    // Accumulate into 1h (1 min/bucket) and 8h (5 min/bucket) pure-SRAM ring buffers.
    // CO2 is gated for 1 min and TRH is gated for 3 min post-boot while live cards update immediately.
    auto feedAccum = [&](BucketAccum& acc, TrendSlot* ring, uint8_t cap,
                         uint8_t& head, uint8_t& count, uint32_t bucketMs) {
        if (!acc.hasAnchor) {
            acc.startMs   = nowMs;
            acc.hasAnchor = true;
        } else {
            advanceBuckets(acc, ring, cap, head, count, bucketMs, nowMs);
        }
        if (co2Published) {
            if (acc.co2Cnt == 0 && co2Gap) {
                acc.gapBeforeMask |= TREND_GAP_BEFORE_CO2;
            }
            if (acc.co2Cnt < 65000U) {
                acc.co2Sum += sample.co2Ppm;
                acc.co2Cnt++;
            }
        }
        if (trhPublished) {
            if (acc.trhCnt == 0 && trhGap) {
                acc.gapBeforeMask |= TREND_GAP_BEFORE_TRH;
            }
            if (acc.trhCnt < 65000U) {
                acc.tempSum += sample.tempX10;
                acc.humiSum += sample.humiX10;
                acc.trhCnt++;
            }
        }
    };

    if (co2Published || trhPublished) {
        feedAccum(acc1h_, snap_.trend1h, TREND_1H_LEN, snap_.trend1hHead, snap_.trend1hCount, TREND_1H_BUCKET_MS);
        feedAccum(acc8h_, snap_.trend8h, TREND_8H_LEN, snap_.trend8hHead, snap_.trend8hCount, TREND_8H_BUCKET_MS);
    }

    if (co2Published) {
        co2TrendEverValid_ = true;
    }
    if (trhPublished) {
        trhTrendEverValid_ = true;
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

    if (!co2WarmupDone_ && ((uint32_t)(nowMs - co2WarmupStartMs_) >= co2WarmupMs_)) {
        co2WarmupDone_ = true;
    }
    if (!trhWarmupDone_ && ((uint32_t)(nowMs - trhWarmupStartMs_) >= trhWarmupMs_)) {
        trhWarmupDone_ = true;
    }

    if (snap_.co2.state == ENV_OK && (uint32_t)(nowMs - snap_.co2.lastValidMs) >= limitMs) {
        snap_.co2.state = ENV_STALE;
    }
    if (snap_.trH.state == ENV_OK && (uint32_t)(nowMs - snap_.trH.lastValidMs) >= limitMs) {
        snap_.trH.state = ENV_STALE;
    }
    if (snap_.pm.state == ENV_WARMUP && !pmWarmupDone_ &&
        (uint32_t)(nowMs - pmWarmupStartMs_) >= PM_WARMUP_MS) {
        pmWarmupDone_  = true;
        snap_.pm.state = ENV_WAIT;
    }
    if (snap_.pm.state == ENV_OK && (uint32_t)(nowMs - snap_.pm.lastValidMs) >= PM_TIMEOUT_MS) {
        snap_.pm.state = ENV_STALE;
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
