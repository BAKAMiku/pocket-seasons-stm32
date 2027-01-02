#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace ps_cloud {

constexpr uint8_t  SOF0               = 0xAA;
constexpr uint8_t  SOF1               = 0x55;
constexpr uint8_t  PROTO_VER          = 0x01;
constexpr uint8_t  CMD_ENV_TELEMETRY  = 0x83;
constexpr uint16_t ENV_TELEMETRY_LEN  = 12;
constexpr uint8_t  ENV_STATUS_PM      = 0x01;
constexpr uint8_t  ENV_STATUS_CO2     = 0x02;
constexpr uint8_t  ENV_STATUS_TRH     = 0x04;
constexpr uint8_t  ENV_STATUS_DEMO    = 0x08;
constexpr uint8_t  FLAG_TS_ESTIMATED  = 0x01;

constexpr size_t   MAX_BATCH_POINTS   = 30;
constexpr uint32_t MIN_VALID_UTC      = 1700000000UL;

struct CloudEnvPoint {
    uint32_t seq;          // Monotonic internal sequence number (per boot)
    uint32_t ts;           // UTC Unix seconds (0 before first NTP anchor backfill)
    uint32_t mono_ms;      // millis() when 0x83 was received
    uint16_t pm25;
    uint16_t pm10;
    uint16_t co2;
    int16_t  temp_x10;
    uint16_t humi_x10;
    uint8_t  status_mask;  // Reuses 0x83 status bitmask
    uint8_t  flags;        // bit0 = ts_estimated
};

static_assert(sizeof(CloudEnvPoint) <= 28, "CloudEnvPoint should remain compact (~24 B)");

