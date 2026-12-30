#include "env_backlog.h"

#include <string.h>

namespace env_backlog {

namespace {

constexpr uint8_t STATUS_PM_BIT   = 0x01;
constexpr uint8_t STATUS_CO2_BIT  = 0x02;
constexpr uint8_t STATUS_TRH_BIT  = 0x04;
constexpr uint8_t STATUS_DEMO_BIT = 0x08;

static inline void wrU16LE(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

static inline void wrU32LE(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

static inline uint16_t rdU16LE(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

static inline int16_t roundDivSigned(int32_t sum, uint16_t cnt) {
    if (cnt == 0) return 0;
    int32_t half = static_cast<int32_t>(cnt) / 2;
    int32_t q = (sum >= 0) ? ((sum + half) / static_cast<int32_t>(cnt))
                           : ((sum - half) / static_cast<int32_t>(cnt));
    if (q > 32767) q = 32767;
    if (q < -32768) q = -32768;
    return static_cast<int16_t>(q);
}

static inline uint16_t roundDivUnsigned(uint32_t sum, uint16_t cnt) {
    if (cnt == 0) return 0;
    uint32_t q = (sum + (cnt / 2U)) / cnt;
    if (q > 65535UL) q = 65535UL;
    return static_cast<uint16_t>(q);
}

static inline uint16_t clampU16(uint32_t v) {
    return (v > 65535UL) ? 65535U : static_cast<uint16_t>(v);
}

static void makeErrResponse(uint8_t tier, uint16_t sessionId, uint16_t batchId, uint16_t errCode, SyncResponse& outResp) {
    memset(&outResp, 0, sizeof(outResp));
    outResp.msgType   = MSG_ERR;
    outResp.tier      = tier;
    outResp.count     = 0;
    outResp.flags     = 0;
    outResp.sessionId = sessionId;
    outResp.batchId   = batchId;
    outResp.endSeq    = 0;
    outResp.aux       = errCode;
}

} // namespace

bool decodeSyncRequest(const uint8_t* payload, uint16_t len, SyncRequest& outReq) {
    if (payload == nullptr || len != 8) return false;
    outReq.ver       = payload[0];
    outReq.op        = payload[1];
    outReq.tier      = payload[2];
    outReq.reserved  = payload[3];
    outReq.sessionId = rdU16LE(&payload[4]);
    outReq.batchId   = rdU16LE(&payload[6]);

    if (outReq.ver != SYNC_VER) return false;
    if (outReq.reserved != 0) return false;
    if (outReq.op > OP_ABORT) return false;
    if (outReq.tier > TIER_COLD) return false;
    if (outReq.op != OP_ABORT && outReq.sessionId == 0) return false;
    if (outReq.op == OP_BEGIN && outReq.batchId != 0) return false;
    return true;
}

uint16_t encodeSyncResponse(const SyncResponse& resp, uint8_t* outBuf, uint16_t outCap) {
    const uint8_t cnt = (resp.count <= MAX_BATCH_RECORDS) ? resp.count : MAX_BATCH_RECORDS;
    const uint16_t totalLen = static_cast<uint16_t>(BACKLOG_HDR_SIZE + static_cast<uint16_t>(cnt) * RECORD_WIRE_SIZE);
    if (outBuf == nullptr || outCap < totalLen) return 0;

    outBuf[0] = SYNC_VER;
    outBuf[1] = resp.msgType;
    outBuf[2] = resp.tier;
    outBuf[3] = static_cast<uint8_t>((cnt & 0x0Fu) | (resp.flags & 0x30u));
    wrU16LE(&outBuf[4], resp.sessionId);
    wrU16LE(&outBuf[6], resp.batchId);
    wrU16LE(&outBuf[8], resp.endSeq);
    wrU16LE(&outBuf[10], resp.aux);

    for (uint8_t i = 0; i < cnt; i++) {
        uint8_t* dst = &outBuf[BACKLOG_HDR_SIZE + static_cast<uint16_t>(i) * RECORD_WIRE_SIZE];
        const EnvBacklogRecord& r = resp.records[i];
        wrU32LE(&dst[0], r.ts2000);
        wrU16LE(&dst[4], r.seq);
        wrU16LE(&dst[6], r.pm25Ug);
        wrU16LE(&dst[8], r.pm10Ug);
        wrU16LE(&dst[10], r.co2Ppm);
        wrU16LE(&dst[12], static_cast<uint16_t>(r.tempX10));
        wrU16LE(&dst[14], r.humiX10);
        dst[16] = r.status;
        dst[17] = r.recFlags;
    }
    return totalLen;
}

EnvBacklogManager::EnvBacklogManager() {
    resetAll();
}

void EnvBacklogManager::resetColdAccum() {
    memset(&coldAcc_, 0, sizeof(coldAcc_));
}

void EnvBacklogManager::resetAll() {
    hot_.reset();
    cold_.reset();
    resetColdAccum();
    invalidateSession();
}

void EnvBacklogManager::invalidateSession() {
    sessionActive_       = false;
    activeSessionId_     = 0;
    activeTier_          = TIER_HOT;
    snapshotEndPushId_   = 0;
    hasInflight_         = false;
    inflightBatchId_     = 0;
    inflightStartPushId_ = 0;
    inflightCount_       = 0;
    hasLastResp_         = false;
    lastAckedBatchId_    = 0;
    hasLastAcked_        = false;
    memset(&lastResp_, 0, sizeof(lastResp_));
}

void EnvBacklogManager::flushColdBucket() {
    if (!coldAcc_.active) return;

    uint8_t st = 0;
    if (coldAcc_.pmCnt > 0) st |= STATUS_PM_BIT;
    if (coldAcc_.co2Cnt > 0) st |= STATUS_CO2_BIT;
    if (coldAcc_.trhCnt > 0) st |= STATUS_TRH_BIT;

    if (st != 0) {
        EnvBacklogRecord rec = {};
        rec.ts2000   = coldAcc_.bucketStartTs2000;
        rec.pm25Ug   = (st & STATUS_PM_BIT)  ? roundDivUnsigned(coldAcc_.pm25Sum, coldAcc_.pmCnt) : 0u;
        rec.pm10Ug   = (st & STATUS_PM_BIT)  ? roundDivUnsigned(coldAcc_.pm10Sum, coldAcc_.pmCnt) : 0u;
        rec.co2Ppm   = (st & STATUS_CO2_BIT) ? roundDivUnsigned(coldAcc_.co2Sum, coldAcc_.co2Cnt) : 0u;
        rec.tempX10  = (st & STATUS_TRH_BIT) ? roundDivSigned(coldAcc_.tempSum, coldAcc_.trhCnt) : 0;
        rec.humiX10  = (st & STATUS_TRH_BIT) ? roundDivUnsigned(coldAcc_.humiSum, coldAcc_.trhCnt) : 0u;
        rec.status   = st;
        rec.recFlags = REC_FLAG_TS_VALID | REC_FLAG_IS_AGG;
        cold_.push(rec);
    }
    resetColdAccum();
}

void EnvBacklogManager::tickClock(uint32_t nowTs2000, bool rtcSynced) {
    if (!rtcSynced || !coldAcc_.active) return;
    // Split/flush bucket on rollback or crossing bucket boundary [start, start + 60)
    if (nowTs2000 < coldAcc_.lastSampleTs2000 ||
        nowTs2000 >= coldAcc_.bucketStartTs2000 + COLD_BUCKET_SEC) {
        flushColdBucket();
    }
}

bool EnvBacklogManager::ingestMeasurement(uint32_t ts2000,
                                          bool rtcSynced,
                                          uint8_t statusMask,
                                          uint16_t pm25,
                                          uint16_t pm10,
                                          uint16_t co2Ppm,
                                          int16_t tempX10,
                                          uint16_t humiX10) {
    const uint8_t cleanStatus = static_cast<uint8_t>(statusMask & 0x0Fu);
    if (!rtcSynced || ts2000 == 0UL) return false;
    if ((cleanStatus & STATUS_DEMO_BIT) != 0u) return false;
    if ((cleanStatus & (STATUS_PM_BIT | STATUS_CO2_BIT | STATUS_TRH_BIT)) == 0u) return false;

    const bool pmOk  = (cleanStatus & STATUS_PM_BIT) != 0u;
    const bool co2Ok = (cleanStatus & STATUS_CO2_BIT) != 0u;
    const bool trhOk = (cleanStatus & STATUS_TRH_BIT) != 0u;

    // 1. Always push raw 5s sample into Hot Ring
    EnvBacklogRecord hotRec = {};
    hotRec.ts2000   = ts2000;
    hotRec.pm25Ug   = pmOk ? pm25 : 0u;
    hotRec.pm10Ug   = pmOk ? pm10 : 0u;
    hotRec.co2Ppm   = co2Ok ? co2Ppm : 0u;
    hotRec.tempX10  = trhOk ? tempX10 : 0;
    hotRec.humiX10  = trhOk ? humiX10 : 0u;
    hotRec.status   = cleanStatus;
    hotRec.recFlags = REC_FLAG_TS_VALID;
    hot_.push(hotRec);

    // 2. Accumulate into Cold Ring [bucketStart, bucketStart + 60)
    const uint32_t bucketStart = (ts2000 / COLD_BUCKET_SEC) * COLD_BUCKET_SEC;
    if (coldAcc_.active) {
        // Clock rollback or new bucket boundary -> flush previous bucket first
        if (ts2000 < coldAcc_.lastSampleTs2000 || bucketStart != coldAcc_.bucketStartTs2000) {
            flushColdBucket();
        }
    }
    if (!coldAcc_.active) {
        coldAcc_.active            = true;
        coldAcc_.bucketStartTs2000 = bucketStart;
    }
    coldAcc_.lastSampleTs2000 = ts2000;
    if (pmOk) {
        coldAcc_.pm25Sum += pm25;
        coldAcc_.pm10Sum += pm10;
        coldAcc_.pmCnt++;
    }
    if (co2Ok) {
        coldAcc_.co2Sum += co2Ppm;
        coldAcc_.co2Cnt++;
    }
    if (trhOk) {
        coldAcc_.tempSum += static_cast<int32_t>(tempX10);
        coldAcc_.humiSum += humiX10;
        coldAcc_.trhCnt++;
    }
    return true;
}

bool EnvBacklogManager::prepareNextBatch(uint8_t tier,
                                         uint16_t sessionId,
                                         uint16_t nextBatchId,
                                         bool overwriteFlag,
                                         SyncResponse& outResp) {
    memset(&outResp, 0, sizeof(outResp));
    outResp.tier      = tier;
    outResp.sessionId = sessionId;
    outResp.batchId   = nextBatchId;

    const uint32_t oldestId = (tier == TIER_HOT) ? hot_.oldestPushId() : cold_.oldestPushId();
    const uint32_t dropped  = (tier == TIER_HOT) ? hot_.droppedCount() : cold_.droppedCount();
    const uint16_t curCount = (tier == TIER_HOT) ? hot_.count()        : cold_.count();
    outResp.aux = clampU16(dropped);

    uint32_t availInSnapshot = 0;
    if (snapshotEndPushId_ > oldestId) {
        availInSnapshot = snapshotEndPushId_ - oldestId;
        if (availInSnapshot > curCount) {
            availInSnapshot = curCount;
        }
    }

    if (availInSnapshot == 0) {
        outResp.msgType = MSG_END;
        outResp.count   = 0;
        outResp.flags   = overwriteFlag ? BFLAG_OVERWRITTEN : 0u;
        outResp.endSeq  = 0;
        hasInflight_    = false;
        inflightCount_  = 0;
        lastResp_       = outResp;
        hasLastResp_    = true;
        return true;
    }

    const uint8_t take = (availInSnapshot > MAX_BATCH_RECORDS)
                             ? MAX_BATCH_RECORDS
                             : static_cast<uint8_t>(availInSnapshot);
    for (uint8_t i = 0; i < take; i++) {
        if (tier == TIER_HOT) {
            hot_.at(i, outResp.records[i]);
        } else {
            cold_.at(i, outResp.records[i]);
        }
    }

    outResp.msgType = MSG_DATA;
    outResp.count   = take;
    outResp.flags   = static_cast<uint8_t>(
        ((availInSnapshot > take) ? BFLAG_HAS_MORE : 0u) |
        (overwriteFlag ? BFLAG_OVERWRITTEN : 0u));
    outResp.endSeq  = outResp.records[take - 1].seq;

    hasInflight_         = true;
    inflightBatchId_     = nextBatchId;
    inflightStartPushId_ = oldestId;
    inflightCount_       = take;
    lastResp_            = outResp;
    hasLastResp_         = true;
    return true;
}

bool EnvBacklogManager::handleSyncRequest(const SyncRequest& req, SyncResponse& outResp) {
    if (req.op == OP_ABORT) {
        invalidateSession();
        return false;
    }

    if (req.op == OP_BEGIN) {
        // Idempotent retry of BEGIN for the same active session & tier
        if (sessionActive_ && activeSessionId_ == req.sessionId && activeTier_ == req.tier && hasLastResp_ && !hasLastAcked_) {
            outResp = lastResp_;
            return true;
        }
        invalidateSession();
        sessionActive_     = true;
        activeSessionId_   = req.sessionId;
        activeTier_        = req.tier;
        snapshotEndPushId_ = (req.tier == TIER_HOT) ? hot_.totalPushed() : cold_.totalPushed();
        return prepareNextBatch(req.tier, req.sessionId, 0, false, outResp);
    }

    if (!sessionActive_ || req.sessionId != activeSessionId_) {
        makeErrResponse(req.tier, req.sessionId, req.batchId, ERR_BAD_SESSION, outResp);
        return true;
    }
    if (req.tier != activeTier_) {
        makeErrResponse(req.tier, req.sessionId, req.batchId, ERR_BAD_TIER, outResp);
        return true;
    }

    if (req.op == OP_PULL) {
        if (hasLastResp_ && lastResp_.batchId == req.batchId) {
            outResp = lastResp_;
            return true;
        }
        makeErrResponse(req.tier, req.sessionId, req.batchId, ERR_BAD_BATCH, outResp);
        return true;
    }

    if (req.op == OP_ACK) {
        // Duplicate ACK for the immediately preceding batch -> replay last response without double-advancing
        if (hasLastAcked_ && req.batchId == lastAckedBatchId_ && hasLastResp_) {
            outResp = lastResp_;
            return true;
        }
        if (!hasInflight_ || req.batchId != inflightBatchId_) {
            makeErrResponse(req.tier, req.sessionId, req.batchId, ERR_BAD_BATCH, outResp);
            return true;
        }

        // Check whether FIFO overwrite displaced any in-flight records before ACK arrived
        const uint32_t curOldest = (req.tier == TIER_HOT) ? hot_.oldestPushId() : cold_.oldestPushId();
        bool overwritten = false;
        uint16_t toPop = inflightCount_;

        if (curOldest > inflightStartPushId_) {
            overwritten = true;
            uint32_t lost = curOldest - inflightStartPushId_;
            if (lost >= inflightCount_) {
                toPop = 0; // Entire in-flight batch was already overwritten; never skip past new tail!
            } else {
                toPop = static_cast<uint16_t>(inflightCount_ - lost);
            }
            // Rebuild snapshot upper bound so remaining valid records are cleanly delivered
            snapshotEndPushId_ = (req.tier == TIER_HOT) ? hot_.totalPushed() : cold_.totalPushed();
        }

        if (toPop > 0) {
            if (req.tier == TIER_HOT) {
                hot_.popFront(toPop);
            } else {
                cold_.popFront(toPop);
            }
        }

        lastAckedBatchId_ = req.batchId;
        hasLastAcked_     = true;
        const uint16_t nextBatchId = static_cast<uint16_t>(req.batchId + 1U);
        return prepareNextBatch(req.tier, req.sessionId, nextBatchId, overwritten, outResp);
    }

    makeErrResponse(req.tier, req.sessionId, req.batchId, ERR_BAD_BATCH, outResp);
    return true;
}

} // namespace env_backlog
