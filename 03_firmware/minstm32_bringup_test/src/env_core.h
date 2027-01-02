#pragma once

#include <stddef.h>
#include <stdint.h>

namespace env_core {

constexpr uint8_t  TREND_1H_LEN          = 60;          // 1h @ 1 min/bucket (pure SRAM, 0 Flash writes)
constexpr uint32_t TREND_1H_BUCKET_MS    = 60000UL;     // 60 * 1000 ms
constexpr uint8_t  TREND_8H_LEN          = 96;          // 8h @ 5 min/bucket (pure SRAM, 0 Flash writes)
constexpr uint32_t TREND_8H_BUCKET_MS    = 300000UL;    // 5 * 60 * 1000 ms
constexpr uint32_t DEFAULT_PERIOD_MS     = 5000UL;
constexpr uint32_t LOW_POWER_PERIOD_MS   = 30000UL;
constexpr uint32_t CO2_WARMUP_MS         = 60000UL;     // 1 min post-boot CO2 stabilization (live card visible; trend/0x83/backlog gated)
constexpr uint32_t TRH_WARMUP_MS         = 180000UL;    // 3 min post-boot TRH stabilization (live card visible; trend/0x83/backlog gated)
constexpr uint32_t PM_WARMUP_MS          = 30000UL;     // PMS5003 cold-start / wake stabilization >= 30s
constexpr uint32_t PM_TIMEOUT_MS         = 15000UL;     // PMS5003 active mode ~1 Hz -> 15s without frame = STALE
constexpr size_t   PMS5003_FRAME_LEN     = 32;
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
    TREND_VALID_CO2      = 0x01,
    TREND_VALID_TRH      = 0x02,
    TREND_VALID_PM       = 0x04,
    TREND_GAP_BEFORE_CO2 = 0x10,
    TREND_GAP_BEFORE_TRH = 0x20,
    TREND_GAP_BEFORE_PM  = 0x40,
};

struct TrendSlot {
    uint16_t co2Ppm;
    int16_t  tempX10;
    uint16_t humiX10;
    uint16_t pm25Ug;
    uint16_t pm10Ug;
    uint8_t  validMask;
};

struct BucketAccum {
    uint32_t startMs;
    bool     hasAnchor;
    uint8_t  gapBeforeMask;
    uint32_t co2Sum;
    int32_t  tempSum;
    uint32_t humiSum;
    uint16_t co2Cnt;
    uint16_t trhCnt;
    uint32_t pm25Sum;
    uint32_t pm10Sum;
    uint16_t pmCnt;
};

struct Scd40Sample {
    uint16_t co2Ppm;
    int16_t  tempX10;  // 0.1 C (signed, supports negative temperature)
    uint16_t humiX10;  // 0.1 %RH (0..1000)
};

struct Pms5003Sample {
    uint16_t pm1_0Ug;  // Atmospheric environment PM1.0 (ug/m3)
    uint16_t pm25Ug;   // Atmospheric environment PM2.5 (ug/m3)
    uint16_t pm10Ug;   // Atmospheric environment PM10  (ug/m3)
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
    uint32_t pmFrameCount;
    uint32_t pmCrcErrCount;
    uint32_t pmRxOverflowCount;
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

    // 60-point 1-hour ring buffer (1 min/bucket, pure SRAM, zero Flash wear)
    TrendSlot trend1h[TREND_1H_LEN];
    uint8_t   trend1hHead;
    uint8_t   trend1hCount;

    // 96-point 8-hour ring buffer (5 min/bucket, pure SRAM, zero Flash wear)
    TrendSlot trend8h[TREND_8H_LEN];
    uint8_t   trend8hHead;
    uint8_t   trend8hCount;
};

// Sensirion SCD4x CRC-8 (poly=0x31, init=0xFF, no reflect, xorout=0x00)
uint8_t scd40Crc8(const uint8_t* data, size_t len);

// Parse 3-byte response of get_data_ready_status (0xE4B8).
// Returns true if CRC8 is valid; outReady is true when lower 11 bits are non-zero.
bool scd40ParseDataReady(const uint8_t raw[3], bool& outReady);

// Parse 9-byte response of read_measurement (0xEC05).
// Rejects any CRC8 mismatch or CO2 == 0.
bool scd40ParseMeasurement(const uint8_t raw[9], Scd40Sample& outSample);

// Parse 32-byte Plantower PMS5003 frame (0x42 0x4D, len=28, 16-bit checksum).
// Extracts atmospheric environment PM1.0 / PM2.5 / PM10 (ug/m3).
bool pms5003ParseFrame(const uint8_t raw[PMS5003_FRAME_LEN], Pms5003Sample& outSample);

