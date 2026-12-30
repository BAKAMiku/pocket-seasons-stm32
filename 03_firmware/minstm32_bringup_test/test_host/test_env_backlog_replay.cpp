#include "../src/env_backlog.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

using namespace env_backlog;

static int g_failures = 0;

#define EXPECT_TRUE(cond)                                                                    \
    do {                                                                                     \
        if (!(cond)) {                                                                       \
            fprintf(stderr, "[FAIL] %s:%d: expected true: %s\n", __FILE__, __LINE__, #cond); \
            g_failures++;                                                                    \
        }                                                                                    \
    } while (0)

#define EXPECT_EQ(a, b)                                                   \
    do {                                                                  \
        long _a = (long)(a);                                              \
        long _b = (long)(b);                                              \
        if (_a != _b) {                                                   \
            fprintf(stderr, "[FAIL] %s:%d: %s (%ld) != %s (%ld)\n",       \
                    __FILE__, __LINE__, #a, _a, #b, _b);                  \
            g_failures++;                                                 \
        }                                                                 \
    } while (0)

// T08: Verify exact 18B R07 golden wire vector
static void testGoldenWireVector() {
    SyncResponse resp = {};
    resp.msgType   = MSG_DATA;
    resp.tier      = TIER_HOT;
    resp.count     = 1;
    resp.flags     = 0;
    resp.sessionId = 1;
    resp.batchId   = 0;
    resp.endSeq    = 1;
    resp.aux       = 0;
    resp.records[0].ts2000   = 0x01020304UL;
    resp.records[0].seq      = 1;
    resp.records[0].pm25Ug   = 0;
    resp.records[0].pm10Ug   = 0;
    resp.records[0].co2Ppm   = 600;
    resp.records[0].tempX10  = -15;
    resp.records[0].humiX10  = 500;
    resp.records[0].status   = 0x06;
    resp.records[0].recFlags = REC_FLAG_TS_VALID;

    uint8_t buf[64];
    uint16_t n = encodeSyncResponse(resp, buf, sizeof(buf));
    EXPECT_EQ(n, BACKLOG_HDR_SIZE + RECORD_WIRE_SIZE);

    const uint8_t expectedRec[18] = {
        0x04, 0x03, 0x02, 0x01,
        0x01, 0x00,
        0x00, 0x00,
        0x00, 0x00,
        0x58, 0x02,
        0xF1, 0xFF,
        0xF4, 0x01,
        0x06, 0x01
    };
    EXPECT_EQ(memcmp(&buf[BACKLOG_HDR_SIZE], expectedRec, 18), 0);
}

// T07 + T01: Bucket lifecycle, negative temp rounding, skip unsynced/DEMO, rollback split
static void testIngestAndColdBucketLifecycle() {
    EnvBacklogManager mgr;
    // Unsynced / DEMO / invalid status must be rejected
    EXPECT_TRUE(!mgr.ingestMeasurement(851947200UL, false, 0x06, 0, 0, 600, 200, 500));
    EXPECT_TRUE(!mgr.ingestMeasurement(851947200UL, true, 0x0E, 0, 0, 600, 200, 500)); // DEMO
    EXPECT_TRUE(!mgr.ingestMeasurement(851947200UL, true, 0x00, 0, 0, 600, 200, 500)); // no valid
    EXPECT_EQ(mgr.hotCount(), 0);
    EXPECT_EQ(mgr.coldCount(), 0);

    // 12 samples in minute [851947200, 851947260) with negative temp (-1.5 C -> -15)
    for (int i = 0; i < 12; i++) {
        EXPECT_TRUE(mgr.ingestMeasurement(
            851947200UL + (uint32_t)i * 5UL, true, 0x06, 0, 0, (uint16_t)(600 + i), -15, 500));
    }
    EXPECT_EQ(mgr.hotCount(), 12);
    EXPECT_EQ(mgr.coldCount(), 0); // Still active minute

    // Advance clock past minute boundary with an empty minute -> flushes 1 bucket, no empty bucket created
    mgr.tickClock(851947380UL, true);
    EXPECT_EQ(mgr.coldCount(), 1);

    // Rollback by 120s into an earlier minute -> splits cleanly without mixing buckets
    EXPECT_TRUE(mgr.ingestMeasurement(851947260UL, true, 0x06, 0, 0, 700, 100, 400));
    EXPECT_TRUE(mgr.ingestMeasurement(851947140UL, true, 0x06, 0, 0, 800, 120, 450)); // rollback!
    EXPECT_EQ(mgr.coldCount(), 2);
}

// T03 + T04: Stop-and-wait BEGIN/ACK/dup-ACK/wrong-session/in-flight FIFO overwrite
static void testStopAndWaitAndInflightOverwrite() {
    EnvBacklogManager mgr;
    // Push 15 samples into hot ring
    for (int i = 0; i < 15; i++) {
        mgr.ingestMeasurement(851947200UL + (uint32_t)i * 5UL, true, 0x06, 0, 0, (uint16_t)(500 + i), 200, 500);
    }
    EXPECT_EQ(mgr.hotCount(), 15);

    SyncRequest req = { SYNC_VER, OP_BEGIN, TIER_HOT, 0, 42, 0 };
    SyncResponse r0 = {};
    EXPECT_TRUE(mgr.handleSyncRequest(req, r0));
    EXPECT_EQ(r0.msgType, MSG_DATA);
    EXPECT_EQ(r0.count, MAX_BATCH_RECORDS); // 11
    EXPECT_TRUE((r0.flags & BFLAG_HAS_MORE) != 0);

    // Wrong session rejected without moving tail
    SyncRequest badSess = { SYNC_VER, OP_ACK, TIER_HOT, 0, 99, 0 };
    SyncResponse rErr = {};
    EXPECT_TRUE(mgr.handleSyncRequest(badSess, rErr));
    EXPECT_EQ(rErr.msgType, MSG_ERR);
    EXPECT_EQ(rErr.aux, ERR_BAD_SESSION);
    EXPECT_EQ(mgr.hotCount(), 15);

    // Valid ACK batch 0 -> releases 11, returns remaining 4
    SyncRequest ack0 = { SYNC_VER, OP_ACK, TIER_HOT, 0, 42, 0 };
    SyncResponse r1 = {};
    EXPECT_TRUE(mgr.handleSyncRequest(ack0, r1));
    EXPECT_EQ(r1.msgType, MSG_DATA);
    EXPECT_EQ(r1.batchId, 1);
    EXPECT_EQ(r1.count, 4);
    EXPECT_EQ(mgr.hotCount(), 4);

    // Duplicate ACK batch 0 -> replays r1 without double-popping!
    SyncResponse r1Dup = {};
    EXPECT_TRUE(mgr.handleSyncRequest(ack0, r1Dup));
    EXPECT_EQ(r1Dup.batchId, 1);
    EXPECT_EQ(r1Dup.count, 4);
    EXPECT_EQ(mgr.hotCount(), 4);

    // Valid ACK batch 1 -> END
    SyncRequest ack1 = { SYNC_VER, OP_ACK, TIER_HOT, 0, 42, 1 };
    SyncResponse rEnd = {};
    EXPECT_TRUE(mgr.handleSyncRequest(ack1, rEnd));
    EXPECT_EQ(rEnd.msgType, MSG_END);
    EXPECT_EQ(mgr.hotCount(), 0);

    // Test FIFO overwrite while batch 0 is in-flight
    for (int i = 0; i < HOT_CAP; i++) {
        mgr.ingestMeasurement(851950000UL + (uint32_t)i * 5UL, true, 0x06, 0, 0, 600, 200, 500);
    }
    SyncRequest beg2 = { SYNC_VER, OP_BEGIN, TIER_HOT, 0, 43, 0 };
    SyncResponse rb0 = {};
    EXPECT_TRUE(mgr.handleSyncRequest(beg2, rb0));
    EXPECT_EQ(rb0.count, MAX_BATCH_RECORDS);

    // Push 20 more records while batch 0 (11 records) is in-flight -> entire in-flight batch overwritten!
    for (int i = 0; i < 20; i++) {
        mgr.ingestMeasurement(851960000UL + (uint32_t)i * 5UL, true, 0x06, 0, 0, 650, 210, 510);
    }
    SyncRequest ackOvw = { SYNC_VER, OP_ACK, TIER_HOT, 0, 43, 0 };
    SyncResponse rb1 = {};
    EXPECT_TRUE(mgr.handleSyncRequest(ackOvw, rb1));
    EXPECT_TRUE((rb1.flags & BFLAG_OVERWRITTEN) != 0);
    // Count must still be HOT_CAP (did NOT blindly pop new tail!)
    EXPECT_EQ(mgr.hotCount(), HOT_CAP);
}

int main() {
    testGoldenWireVector();
    testIngestAndColdBucketLifecycle();
    testStopAndWaitAndInflightOverwrite();

    if (g_failures == 0) {
        printf("[PASS] All 3 env_backlog replay test suites passed!\n");
        return 0;
    }
    fprintf(stderr, "[FAIL] %d assertion(s) failed.\n", g_failures);
    return 1;
}