inline uint16_t crc16CcittFalse(const uint8_t* data, size_t len) {
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint16_t)data[i] << 8;
        for (uint8_t bit = 0; bit < 8; bit++) {
            crc = (crc & 0x8000u) ? (uint16_t)((crc << 1) ^ 0x1021u) : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

// Unified passive 0x83 sniffer used on BOTH TCP passthrough and UART discard paths.
// Handles split packets, sticky frames, and resynchronization after bad frames.
class EnvTelemetrySniffer {
public:
    EnvTelemetrySniffer() { reset(); }

    void reset() {
        st_     = WAIT_SOF0;
        hdrIdx_ = 0;
        payIdx_ = 0;
        payLen_ = 0;
        crcLo_  = 0;
    }

    // Feed 1 byte. Returns true when a valid, non-DEMO, at-least-one-channel-valid 0x83 frame is decoded.
    bool feed(uint8_t b, uint32_t nowMs, CloudEnvPoint& outPt) {
        switch (st_) {
            case WAIT_SOF0:
                if (b == SOF0) st_ = WAIT_SOF1;
                return false;
            case WAIT_SOF1:
                if (b == SOF1) st_ = READ_HDR;
                else if (b == SOF0) st_ = WAIT_SOF1;
                else st_ = WAIT_SOF0;
                hdrIdx_ = 0;
                return false;
            case READ_HDR:
                hdr_[hdrIdx_++] = b;
                if (hdrIdx_ >= 5) {
                    const uint8_t ver  = hdr_[0];
                    const uint8_t cmd  = hdr_[1];
                    payLen_            = (uint16_t)hdr_[3] | ((uint16_t)hdr_[4] << 8);
                    if (ver != PROTO_VER || cmd != CMD_ENV_TELEMETRY || payLen_ != ENV_TELEMETRY_LEN) {
                        st_ = (b == SOF0) ? WAIT_SOF1 : WAIT_SOF0;
                        return false;
                    }
                    payIdx_ = 0;
                    st_     = READ_PAY;
                }
                return false;
            case READ_PAY:
                pay_[payIdx_++] = b;
                if (payIdx_ >= ENV_TELEMETRY_LEN) {
                    st_ = READ_CRC0;
                }
                return false;
            case READ_CRC0:
                crcLo_ = b;
                st_    = READ_CRC1;
                return false;
            case READ_CRC1: {
                const uint16_t rxCrc = (uint16_t)crcLo_ | ((uint16_t)b << 8);
                uint8_t crcBuf[5 + ENV_TELEMETRY_LEN];
                memcpy(crcBuf, hdr_, 5);
                memcpy(crcBuf + 5, pay_, ENV_TELEMETRY_LEN);
                const uint16_t calc = crc16CcittFalse(crcBuf, sizeof(crcBuf));
                st_ = WAIT_SOF0;
                if (calc != rxCrc) {
                    crcErrors_++;
                    return false;
                }
                if (pay_[0] != 1u) {
                    return false;
                }
                const uint8_t status = pay_[1];
                if ((status & ENV_STATUS_DEMO) != 0u || (status & 0x07u) == 0u) {
                    return false;
                }
                outPt.seq         = 0;
                outPt.ts          = 0;
                outPt.mono_ms     = nowMs;
                outPt.pm25        = (uint16_t)pay_[2] | ((uint16_t)pay_[3] << 8);
                outPt.pm10        = (uint16_t)pay_[4] | ((uint16_t)pay_[5] << 8);
                outPt.co2         = (uint16_t)pay_[6] | ((uint16_t)pay_[7] << 8);
                outPt.temp_x10    = (int16_t)((uint16_t)pay_[8] | ((uint16_t)pay_[9] << 8));
                outPt.humi_x10    = (uint16_t)pay_[10] | ((uint16_t)pay_[11] << 8);
                outPt.status_mask = status;
                outPt.flags       = 0;
                decodedFrames_++;
                return true;
            }
        }
        return false;
    }

    uint32_t decodedFrames() const { return decodedFrames_; }
    uint32_t crcErrors()     const { return crcErrors_; }

private:
    enum State : uint8_t { WAIT_SOF0, WAIT_SOF1, READ_HDR, READ_PAY, READ_CRC0, READ_CRC1 };
    State    st_ = WAIT_SOF0;
    uint8_t  hdr_[5] = {0};
    uint8_t  hdrIdx_ = 0;
    uint16_t payLen_ = 0;
    uint16_t payIdx_ = 0;
    uint8_t  pay_[ENV_TELEMETRY_LEN] = {0};
    uint8_t  crcLo_  = 0;
    uint32_t decodedFrames_ = 0;
    uint32_t crcErrors_     = 0;
};

struct RejectedItem {
    int32_t  idx;
    uint32_t seq;
};

struct BatchAckResult {
    bool         ok             = false;
    uint32_t     serverTs       = 0;
    size_t       ackedCount     = 0;
    uint32_t     ackedSeqs[MAX_BATCH_POINTS] = {0};
    size_t       rejectedCount  = 0;
    RejectedItem rejected[MAX_BATCH_POINTS]  = {};
};

// Zero-allocation parser for POST /api/v1/env/batch JSON response.
inline bool parseBatchAckJson(const char* json, BatchAckResult& out) {
    out = BatchAckResult{};
    if (!json) return false;

    // 1) "ok": true
    const char* pOk = strstr(json, "\"ok\"");
    if (!pOk) return false;
    const char* pColon = strchr(pOk + 4, ':');
    if (!pColon) return false;
    pColon++;
    while (*pColon == ' ' || *pColon == '\t' || *pColon == '\r' || *pColon == '\n') pColon++;
    if (strncmp(pColon, "true", 4) != 0) {
        return false;
    }
    out.ok = true;

    // 2) optional "server_ts": <uint>
    const char* pSts = strstr(json, "\"server_ts\"");
    if (pSts) {
        const char* c = strchr(pSts + 11, ':');
        if (c) {
            c++;
            while (*c == ' ' || *c == '\t') c++;
            uint32_t v = 0;
            while (*c >= '0' && *c <= '9') {
                v = v * 10u + (uint32_t)(*c - '0');
                c++;
            }
            out.serverTs = v;
        }
    }

    // 3) "acked_seqs": [101, 103]
    const char* pAck = strstr(json, "\"acked_seqs\"");
    if (!pAck) return false;
    const char* pArr = strchr(pAck + 12, '[');
    if (!pArr) return false;
    const char* p = pArr + 1;
    while (*p && *p != ']') {
        while (*p && (*p == ' ' || *p == ',' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
        if (*p == ']') break;
        if (*p < '0' || *p > '9') return false;
        uint32_t val = 0;
        while (*p >= '0' && *p <= '9') {
            val = val * 10u + (uint32_t)(*p - '0');
            p++;
        }
        if (out.ackedCount >= MAX_BATCH_POINTS) return false;
        out.ackedSeqs[out.ackedCount++] = val;
    }
    if (*p != ']') return false;

    // 4) "rejected": [{"idx": 1, "seq": 102, "reason": "..."}]
    const char* pRej = strstr(json, "\"rejected\"");
    if (!pRej) return false;
    const char* pRejArr = strchr(pRej + 10, '[');
    if (!pRejArr) return false;
    p = pRejArr + 1;
    while (*p && *p != ']') {
        while (*p && *p != '{' && *p != ']') p++;
        if (*p == ']') break;
        const char* objEnd = strchr(p, '}');
        if (!objEnd) return false;

        int32_t  idxVal = -1;
        uint32_t seqVal = 0;
        bool     hasIdx = false;
        bool     hasSeq = false;

        const char* pIdx = strstr(p, "\"idx\"");
        if (pIdx && pIdx < objEnd) {
            const char* c = strchr(pIdx + 5, ':');
            if (c && c < objEnd) {
                c++;
                while (c < objEnd && (*c == ' ' || *c == '\t')) c++;
                if (c < objEnd && *c >= '0' && *c <= '9') {
                    int32_t v = 0;
                    while (c < objEnd && *c >= '0' && *c <= '9') {
                        v = v * 10 + (*c - '0');
                        c++;
                    }
                    idxVal = v;
                    hasIdx = true;
                }
            }
        }
        const char* pSeq = strstr(p, "\"seq\"");
        if (pSeq && pSeq < objEnd) {
            const char* c = strchr(pSeq + 5, ':');
            if (c && c < objEnd) {
                c++;
                while (c < objEnd && (*c == ' ' || *c == '\t')) c++;
                if (c < objEnd && *c >= '0' && *c <= '9') {
                    uint32_t v = 0;
                    while (c < objEnd && *c >= '0' && *c <= '9') {
                        v = v * 10u + (uint32_t)(*c - '0');
                        c++;
                    }
                    seqVal = v;
                    hasSeq = true;
                }
            }
        }
        if (!hasIdx || !hasSeq || out.rejectedCount >= MAX_BATCH_POINTS) {
            return false;
        }
        out.rejected[out.rejectedCount++] = {idxVal, seqVal};
        p = objEnd + 1;
    }
    return (*p == ']');
}

// Monotonic-sequence SRAM ring queue with unsigned mono_ms backfill and strict continuous-prefix dequeue.
template <size_t CAP>
class CloudEnvQueue {
public:
    CloudEnvQueue() { reset(); }

    void reset() {
        head_             = 0;
        count_            = 0;
        nextSeq_          = 1;
        overwrittenCount_ = 0;
        rejectedCount_    = 0;
        retryCount_       = 0;
        clockJumpCount_   = 0;
        lastOkTs_         = 0;
        hasNtpAnchor_     = false;
    }

    uint32_t push(CloudEnvPoint pt) {
        pt.seq = nextSeq_++;
        if (nextSeq_ == 0) nextSeq_ = 1; // avoid 0 sentinel

        if (count_ == CAP) {
            // Ring full: overwrite oldest at head_ and advance head_
            buf_[head_] = pt;
            head_       = (head_ + 1) % CAP;
            overwrittenCount_++;
        } else {
            const size_t tail = (head_ + count_) % CAP;
            buf_[tail] = pt;
            count_++;
        }
        return pt.seq;
    }

    // Backfill queued items that arrived before NTP sync using unsigned 32-bit mono_ms delta (CR03 / CR19).
    size_t applyNtpAnchor(uint32_t anchorUtc, uint32_t anchorMonoMs) {
        if (anchorUtc < MIN_VALID_UTC) return 0;
        hasNtpAnchor_ = true;
        size_t updated = 0;
        for (size_t i = 0; i < count_; i++) {
            CloudEnvPoint& pt = buf_[(head_ + i) % CAP];
            if (pt.ts == 0) {
                const uint32_t elapsedMs  = (uint32_t)(anchorMonoMs - pt.mono_ms);
                const uint32_t elapsedSec = elapsedMs / 1000UL;
                if (anchorUtc > elapsedSec && (anchorUtc - elapsedSec) >= MIN_VALID_UTC) {
                    pt.ts    = anchorUtc - elapsedSec;
                    pt.flags |= FLAG_TS_ESTIMATED;
                    updated++;
                }
            }
        }
        return updated;
    }

    // Copy up to maxCount ready (ts > 0) points from queue head under short lock.
    size_t peekReadyBatch(CloudEnvPoint* outBuf, size_t maxCount) const {
        if (!outBuf || maxCount == 0) return 0;
        if (maxCount > MAX_BATCH_POINTS) maxCount = MAX_BATCH_POINTS;
        size_t got = 0;
        for (size_t i = 0; i < count_ && got < maxCount; i++) {
            const CloudEnvPoint& pt = buf_[(head_ + i) % CAP];
            if (pt.ts == 0) break; // preserve ordering; wait for NTP anchor
            outBuf[got++] = pt;
        }
        return got;
    }

    // Validate response invariants (v1.3 P0-1) and pop ONLY the confirmed continuous prefix,
    // skipping any older entries already overwritten while HTTP I/O was in flight.
    size_t applyServerAck(const uint32_t* batchSeqs, size_t batchCount, const BatchAckResult& ack) {
        if (!ack.ok || !batchSeqs || batchCount == 0 || batchCount > MAX_BATCH_POINTS) {
            return 0;
        }
        bool isAcked[MAX_BATCH_POINTS]    = {false};
        bool isRejected[MAX_BATCH_POINTS] = {false};

        auto findInBatch = [&](uint32_t seq) -> int {
            for (size_t i = 0; i < batchCount; i++) {
                if (batchSeqs[i] == seq) return (int)i;
            }
            return -1;
        };

        for (size_t i = 0; i < ack.ackedCount; i++) {
            int pos = findInBatch(ack.ackedSeqs[i]);
            if (pos < 0 || isAcked[pos]) return 0; // out-of-batch or duplicate
            isAcked[pos] = true;
        }
        for (size_t i = 0; i < ack.rejectedCount; i++) {
            const int32_t idx  = ack.rejected[i].idx;
            const uint32_t seq = ack.rejected[i].seq;
            if (idx < 0 || (size_t)idx >= batchCount || batchSeqs[idx] != seq) return 0;
            if (isRejected[idx] || isAcked[idx]) return 0; // overlap -> discard whole response!
            isRejected[idx] = true;
        }

        // Compute continuous terminal prefix length
        size_t prefixLen = 0;
        size_t prefixRejected = 0;
        while (prefixLen < batchCount && (isAcked[prefixLen] || isRejected[prefixLen])) {
            if (isRejected[prefixLen]) prefixRejected++;
            prefixLen++;
        }
        if (prefixLen == 0) return 0;

        rejectedCount_ += (uint32_t)prefixRejected;
        if (ack.serverTs >= MIN_VALID_UTC) {
            lastOkTs_ = ack.serverTs;
        }

        // Pop only entries still in queue matching the confirmed prefix (safe under ring overwrite!)
        size_t popped = 0;
        for (size_t i = 0; i < prefixLen && count_ > 0; i++) {
            const uint32_t targetSeq = batchSeqs[i];
            const uint32_t headSeq   = buf_[head_].seq;
            if (headSeq == targetSeq) {
                head_ = (head_ + 1) % CAP;
                count_--;
                popped++;
            } else if ((int32_t)(headSeq - targetSeq) > 0) {
                // Already overwritten by newer samples during in-flight HTTP request: skip safely
                continue;
            } else {
                // Queue head is older than batch[i]: do not advance past unconfirmed entry
                break;
            }
        }
        return popped;
    }

    void noteRetry()     { retryCount_++; }
    void noteClockJump() { clockJumpCount_++; }

    size_t   size()             const { return count_; }
    size_t   capacity()         const { return CAP; }
    uint32_t overwrittenCount() const { return overwrittenCount_; }
    uint32_t rejectedCount()    const { return rejectedCount_; }
    uint32_t retryCount()       const { return retryCount_; }
    uint32_t clockJumpCount()   const { return clockJumpCount_; }
    uint32_t lastOkTs()         const { return lastOkTs_; }
    bool     hasNtpAnchor()     const { return hasNtpAnchor_; }

    uint32_t oldestAgeSec(uint32_t nowMs) const {
        if (count_ == 0) return 0;
        return (uint32_t)(nowMs - buf_[head_].mono_ms) / 1000UL;
    }

private:
    CloudEnvPoint buf_[CAP];
    size_t   head_             = 0;
    size_t   count_            = 0;
    uint32_t nextSeq_          = 1;
    uint32_t overwrittenCount_ = 0;
    uint32_t rejectedCount_    = 0;
    uint32_t retryCount_       = 0;
    uint32_t clockJumpCount_   = 0;
    uint32_t lastOkTs_         = 0;
    bool     hasNtpAnchor_     = false;
};

} // namespace ps_cloud