// Byte-stream resynchronizing parser for PMS5003 32-byte frames.
class Pms5003StreamParser {
public:
    enum FeedResult : uint8_t {
        FEED_NEED_MORE = 0,
        FEED_FRAME_OK  = 1,
        FEED_FRAME_ERR = 2,
    };

    static constexpr uint32_t PARTIAL_TIMEOUT_MS = 500UL;

    Pms5003StreamParser();
    void reset();
    FeedResult feedByte(uint8_t byte, uint32_t nowMs, uint8_t outFrame[PMS5003_FRAME_LEN]);

private:
    uint8_t  buf_[PMS5003_FRAME_LEN];
    uint8_t  pos_;
    uint32_t lastByteMs_;
};

// State name helper (ASCII-only for 5x7 LCD font)
const char* stateLabel(EnvState st);

class EnvCore {
public:
    EnvCore();

    void init(uint32_t nowMs,
              uint32_t periodMs = DEFAULT_PERIOD_MS,
              uint8_t allowedMisses = DEFAULT_ALLOWED_MISS,
              uint32_t trhWarmupMs = TRH_WARMUP_MS,
              uint32_t co2WarmupMs = CO2_WARMUP_MS);

    void setPeriodMs(uint32_t periodMs);
    void setBusProbeResult(bool eepromAck, bool scd40Ack);
    void setScd40Sleeping(bool sleeping, uint32_t nowMs);

    // Enable PMS5003 channel and enter mandatory 30 s warmup.
    void initPm(uint32_t nowMs);
    // Toggle PMS5003 sleep (clears PM valid state & values; wake triggers 30 s warmup).
    void setPmSleeping(bool sleeping, uint32_t nowMs);
    // Feed 32-byte PMS5003 raw frame. Returns true only when published (after warmup).
    bool ingestPms5003Raw(const uint8_t raw[PMS5003_FRAME_LEN], uint32_t nowMs);
    // Report malformed/checksum-failed PMS5003 frame.
    void reportPmFrameError(uint32_t nowMs);
    // Report UART RX ring overflow on PMS5003 channel.
    void reportPmRxOverflow();
    // Remaining warmup seconds (0 if not in ENV_WARMUP).
    uint8_t pmWarmupRemainSec(uint32_t nowMs) const;
    // True once post-boot 1-min CO2 warmup has elapsed (gates trend, 0x83 telemetry, and backlog).
    bool isCo2PublishReady(uint32_t nowMs) const;
    // Remaining CO2 publish warmup seconds (0 once ready).
    uint16_t co2WarmupRemainSec(uint32_t nowMs) const;
    // True once post-boot 3-min TRH warmup has elapsed (gates trend, 0x83 telemetry, and backlog).
    bool isTrhPublishReady(uint32_t nowMs) const;
    // Remaining TRH publish warmup seconds (0 once ready).
    uint16_t trhWarmupRemainSec(uint32_t nowMs) const;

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

    // Access chronological 1h trend sample (archived buckets + live active bucket).
    uint8_t getTrend1hCount() const;
    bool getTrend1hAt(uint8_t idx, TrendSlot& outSlot) const;

    // Access chronological 8h trend sample (archived buckets + live active bucket).
    uint8_t getTrend8hCount() const;
    bool getTrend8hAt(uint8_t idx, TrendSlot& outSlot) const;

private:
    static void resetAccum(BucketAccum& acc, uint32_t nowMs);
    static TrendSlot buildSlotFromAccum(const BucketAccum& acc);
    static void pushSlot(TrendSlot* ring, uint8_t cap, uint8_t& head, uint8_t& count, const TrendSlot& slot);
    static void advanceBuckets(BucketAccum& acc,
                               TrendSlot* ring,
                               uint8_t cap,
                               uint8_t& head,
                               uint8_t& count,
                               uint32_t bucketMs,
                               uint32_t nowMs);
    static uint8_t calcSeriesCount(const BucketAccum& acc, uint8_t archivedCount, uint8_t cap);
    static bool readSeriesAt(const BucketAccum& acc,
                             const TrendSlot* ring,
                             uint8_t cap,
                             uint8_t head,
                             uint8_t archivedCount,
                             uint8_t idx,
                             TrendSlot& outSlot);
    void recordChannelFailure(ChannelMeta& ch);

    EnvSnapshot snap_;
    BucketAccum acc1h_;
    BucketAccum acc8h_;
    uint32_t    pmWarmupStartMs_;
    bool        pmWarmupDone_;
    uint32_t    trhWarmupStartMs_;
    uint32_t    trhWarmupMs_;
    bool        trhWarmupDone_;
    bool        trhTrendEverValid_;
    uint32_t    co2WarmupStartMs_;
    uint32_t    co2WarmupMs_;
    bool        co2WarmupDone_;
    bool        co2TrendEverValid_;
};

} // namespace env_core
