#include "../src/ir_nec_core.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

using namespace ir_nec;

static int g_failures = 0;

#define EXPECT_TRUE(cond)                                                                   \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            fprintf(stderr, "[FAIL] %s:%d: expected true: %s\n", __FILE__, __LINE__, #cond); \
            g_failures++;                                                                   \
        }                                                                                   \
    } while (0)

#define EXPECT_EQ(a, b)                                                                     \
    do {                                                                                    \
        long _a = (long)(a);                                                                \
        long _b = (long)(b);                                                                \
        if (_a != _b) {                                                                     \
            fprintf(stderr, "[FAIL] %s:%d: %s (%ld) != %s (%ld)\n",                         \
                    __FILE__, __LINE__, #a, _a, #b, _b);                                    \
            g_failures++;                                                                   \
        }                                                                                   \
    } while (0)

// 合成标准 32-bit NEC 帧并喂入解码器，支持脉宽缩放模拟晶振/接收头畸变
static bool feedNecFrame(NecDecoder& dec,
                         uint8_t addrLo,
                         uint8_t addrHi,
                         uint8_t cmd,
                         uint8_t cmdInv,
                         uint32_t nowMs,
                         IrEvent& outEv,
                         int jitterPct = 0) {
    auto scale = [&](uint16_t us) -> uint16_t {
        return (uint16_t)((int32_t)us * (100 + jitterPct) / 100);
    };

    uint32_t bits = (uint32_t)addrLo
                  | ((uint32_t)addrHi << 8)
                  | ((uint32_t)cmd << 16)
                  | ((uint32_t)cmdInv << 24);

    if (dec.feedPulse(true,  scale(9000), nowMs, outEv)) return true;
    if (dec.feedPulse(false, scale(4500), nowMs, outEv)) return true;

    for (uint8_t i = 0; i < 32; i++) {
        bool one = ((bits >> i) & 1UL) != 0;
        if (dec.feedPulse(true,  scale(560), nowMs, outEv)) return true;
        if (dec.feedPulse(false, scale(one ? 1690 : 560), nowMs, outEv)) return true;
    }

    return dec.feedPulse(true, scale(560), nowMs, outEv);
}

static bool feedRepeatFrame(NecDecoder& dec, uint32_t nowMs, IrEvent& outEv) {
    if (dec.feedPulse(true,  9000, nowMs, outEv)) return true;
    if (dec.feedPulse(false, 2250, nowMs, outEv)) return true;
    return dec.feedPulse(true, 560, nowMs, outEv);
}

static void testAlientekKeyMapping() {
    EXPECT_EQ(bitReverse8(0x45), 0xA2);
    EXPECT_EQ(mapAlientekCmd(0x45), KEY_POWER);
    EXPECT_EQ(mapAlientekCmd(0x46), KEY_UP);
    EXPECT_EQ(mapAlientekCmd(0x47), KEY_ALIENTEK);
    EXPECT_EQ(mapAlientekCmd(0x44), KEY_LEFT);
    EXPECT_EQ(mapAlientekCmd(0x40), KEY_PLAY);
    EXPECT_EQ(mapAlientekCmd(0x43), KEY_RIGHT);
    EXPECT_EQ(mapAlientekCmd(0x07), KEY_VOL_DOWN);
    EXPECT_EQ(mapAlientekCmd(0x15), KEY_DOWN);
    EXPECT_EQ(mapAlientekCmd(0x09), KEY_VOL_UP);
    EXPECT_EQ(mapAlientekCmd(0x16), KEY_1);
    EXPECT_EQ(mapAlientekCmd(0x5E), KEY_6);
    EXPECT_EQ(mapAlientekCmd(0x08), KEY_7);
    EXPECT_EQ(mapAlientekCmd(0x42), KEY_0);
    EXPECT_EQ(mapAlientekCmd(0x52), KEY_DELETE);
    EXPECT_TRUE(strcmp(keyName(KEY_POWER), "POWER") == 0);
    EXPECT_TRUE(strcmp(keyName(KEY_PLAY), "PLAY/OK") == 0);
}

static void testStandardNecAndJitter() {
    NecDecoder dec;
    IrEvent ev{};

    // 正点原子 POWER (addr=0x00, ~addr=0xFF, cmd=0x45 -> ATK 162)
    EXPECT_TRUE(feedNecFrame(dec, 0x00, 0xFF, 0x45, (uint8_t)~0x45, 1000, ev, 0));
    EXPECT_EQ(ev.addr, 0xFF00);
    EXPECT_EQ(ev.cmd, 0x45);
    EXPECT_EQ(ev.atkCode, 162);
    EXPECT_EQ(ev.key, KEY_POWER);
    EXPECT_TRUE(!ev.isRepeat);
    EXPECT_EQ(ev.repeatCount, 0);

    // 模拟 40ms 帧间高电平 + +18% 脉宽畸变的 VOL+ (0x09 -> ATK 144)
    EXPECT_TRUE(!dec.feedPulse(false, 40000, 1040, ev));
    EXPECT_TRUE(feedNecFrame(dec, 0x00, 0xFF, 0x09, (uint8_t)~0x09, 1108, ev, +18));
    EXPECT_EQ(ev.key, KEY_VOL_UP);
    EXPECT_EQ(ev.atkCode, 144);

    // -18% 脉宽畸变的 KEY 7 (0x08 -> ATK 16)
    dec.onIdleGap();
    EXPECT_TRUE(feedNecFrame(dec, 0x00, 0xFF, 0x08, (uint8_t)~0x08, 1300, ev, -18));
    EXPECT_EQ(ev.key, KEY_7);
    EXPECT_EQ(ev.atkCode, 16);
    EXPECT_EQ(dec.stats().frameCount, 3);
    EXPECT_EQ(dec.stats().errorCount, 0);
}

static void testExtendedNecAndBadCmdInvRejected() {
    NecDecoder dec;
    IrEvent ev{};

    // 16-bit 扩展地址 (0x12, 0x34) + 合法 cmd/cmdInv -> 应放行
    EXPECT_TRUE(feedNecFrame(dec, 0x12, 0x34, 0x40, (uint8_t)~0x40, 2000, ev));
    EXPECT_EQ(ev.addr, 0x3412);
    EXPECT_EQ(ev.key, KEY_PLAY);

    // 损坏 cmdInv -> 必须拒绝并记 errorCount
    dec.onIdleGap();
    EXPECT_TRUE(!feedNecFrame(dec, 0x00, 0xFF, 0x40, 0x40, 2200, ev));
    EXPECT_EQ(dec.stats().errorCount, 1);
}

static void testRepeatWindowAndOrphanRejection() {
    NecDecoder dec;
    IrEvent ev{};

    // 无前导帧时的孤立 Repeat 必须被拒绝
    EXPECT_TRUE(!feedRepeatFrame(dec, 100, ev));

    // 正常首帧 t=500
    EXPECT_TRUE(feedNecFrame(dec, 0x00, 0xFF, 0x07, (uint8_t)~0x07, 500, ev));
    EXPECT_EQ(ev.key, KEY_VOL_DOWN);

    // t=608 (间隔 108ms <= 180ms) -> 合法 Repeat #1
    EXPECT_TRUE(!dec.feedPulse(false, 40000, 540, ev));
    EXPECT_TRUE(feedRepeatFrame(dec, 608, ev));
    EXPECT_TRUE(ev.isRepeat);
    EXPECT_EQ(ev.key, KEY_VOL_DOWN);
    EXPECT_EQ(ev.repeatCount, 1);

    // t=716 (间隔 108ms) -> 合法 Repeat #2
    dec.onIdleGap();
    EXPECT_TRUE(feedRepeatFrame(dec, 716, ev));
    EXPECT_TRUE(ev.isRepeat);
    EXPECT_EQ(ev.repeatCount, 2);

    // t=1100 (间隔 384ms > 180ms) -> 超时 Repeat 拒绝
    dec.onIdleGap();
    EXPECT_TRUE(!feedRepeatFrame(dec, 1100, ev));
}

static void testGlitchRejectionAndRepeatThrottle() {
    NecDecoder dec;
    IrEvent ev{};

    // 引导码中途插入 90us 尖峰毛刺 -> 必须报错复位，随后正常帧仍可解码
    EXPECT_TRUE(!dec.feedPulse(true, 9000, 100, ev));
    EXPECT_TRUE(!dec.feedPulse(false, 90, 100, ev));
    EXPECT_EQ(dec.stats().errorCount, 1);
    EXPECT_TRUE(feedNecFrame(dec, 0x00, 0xFF, 0x43, (uint8_t)~0x43, 200, ev));
    EXPECT_EQ(ev.key, KEY_RIGHT);

    // RepeatThrottle 验证
    RepeatThrottle throttle;
    IrEvent e0{};
    e0.isRepeat = false; e0.timestampMs = 1000;
    EXPECT_TRUE(throttle.shouldTrigger(e0, true, 150));

    IrEvent e1{};
    e1.isRepeat = true; e1.timestampMs = 1108; // +108ms < 150ms -> 节流拦截
    EXPECT_TRUE(!throttle.shouldTrigger(e1, true, 150));

    IrEvent e2{};
    e2.isRepeat = true; e2.timestampMs = 1216; // +216ms >= 150ms -> 放行
    EXPECT_TRUE(throttle.shouldTrigger(e2, true, 150));

    // allowRepeat=false 时所有连发帧都拦截
    EXPECT_TRUE(!throttle.shouldTrigger(e2, false, 150));
}

static void testBatteryAndErrorDiagnostics() {
    NecDecoder dec;
    IrEvent ev{};

    // 1. 引导码后跟极短尖峰 -> 单独计入 glitchCount，错误原因为 ERR_GLITCH
    EXPECT_TRUE(!dec.feedPulse(true, 9000, 100, ev));
    EXPECT_TRUE(!dec.feedPulse(false, 80, 100, ev));
    EXPECT_EQ(dec.stats().glitchCount, 1);
    EXPECT_EQ(dec.stats().edgeCount, 1);
    EXPECT_EQ(dec.stats().lastError, ERR_GLITCH);
    EXPECT_EQ(dec.stats().lastErrMs, 100);
    EXPECT_TRUE(strcmp(errorName(ERR_GLITCH), "GLITCH") == 0);

    // 2. 错误引导码高电平 -> ERR_LEADER
    dec.onIdleGap();
    EXPECT_TRUE(!dec.feedPulse(true, 9000, 200, ev));
    EXPECT_TRUE(!dec.feedPulse(false, 3100, 200, ev));
    EXPECT_EQ(dec.stats().lastError, ERR_LEADER);
    EXPECT_EQ(dec.stats().lastErrMs, 200);
    EXPECT_TRUE(strcmp(errorName(ERR_LEADER), "LEADER") == 0);

    // 3. 数据位脉宽畸变（模拟电池电量不足）-> ERR_PULSE 且记录已收位数
    dec.onIdleGap();
    EXPECT_TRUE(!dec.feedPulse(true, 9000, 300, ev));
    EXPECT_TRUE(!dec.feedPulse(false, 4500, 300, ev));
    EXPECT_TRUE(!dec.feedPulse(true, 560, 300, ev));
    EXPECT_TRUE(!dec.feedPulse(false, 560, 300, ev));  // bit 0 OK
    EXPECT_TRUE(!dec.feedPulse(true, 560, 300, ev));
    EXPECT_TRUE(!dec.feedPulse(false, 2900, 300, ev)); // bit 1 太长 -> ERR_PULSE
    EXPECT_EQ(dec.stats().lastError, ERR_PULSE);
    EXPECT_EQ(dec.stats().lastBits, 1);
    EXPECT_EQ(dec.stats().lastLowUs, 560);
    EXPECT_EQ(dec.stats().lastHighUs, 2900);

    // 4. 校验失败 -> ERR_CHKSUM 且保留 32 位原始数据
    dec.onIdleGap();
    EXPECT_TRUE(!feedNecFrame(dec, 0x00, 0xFF, 0x45, 0x45, 400, ev));
    EXPECT_EQ(dec.stats().lastError, ERR_CHKSUM);
    EXPECT_EQ(dec.stats().lastBits, 32);
    EXPECT_EQ(dec.stats().lastRawBits, 0x4545FF00UL);
    EXPECT_TRUE(strcmp(errorName(ERR_CHKSUM), "CHKSUM") == 0);

    // 5. 随后收到正常帧 -> ERR_NONE，lastFrameMs 与 lastEdgeMs 更新
    dec.onIdleGap();
    EXPECT_TRUE(feedNecFrame(dec, 0x00, 0xFF, 0x45, (uint8_t)~0x45, 600, ev));
    EXPECT_EQ(dec.stats().lastError, ERR_NONE);
    EXPECT_EQ(dec.stats().lastFrameMs, 600);
    EXPECT_EQ(dec.stats().lastEdgeMs, 600);
}

int main() {
    testAlientekKeyMapping();
    testStandardNecAndJitter();
    testExtendedNecAndBadCmdInvRejected();
    testRepeatWindowAndOrphanRejection();
    testGlitchRejectionAndRepeatThrottle();
    testBatteryAndErrorDiagnostics();

    if (g_failures == 0) {
        printf("[PASS] test_ir_nec_replay: all 6 test suites passed!\n");
        return 0;
    }
    fprintf(stderr, "[FAIL] test_ir_nec_replay: %d failure(s)\n", g_failures);
    return 1;
}
