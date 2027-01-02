#include <cassert>
#include <cstdio>
#include <vector>
#include "../src/cloud_uplink.h"

using namespace ps_cloud;

static std::vector<uint8_t> build0x83Frame(
    uint8_t seq, uint8_t status, uint16_t pm25, uint16_t pm10, uint16_t co2, int16_t tempX10, uint16_t humiX10) {
    uint8_t pay[12];
    pay[0]  = 1;
    pay[1]  = status;
    pay[2]  = (uint8_t)(pm25 & 0xFFu);
    pay[3]  = (uint8_t)((pm25 >> 8) & 0xFFu);
    pay[4]  = (uint8_t)(pm10 & 0xFFu);
    pay[5]  = (uint8_t)((pm10 >> 8) & 0xFFu);
    pay[6]  = (uint8_t)(co2 & 0xFFu);
    pay[7]  = (uint8_t)((co2 >> 8) & 0xFFu);
    pay[8]  = (uint8_t)((uint16_t)tempX10 & 0xFFu);
    pay[9]  = (uint8_t)(((uint16_t)tempX10 >> 8) & 0xFFu);
    pay[10] = (uint8_t)(humiX10 & 0xFFu);
    pay[11] = (uint8_t)((humiX10 >> 8) & 0xFFu);

    uint8_t hdr[5] = {PROTO_VER, CMD_ENV_TELEMETRY, seq, 12, 0};
    uint8_t crcIn[17];
    memcpy(crcIn, hdr, 5);
    memcpy(crcIn + 5, pay, 12);
    uint16_t crc = crc16CcittFalse(crcIn, sizeof(crcIn));

    std::vector<uint8_t> frame;
    frame.push_back(SOF0);
    frame.push_back(SOF1);
    frame.insert(frame.end(), hdr, hdr + 5);
    frame.insert(frame.end(), pay, pay + 12);
    frame.push_back((uint8_t)(crc & 0xFFu));
    frame.push_back((uint8_t)((crc >> 8) & 0xFFu));
    return frame;
}

