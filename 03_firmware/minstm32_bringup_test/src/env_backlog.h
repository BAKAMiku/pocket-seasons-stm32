#pragma once

#include <stddef.h>
#include <stdint.h>

namespace env_backlog {

constexpr uint8_t  SYNC_VER              = 1;
constexpr uint16_t HOT_CAP               = 180; // 15 min @ 5s (3,240 B)
constexpr uint16_t COLD_CAP              = 600; // 10 h @ 60s (10,800 B)
constexpr uint32_t COLD_BUCKET_SEC       = 60UL;
constexpr uint8_t  MAX_BATCH_RECORDS     = 11;  // floor((220 - 12) / 18) = 11 -> max 210 B payload
constexpr uint16_t RECORD_WIRE_SIZE      = 18;
constexpr uint16_t BACKLOG_HDR_SIZE      = 12;

enum Tier : uint8_t {
    TIER_HOT  = 0,
    TIER_COLD = 1,
};

enum SyncOp : uint8_t {
    OP_BEGIN = 0,
    OP_PULL  = 1,
    OP_ACK   = 2,
    OP_ABORT = 3,
};

enum BacklogMsgType : uint8_t {
    MSG_DATA = 0,
    MSG_END  = 1,
    MSG_ERR  = 2,
};

enum BacklogErr : uint16_t {
    ERR_NONE                = 0,
    ERR_BAD_SESSION         = 1,
    ERR_BAD_TIER            = 2,
    ERR_BAD_BATCH           = 3,
    ERR_OVERWRITTEN_REBUILD = 4,
};

enum RecFlag : uint8_t {
    REC_FLAG_TS_VALID = 0x01,
    REC_FLAG_IS_AGG   = 0x02,
};

enum BacklogFlag : uint8_t {
    BFLAG_HAS_MORE    = 0x10,
    BFLAG_OVERWRITTEN = 0x20,
};

// Packed 18-byte wire & storage record (Little-Endian: <IHHHHhHBB)
struct __attribute__((packed)) EnvBacklogRecord {
    uint32_t ts2000;    // [0..3]   Local calendar seconds since 2000-01-01 00:00:00
    uint16_t seq;       // [4..5]   Per-tier monotonic sequence number
    uint16_t pm25Ug;    // [6..7]   PM2.5 (ug/m3), 0 if invalid
    uint16_t pm10Ug;    // [8..9]   PM10 (ug/m3), 0 if invalid
    uint16_t co2Ppm;    // [10..11] CO2 (ppm), 0 if invalid
    int16_t  tempX10;   // [12..13] 0.1 C (signed), 0 if invalid
    uint16_t humiX10;   // [14..15] 0.1 %RH, 0 if invalid
    uint8_t  status;    // [16]     bit0=PM, bit1=CO2, bit2=TRH, bit3=DEMO
    uint8_t  recFlags;  // [17]     bit0=TS_VALID, bit1=IS_AGG
};

static_assert(sizeof(EnvBacklogRecord) == RECORD_WIRE_SIZE, "EnvBacklogRecord must be 18 bytes");

struct ColdBucketAccum {
    bool     active;
    uint32_t bucketStartTs2000; // Left-closed bucket start aligned to COLD_BUCKET_SEC
    uint32_t lastSampleTs2000;  // Detects clock rollback
    uint32_t co2Sum;
    int32_t  tempSum;
    uint32_t humiSum;
    uint32_t pm25Sum;
    uint32_t pm10Sum;
    uint16_t co2Cnt;
    uint16_t trhCnt;
    uint16_t pmCnt;
};

template <uint16_t CAP>
class BacklogRing {
public:
    BacklogRing() { reset(); }

    void reset() {
        head_        = 0;
        tail_        = 0;
        count_       = 0;
        nextSeq_     = 1;
        totalPushed_ = 0;
        dropped_     = 0;
    }

    // Push a new record; FIFO-overwrites oldest when full.
    // Returns the assigned monotonic push index (totalPushed_ after push).
    uint32_t push(EnvBacklogRecord rec) {
        rec.seq = nextSeq_++;
        buf_[head_] = rec;
        head_ = static_cast<uint16_t>((head_ + 1U) % CAP);
        if (count_ == CAP) {
            tail_ = static_cast<uint16_t>((tail_ + 1U) % CAP);
            dropped_++;
        } else {
            count_++;
        }
        totalPushed_++;
        return totalPushed_;
    }

