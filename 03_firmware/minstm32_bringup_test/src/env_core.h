#pragma once

#include <stddef.h>
#include <stdint.h>

namespace env_core {

constexpr uint8_t  TREND_LEN             = 44;
constexpr uint8_t  TREND_24H_LEN         = 96;          // 24h @ 15 min/bucket (pure SRAM, 0 Flash writes)
constexpr uint32_t TREND_24H_BUCKET_MS   = 900000UL;    // 15 * 60 * 1000 ms
constexpr uint32_t DEFAULT_PERIOD_MS     = 5000UL;
constexpr uint32_t LOW_POWER_PERIOD_MS   = 30000UL;
constexpr uint8_t  DEFAULT_ALLOWED_MISS  = 3;
constexpr uint8_t  FAULT_FAIL_THRESHOLD  = 3;

enum EnvState : uint8_t {
    ENV_WARMUP   = 0,
    ENV_WAIT     = 1,
    ENV_OK       = 2,
    ENV_SLEEPING = 3,
    ENV_STALE    = 4,
    ENV_FAULT    = 5,
};

enum EnvSource : uint8_t {
    SRC_NONE    = 0,
    SRC_SCD40   = 1,
    SRC_PMS5003 = 2,
    SRC_AHT20   = 3,
    SRC_DEMO    = 4,
};

enum TrendValidBit : uint8_t {
    TREND_VALID_CO2 = 0x01,
    TREND_VALID_TRH = 0x02,
    TREND_VALID_PM  = 0x04,
};

struct Trend24hSlot {
    uint16_t co2Ppm;
    int16_t  tempX10;
    uint16_t humiX10;
    uint16_t pm25Ug;
    uint16_t pm10Ug;
    uint8_t  validMask;
};

struct Scd40Sample {
    uint16_t co2Ppm;
    int16_t  tempX10;  // 0.1 C (signed, supports negative temperature)
    uint16_t humiX10;  // 0.1 %RH (0..1000)
};

struct ChannelMeta {
    EnvSource source;
    EnvState  state;
    uint32_t  sampleMs;
    uint32_t  lastValidMs;
    uint32_t  errCount;
    uint8_t   consecutiveFail;
    bool      everValid;
};

struct BusDiag {
    bool     probed;
    bool     eeprom0x50Ack;
    bool     scd400x62Ack;
    uint32_t i2cNackCount;
    uint32_t crcErrCount;
    uint32_t zeroCo2Count;
    uint32_t recoverCount;
};

struct EnvSnapshot {
    uint16_t    co2Ppm;
    int16_t     tempX10;
    uint16_t    humiX10;
    uint16_t    pm25Ug; // Reserved for Stage 3 (PMS5003)
    uint16_t    pm10Ug; // Reserved for Stage 3 (PMS5003)

    ChannelMeta co2;
    ChannelMeta trH;
    ChannelMeta pm;
    BusDiag     diag;

    uint32_t    periodMs;
    uint8_t     allowedMisses;
    bool        demoMode;

    // 44-point live ring buffer (oldest -> newest via helper)
    uint16_t    co2Trend[TREND_LEN];
    int16_t     tempTrendX10[TREND_LEN];
    uint16_t    humiTrendX10[TREND_LEN];
    uint8_t     trendValid[TREND_LEN];
    uint8_t     trendHead;  // Next write index
    uint8_t     trendCount; // Number of valid slots populated (0..TREND_LEN)

    // 96-point 24-hour ring buffer (15 min/bucket, pure SRAM, zero Flash wear)
    Trend24hSlot trend24h[TREND_24H_LEN];
    uint8_t      trend24hHead;
    uint8_t      trend24hCount;
};

// Sensirion SCD4x CRC-8 (poly=0x31, init=0xFF, no reflect, xorout=0x00)
uint8_t scd40Crc8(const uint8_t* data, size_t len);

// Parse 3-byte response of get_data_ready_status (0xE4B8).
// Returns true if CRC8 is valid; outReady is true when lower 11 bits are non-zero.
bool scd40ParseDataReady(const uint8_t raw[3], bool& outReady);

// Parse 9-byte response of read_measurement (0xEC05).
// Rejects any CRC8 mismatch or CO2 == 0.
bool scd40ParseMeasurement(const uint8_t raw[9], Scd40Sample& outSample);

// State name helper (ASCII-only for 5x7 LCD font)
const char* stateLabel(EnvState st);

class EnvCore {
public:
    EnvCore();

    void init(uint32_t nowMs,
              uint32_t periodMs = DEFAULT_PERIOD_MS,
              uint8_t allowedMisses = DEFAULT_ALLOWED_MISS);

    void setPeriodMs(uint32_t periodMs);
    void setBusProbeResult(bool eepromAck, bool scd40Ack);
    void setScd40Sleeping(bool sleeping, uint32_t nowMs);

    // Feed 9-byte SCD40 raw frame. Never refreshes lastValidMs on bad frames.
    bool ingestScd40Raw(const uint8_t raw[9], uint32_t nowMs);

    // Report bus-level NACK / timeout failure for SCD40.
    void reportScd40BusError(uint32_t nowMs);

    // Report a recovery attempt.
    void reportScd40Recover();

    // Advance dynamic timeout and gap trend recording (call periodically in loop).
    void tick(uint32_t nowMs);

    const EnvSnapshot& snapshot() const { return snap_; }
    uint32_t timeoutMs() const { return snap_.periodMs * (uint32_t)snap_.allowedMisses; }

    // Access chronological live trend sample (idx = 0 is oldest, count - 1 is newest).
    bool getTrendAt(uint8_t idx,
                    uint16_t& outCo2,
                    int16_t& outTempX10,
                    uint16_t& outHumiX10,
                    uint8_t& outValidMask) const;

    // Access chronological 24h trend sample (archived buckets + live active bucket).
    uint8_t getTrend24hCount() const;
    bool getTrend24hAt(uint8_t idx, Trend24hSlot& outSlot) const;

private:
    void pushTrend(uint16_t co2, int16_t tempX10, uint16_t humiX10, uint8_t validMask, uint32_t nowMs);
    void advance24hBuckets(uint32_t nowMs);
    void flush24hBucket();
    void pushTrend24h(const Trend24hSlot& slot);
    void recordChannelFailure(ChannelMeta& ch);

    EnvSnapshot snap_;
    uint32_t    lastTrendMs_;
    bool        hasTrendAnchor_;

    // Running accumulator for active 15-minute 24h bucket (zero Flash writes)
    uint32_t    bucket24hStartMs_;
    bool        has24hAnchor_;
    uint32_t    accCo2Sum_;
    int32_t     accTempSum_;
    uint32_t    accHumiSum_;
    uint16_t    accCo2Cnt_;
    uint16_t    accTrhCnt_;
    uint32_t    accPm25Sum_;
    uint32_t    accPm10Sum_;
    uint16_t    accPmCnt_;
};

} // namespace env_core