int main() {
    // 1. Sniffer: garbage + bad CRC + DEMO ignored + PM-only accepted + sticky frames
    EnvTelemetrySniffer sniffer;
    CloudEnvPoint pt = {};
    auto badFrame = build0x83Frame(1, 0x07, 10, 15, 600, 234, 452);
    badFrame.back() ^= 0xFFu; // corrupt CRC
    auto demoFrame = build0x83Frame(2, 0x0F, 10, 15, 600, 234, 452); // DEMO bit set
    auto pmOnlyFrame = build0x83Frame(3, 0x01, 14, 22, 0, 0, 0);

    std::vector<uint8_t> stream = {0x00, 0xAA, 0x12};
    stream.insert(stream.end(), badFrame.begin(), badFrame.end());
    stream.insert(stream.end(), demoFrame.begin(), demoFrame.end());
    stream.insert(stream.end(), pmOnlyFrame.begin(), pmOnlyFrame.end());

    int decoded = 0;
    for (uint8_t b : stream) {
        if (sniffer.feed(b, 5000, pt)) {
            decoded++;
        }
    }
    assert(decoded == 1);
    assert(sniffer.crcErrors() == 1);
    assert(pt.pm25 == 14 && pt.pm10 == 22 && pt.status_mask == 0x01);

    // 2. Unsigned 32-bit mono_ms wraparound backfill (CR03 / CR19)
    CloudEnvQueue<8> q;
    CloudEnvPoint preWrap = {};
    preWrap.mono_ms     = 0xFFFFFF00UL; // 256 ms before wrap
    preWrap.status_mask = 0x07;
    q.push(preWrap);

    // Anchor arrives 10,000 ms later (wrapped past 0xFFFFFFFF to 9744)
    const uint32_t anchorMono = (uint32_t)(0xFFFFFF00UL + 10000UL);
    const uint32_t anchorUtc  = 1767330100UL;
    assert(q.applyNtpAnchor(anchorUtc, anchorMono) == 1);

    CloudEnvPoint batch[4];
    assert(q.peekReadyBatch(batch, 4) == 1);
    assert(batch[0].ts == 1767330090UL);
    assert((batch[0].flags & FLAG_TS_ESTIMATED) != 0);

    // 3. BV01 / BV02 / BV03 JSON parsing + strict continuous prefix dequeue (CR05 / CR13)
    CloudEnvQueue<8> q2;
    for (int i = 0; i < 4; i++) {
        CloudEnvPoint p = {};
        p.ts = 1767330000UL + (uint32_t)i * 5;
        p.status_mask = 0x07;
        q2.push(p); // seqs 1, 2, 3, 4
    }
    uint32_t seqs4[4] = {1, 2, 3, 4};

    // BV03: overlapping acked & rejected -> discard whole response (0 popped)
    BatchAckResult ackOverlap;
    const char* jsonOverlap =
        "{\"ok\":true,\"acked_seqs\":[1,2],\"rejected\":[{\"idx\":1,\"seq\":2,\"reason\":\"same_ts_conflict\"}]}";
    assert(parseBatchAckJson(jsonOverlap, ackOverlap));
    assert(q2.applyServerAck(seqs4, 4, ackOverlap) == 0);
    assert(q2.size() == 4);

    // BV02: missing seq 2 -> stop prefix at seq 1 (only 1 popped)
    BatchAckResult ackMissing;
    const char* jsonMissing =
        "{\"ok\":true,\"acked_seqs\":[1,3],\"rejected\":[{\"idx\":3,\"seq\":4,\"reason\":\"invalid_status\"}]}";
    assert(parseBatchAckJson(jsonMissing, ackMissing));
    assert(q2.applyServerAck(seqs4, 4, ackMissing) == 1);
    assert(q2.size() == 3);

    // Complete ack for remaining seqs [2, 3, 4] with seq 2 rejected as same_ts_conflict
    uint32_t seqs3[3] = {2, 3, 4};
    BatchAckResult ackFull;
    const char* jsonFull =
        "{\"ok\":true,\"server_ts\":1767330060,\"acked_seqs\":[3,4],\"rejected\":[{\"idx\":0,\"seq\":2,\"reason\":\"same_ts_conflict\"}]}";
    assert(parseBatchAckJson(jsonFull, ackFull));
    assert(q2.applyServerAck(seqs3, 3, ackFull) == 3);
    assert(q2.size() == 0);
    assert(q2.rejectedCount() == 1);
    assert(q2.lastOkTs() == 1767330060UL);

    // 4. Ring overwrite while HTTP request is in flight (CR04 / P0-3):
    // Queue capacity = 4. Push seqs 1..4, peek [1,2,3], then push 5,6 (overwriting 1,2!).
    // Applying ack for [1,2,3] MUST only pop seq 3 and leave [4,5,6] intact!
    CloudEnvQueue<4> qWrap;
    for (int i = 0; i < 4; i++) {
        CloudEnvPoint p = {};
        p.ts = 1767330000UL + (uint32_t)i * 5;
        p.status_mask = 0x07;
        qWrap.push(p); // seqs 1, 2, 3, 4
    }
    CloudEnvPoint inflight[3];
    assert(qWrap.peekReadyBatch(inflight, 3) == 3);
    uint32_t inflightSeqs[3] = {inflight[0].seq, inflight[1].seq, inflight[2].seq};

    // Two new samples arrive while HTTP POST is in flight -> overwrite seq 1 and seq 2
    for (int i = 4; i < 6; i++) {
        CloudEnvPoint p = {};
        p.ts = 1767330000UL + (uint32_t)i * 5;
        p.status_mask = 0x07;
        qWrap.push(p); // seqs 5, 6 -> queue now holds [3, 4, 5, 6]
    }
    assert(qWrap.overwrittenCount() == 2);

    BatchAckResult ackInflight;
    assert(parseBatchAckJson("{\"ok\":true,\"acked_seqs\":[1,2,3],\"rejected\":[]}", ackInflight));
    assert(qWrap.applyServerAck(inflightSeqs, 3, ackInflight) == 1); // only seq 3 popped!
    assert(qWrap.size() == 3);

    CloudEnvPoint remain[4];
    assert(qWrap.peekReadyBatch(remain, 4) == 3);
    assert(remain[0].seq == 4 && remain[1].seq == 5 && remain[2].seq == 6);

    std::printf("test_cloud_uplink: ALL PASSED\n");
    return 0;
}