    uint16_t count() const { return count_; }
    uint32_t totalPushed() const { return totalPushed_; }
    uint32_t oldestPushId() const { return totalPushed_ - count_; }
    uint32_t droppedCount() const { return dropped_; }

    // Read record at logical offset [0..count_-1] from tail_.
    bool at(uint16_t offset, EnvBacklogRecord& outRec) const {
        if (offset >= count_) return false;
        uint16_t idx = static_cast<uint16_t>((tail_ + offset) % CAP);
        outRec = buf_[idx];
        return true;
    }

    // Drop the oldest n records (capped to count_).
    uint16_t popFront(uint16_t n) {
        if (n > count_) n = count_;
        tail_  = static_cast<uint16_t>((tail_ + n) % CAP);
        count_ = static_cast<uint16_t>(count_ - n);
        return n;
    }

private:
    EnvBacklogRecord buf_[CAP];
    uint16_t         head_;
    uint16_t         tail_;
    uint16_t         count_;
    uint16_t         nextSeq_;
    uint32_t         totalPushed_;
    uint32_t         dropped_;
};

struct SyncRequest {
    uint8_t  ver;
    uint8_t  op;
    uint8_t  tier;
    uint8_t  reserved;
    uint16_t sessionId;
    uint16_t batchId;
};

struct SyncResponse {
    uint8_t          msgType;    // BacklogMsgType
    uint8_t          tier;       // Tier
    uint8_t          count;      // 0..MAX_BATCH_RECORDS
    uint8_t          flags;      // BFLAG_HAS_MORE | BFLAG_OVERWRITTEN
    uint16_t         sessionId;
    uint16_t         batchId;
    uint16_t         endSeq;
    uint16_t         aux;        // droppedCount or BacklogErr
    EnvBacklogRecord records[MAX_BATCH_RECORDS];
};

// Serialize a SyncResponse into wire payload (<= 210 B). Returns payload byte length.
uint16_t encodeSyncResponse(const SyncResponse& resp, uint8_t* outBuf, uint16_t outCap);

// Parse 8-byte CMD_ENV_SYNC payload. Returns false on bad length/ver/reserved/op/tier.
bool decodeSyncRequest(const uint8_t* payload, uint16_t len, SyncRequest& outReq);

// Dual-tier pure-SRAM backlog manager + stop-and-wait sync session state machine.
class EnvBacklogManager {
public:
    EnvBacklogManager();

    void resetAll();
    void invalidateSession();

    // Ingest a genuine new measurement event (never call on UI/error ticks).
    // Skips if !rtcSynced, isDemo, or (statusMask & 0x07) == 0.
    bool ingestMeasurement(uint32_t ts2000,
                           bool rtcSynced,
                           uint8_t statusMask,
                           uint16_t pm25,
                           uint16_t pm10,
                           uint16_t co2Ppm,
                           int16_t tempX10,
                           uint16_t humiX10);

    // Flush active cold bucket if time has crossed bucket boundary (optional periodic call).
    void tickClock(uint32_t nowTs2000, bool rtcSynced);

    // Handle an incoming CMD_ENV_SYNC (0x0C) request and produce a CMD_ENV_BACKLOG (0x87) response.
    // Returns false only for OP_ABORT (no reply needed).
    bool handleSyncRequest(const SyncRequest& req, SyncResponse& outResp);

    uint16_t hotCount() const { return hot_.count(); }
    uint16_t coldCount() const { return cold_.count(); }
    uint32_t hotDropped() const { return hot_.droppedCount(); }
    uint32_t coldDropped() const { return cold_.droppedCount(); }

private:
    void flushColdBucket();
    void resetColdAccum();
    bool prepareNextBatch(uint8_t tier, uint16_t sessionId, uint16_t nextBatchId, bool overwriteFlag, SyncResponse& outResp);

    BacklogRing<HOT_CAP>  hot_;
    BacklogRing<COLD_CAP> cold_;
    ColdBucketAccum       coldAcc_;

    // Stop-and-wait sync session state
    bool         sessionActive_;
    uint16_t     activeSessionId_;
    uint8_t      activeTier_;
    uint32_t     snapshotEndPushId_; // Frozen upper bound for this sync session
    bool         hasInflight_;
    uint16_t     inflightBatchId_;
    uint32_t     inflightStartPushId_;
    uint16_t     inflightCount_;
    bool         hasLastResp_;
    uint16_t     lastAckedBatchId_;
    bool         hasLastAcked_;
    SyncResponse lastResp_;          // Idempotent replay cache for duplicate PULL/ACK
};

} // namespace env_backlog
