/**
 * 正点原子 MiniSTM32 (320x240 ILI9341) — 页面 7：红外遥控测试页 (PA1 / TIM5_CH2 NEC)
 *
 * 重点解决两个实际测试需求：
 *   1. 遥控器有没有电：顶部高对比度电池/发射状态横幅 + 实时红外脉冲指示灯 + 原始脉宽诊断
 *      （即使电量不足导致脉宽畸变/校验失败，或非 NEC 协议遥控器，也会明确提示 IR SEEN）
 *   2. 按下的键位是什么：超大键名 + 未知键直接显示 HEX 码 + ADDR/CMD/ATK + 最近 6 次历史
 *
 * 布局（暗色赛博卡片风，局部重绘，纯 5x7 ASCII 字体，y=0..223）：
 *   [0..23]    顶栏：IR TEST | PA1/TIM5 | CAPTURE/LIVE 模式徽章
 *   [28..55]   电池与发射状态横幅：电池图标 + 判定结论 + 信号质量/错误码 + 实时脉冲 LED
 *   [60..125]  主按键卡：超大键名 (scale=4) + 状态徽章 + ADDR/CMD/ATK 或原始 RAW/BITS
 *   [130..171] 中排双卡：左卡引导码/脉宽质量；右卡帧数/连发/误码/边沿/毛刺计数
 *   [176..220] 底卡：最近 6 次按键历史记录 + K0:MODE / K1:CLR 提示
 *   [224..239] 共享底部 STM32 MCU 资源监控条
 */

#include "ui_ir_test.h"
#include "lcd_driver.h"

#include <stdio.h>
#include <string.h>

namespace {

constexpr uint16_t COL_BG       = 0x0863;
constexpr uint16_t COL_HEADER   = 0x10C5;
constexpr uint16_t COL_CARD     = 0x10E6;
constexpr uint16_t COL_BORDER   = 0x29A9;
constexpr uint16_t COL_CHIP_BG  = 0x1927;
constexpr uint16_t COL_MUTED    = 0x8C71;
constexpr uint16_t COL_SOFT     = 0xCE79;
constexpr uint16_t COL_MINT     = 0x07EC;
constexpr uint16_t COL_MINT_BG  = 0x0320;
constexpr uint16_t COL_SKY      = 0x3DFF;
constexpr uint16_t COL_SKY_BG   = 0x0212;
constexpr uint16_t COL_AMBER    = 0xFD20;
constexpr uint16_t COL_AMBER_BG = 0x4100;
constexpr uint16_t COL_CORAL    = 0xFB2C;

constexpr uint8_t  HISTORY_MAX     = 6;
constexpr uint32_t ACTIVE_WIN_MS   = 2500UL; // 2.5s 内有信号认为处于发射活跃期
constexpr uint32_t PULSE_FLASH_MS  = 450UL;  // 任意非毛刺边沿后指示灯亮 450ms

enum TxVerdict : uint8_t {
    TX_NO_SIGNAL = 0, // 从未收到任何非毛刺红外边沿
    TX_GOOD_NOW,      // 2.5s 内收到合法 NEC 帧或连发（遥控器有电且信号良好）
    TX_WEAK_OR_RAW,   // 收到非毛刺边沿但近期无合法 NEC 帧（弱电畸变/角度偏/非 NEC）
    TX_IDLE_WAS_OK    // 之前收到过合法 NEC 帧，当前静默超过 2.5s
};

struct HistoryItem {
    ir_nec::IrKey key;
    uint8_t       cmd;
    bool          valid;
};

static bool            s_captureMode = true; // 默认拦截所有红外按键，方便逐键测试不跳页/不熄屏
static bool            s_hasEvent    = false;
static ir_nec::IrEvent s_lastEvent   = {};
static HistoryItem     s_history[HISTORY_MAX];
static uint8_t         s_historyCnt  = 0;
static bool            s_forceRedraw = true;
static uint32_t        s_lastSig     = 0;

static void drawModeBadge(bool captureMode) {
    uint16_t fg = captureMode ? COL_MINT : COL_SKY;
    uint16_t bg = captureMode ? COL_MINT_BG : COL_SKY_BG;
    lcdFillRect(230, 5, 82, 14, bg);
    lcdDrawRect(230, 5, 82, 14, fg);
    lcdDrawText(236, 8, captureMode ? "* CAPTURE" : "* LIVE", fg, bg, 1, 11);
}

static void drawBatteryIcon(uint16_t x, uint16_t y, uint8_t bars, uint16_t fg, uint16_t bg) {
    // 外框 15x11 + 正极凸点 2x5
    lcdFillRect(x, y, 17, 11, bg);
    lcdDrawRect(x, y, 15, 11, fg);
    lcdFillRect(x + 15, y + 3, 2, 5, fg);
    for (uint8_t i = 0; i < 3; i++) {
        if (i < bars) {
            lcdFillRect((uint16_t)(x + 2 + i * 4), y + 2, 3, 7, fg);
        }
    }
}

static bool isLeaderNominal(const ir_nec::IrStats& st) {
    // 标准 NEC 引导码 9000us / 4500us，±15% 内视为强/正常信号
    bool lowOk = (st.lastLeaderLow >= 7650 && st.lastLeaderLow <= 10350);
    bool hiOk  = (st.lastLeaderHi >= 3825 && st.lastLeaderHi <= 5175)
              || (st.lastLeaderHi >= 1900 && st.lastLeaderHi <= 2600); // 兼容连发引导码 2.25ms
    return lowOk && hiOk;
}

static TxVerdict evalTxVerdict(const ir_nec::IrStats& st, uint32_t nowMs) {
    bool hasEdge  = (st.edgeCount > 0);
    bool hasFrame = ((st.frameCount + st.repeatCount) > 0);
    bool hasErr   = (st.errorCount > 0);

    if (!hasEdge) {
        return TX_NO_SIGNAL;
    }

    bool edgeRecent  = ((uint32_t)(nowMs - st.lastEdgeMs) <= ACTIVE_WIN_MS);
    bool frameRecent = hasFrame && ((uint32_t)(nowMs - st.lastFrameMs) <= ACTIVE_WIN_MS);
    bool errNewerThanFrame = hasErr && (!hasFrame || ((int32_t)(st.lastErrMs - st.lastFrameMs) > 0));

    if (frameRecent && !errNewerThanFrame) {
        return TX_GOOD_NOW;
    }
    if (edgeRecent || (hasErr && !hasFrame) || (errNewerThanFrame && ((uint32_t)(nowMs - st.lastErrMs) <= ACTIVE_WIN_MS))) {
        return TX_WEAK_OR_RAW;
    }
    if (hasFrame) {
        return TX_IDLE_WAS_OK;
    }
    return TX_WEAK_OR_RAW;
}

static uint32_t calcSig(const ir_nec::IrStats& st,
                        bool pinHigh,
                        uint32_t ageSec,
                        TxVerdict verdict,
                        bool pulseFlash) {
    uint32_t h = 2166136261UL;
    auto mix = [&](uint32_t v) { h ^= v; h *= 16777619UL; };
    mix(s_captureMode ? 1u : 0u);
    mix(s_hasEvent ? 1u : 0u);
    mix(s_lastEvent.addr);
    mix(s_lastEvent.cmd);
    mix(s_lastEvent.isRepeat ? 1u : 0u);
    mix(s_lastEvent.repeatCount);
    mix(s_historyCnt);
    mix(st.edgeCount);
    mix(st.glitchCount);
    mix(st.frameCount);
    mix(st.repeatCount);
    mix(st.errorCount);
    mix(st.lastLeaderLow);
    mix(st.lastLeaderHi);
    mix(st.lastLowUs);
    mix(st.lastHighUs);
    mix(st.lastBits);
    mix(st.lastRawBits);
    mix(static_cast<uint32_t>(st.lastError));
    mix(pinHigh ? 1u : 0u);
    mix(ageSec);
    mix(static_cast<uint32_t>(verdict));
    mix(pulseFlash ? 1u : 0u);
    return h;
}

} // namespace

void irTestInit() {
    s_captureMode = true;
    irTestClear();
}

void irTestClear() {
    s_hasEvent   = false;
    memset(&s_lastEvent, 0, sizeof(s_lastEvent));
    memset(s_history, 0, sizeof(s_history));
    s_historyCnt = 0;
    s_forceRedraw = true;
}

void irTestRecordEvent(const ir_nec::IrEvent& ev) {
    s_hasEvent  = true;
    s_lastEvent = ev;

    // 仅新按键帧记入历史条（连发帧更新主卡计数但不刷屏历史）
    if (!ev.isRepeat) {
        for (uint8_t i = HISTORY_MAX - 1; i > 0; i--) {
            s_history[i] = s_history[i - 1];
        }
        s_history[0].key   = ev.key;
        s_history[0].cmd   = ev.cmd;
        s_history[0].valid = true;
        if (s_historyCnt < HISTORY_MAX) {
            s_historyCnt++;
        }
    }
    s_forceRedraw = true;
}

void irTestToggleCaptureMode() {
    s_captureMode = !s_captureMode;
    s_forceRedraw = true;
}

bool irTestIsCaptureMode() {
    return s_captureMode;
}

bool irTestGetLastEvent(ir_nec::IrEvent& outEvent) {
    if (!s_hasEvent) {
        return false;
    }
    outEvent = s_lastEvent;
    return true;
}

void irTestDrawStatic(bool pcOnline) {
    (void)pcOnline;
    lcdFillRect(0, 0, LCD_W, 224, COL_BG);

    // 1. 顶栏 (0..23)
    lcdFillRect(0, 0, LCD_W, 24, COL_HEADER);
    lcdDrawHLine(0, 24, LCD_W, COL_BORDER);
    lcdDrawText(10, 8, "DEBUG IR", COLOR_CYAN, COL_HEADER, 1, 10);
    lcdDrawText(64, 8, "PA1/TIM5", COL_MUTED, COL_HEADER, 1, 10);
    lcdDrawText(118, 8, "| K1 5S:EXIT", COL_AMBER, COL_HEADER, 1, 14);
    drawModeBadge(s_captureMode);

    // 2. 遥控器电量/发射状态横幅边框 (y=28..55)
    lcdFillRect(8, 28, 304, 28, COL_CARD);
    lcdDrawRect(8, 28, 304, 28, COL_BORDER);

    // 3. 主按键展示卡 (y=60..125)
    lcdFillRect(8, 60, 304, 66, COL_CARD);
    lcdDrawRect(8, 60, 304, 66, COL_BORDER);
    lcdDrawText(16, 66, "KEY PRESSED", COL_MUTED, COL_CARD, 1, 14);

    // 4. 中排左卡：引导码/脉宽质量 (y=130..171)
    lcdFillRect(8, 130, 149, 42, COL_CARD);
    lcdDrawRect(8, 130, 149, 42, COL_BORDER);
    lcdDrawText(15, 135, "PULSE / TIMING", COL_SKY, COL_CARD, 1, 16);

    // 5. 中排右卡：硬件信号统计 (y=130..171)
    lcdFillRect(162, 130, 150, 42, COL_CARD);
    lcdDrawRect(162, 130, 150, 42, COL_BORDER);
    lcdDrawText(169, 135, "SIGNAL STATS", COL_MINT, COL_CARD, 1, 14);

    // 6. 底卡：历史按键记录 (y=176..220)
    lcdFillRect(8, 176, 304, 45, COL_CARD);
    lcdDrawRect(8, 176, 304, 45, COL_BORDER);
    lcdDrawText(16, 181, "RECENT KEYS", COL_MUTED, COL_CARD, 1, 14);
    lcdDrawText(198, 181, "K0:MODE  K1:CLR", COL_SOFT, COL_CARD, 1, 18);

    s_forceRedraw = true;
}

void irTestUpdate(const ir_nec::IrStats& stats, bool pinHigh, bool pcOnline, uint32_t nowMs) {
    (void)pcOnline;
    uint32_t ageSec = s_hasEvent ? ((uint32_t)(nowMs - s_lastEvent.timestampMs) / 1000UL) : 999UL;
    if (ageSec > 999UL) ageSec = 999UL;

    TxVerdict verdict = evalTxVerdict(stats, nowMs);
    bool pulseFlash = (stats.edgeCount > 0) && ((uint32_t)(nowMs - stats.lastEdgeMs) <= PULSE_FLASH_MS);

    uint32_t sig = calcSig(stats, pinHigh, ageSec, verdict, pulseFlash);
    if (!s_forceRedraw && sig == s_lastSig) {
        return;
    }
    s_lastSig = sig;
    s_forceRedraw = false;

    drawModeBadge(s_captureMode);

    // 1. 顶部遥控器电量/发射状态横幅 (y=28..55)
    uint16_t bnFg = COL_MUTED;
    uint16_t bnBg = COL_CARD;
    uint16_t bnBrd = COL_BORDER;
    uint8_t  batBars = 0;
    const char* bnText = "NO SIGNAL - PRESS KEY";
    char bnRight[16];
    bnRight[0] = '\0';

    uint32_t totalFrames = stats.frameCount + stats.repeatCount;
    uint32_t totalTries  = totalFrames + stats.errorCount;
    uint32_t qPct = (totalTries > 0) ? ((totalFrames * 100UL) / totalTries) : 0;

    switch (verdict) {
        case TX_NO_SIGNAL:
            bnFg = COL_MUTED;
            bnBg = COL_CARD;
            bnBrd = COL_BORDER;
            batBars = 0;
            bnText = "NO SIGNAL - PRESS KEY";
            snprintf(bnRight, sizeof(bnRight), "WAIT U3");
            break;

        case TX_GOOD_NOW:
            bnFg = COL_MINT;
            bnBg = COL_MINT_BG;
            bnBrd = COL_MINT;
            batBars = isLeaderNominal(stats) ? 3 : 2;
            bnText = isLeaderNominal(stats) ? "PWR OK! STRONG NEC TX" : "PWR OK! NEC DISTORTED";
            snprintf(bnRight, sizeof(bnRight), "Q:%3lu%%", (unsigned long)qPct);
            break;

        case TX_WEAK_OR_RAW:
            bnFg = COL_AMBER;
            bnBg = COL_AMBER_BG;
            bnBrd = COL_AMBER;
            batBars = 1;
            bnText = "IR SEEN! WEAK/NON-NEC";
            snprintf(bnRight, sizeof(bnRight), "E:%s", ir_nec::errorName(stats.lastError));
            break;

        case TX_IDLE_WAS_OK:
            bnFg = COL_SKY;
            bnBg = COL_SKY_BG;
            bnBrd = COL_SKY;
            batBars = 2;
            bnText = "REMOTE OK - READY";
            snprintf(bnRight, sizeof(bnRight), "%3lus AGO", (unsigned long)ageSec);
            break;
    }

    lcdFillRect(9, 29, 302, 26, bnBg);
    lcdDrawRect(8, 28, 304, 28, bnBrd);
    drawBatteryIcon(15, 37, batBars, bnFg, bnBg);
    lcdDrawText(38, 38, bnText, bnFg, bnBg, 1, 26);
    lcdDrawText(224, 38, bnRight, (verdict == TX_GOOD_NOW) ? COLOR_WHITE : bnFg, bnBg, 1, 11);

    // 实时脉冲指示 LED（任意非毛刺边沿后点亮 450ms，解决肉眼看不到 0.56ms 低电平的问题）
    uint16_t ledCol = pulseFlash
                          ? ((verdict == TX_WEAK_OR_RAW) ? COL_AMBER : COLOR_CYAN)
                          : (pinHigh ? 0x1927 : COL_AMBER);
    lcdDrawRect(294, 36, 11, 11, pulseFlash ? COLOR_WHITE : bnBrd);
    lcdFillRect(295, 37, 9, 9, ledCol);

    // 2. 主按键卡动态区 (y=60..125)
    bool errNewer = (stats.errorCount > 0)
                 && (!s_hasEvent || ((int32_t)(stats.lastErrMs - s_lastEvent.timestampMs) > 0));
    bool showRawOnly = !s_hasEvent && (stats.edgeCount > 0);

    char pill[16];
    uint16_t pillFg = COL_MUTED;
    uint16_t pillBg = COL_CHIP_BG;
    if (errNewer && ((uint32_t)(nowMs - stats.lastErrMs) <= ACTIVE_WIN_MS)) {
        snprintf(pill, sizeof(pill), "BAD FRM");
        pillFg = COL_AMBER;
        pillBg = COL_AMBER_BG;
    } else if (!s_hasEvent) {
        snprintf(pill, sizeof(pill), showRawOnly ? "RAW IR" : "WAITING");
        pillFg = showRawOnly ? COL_AMBER : COL_MUTED;
        pillBg = showRawOnly ? COL_AMBER_BG : COL_CHIP_BG;
    } else if (s_lastEvent.isRepeat) {
        snprintf(pill, sizeof(pill), "REP #%u", (unsigned)s_lastEvent.repeatCount);
        pillFg = COL_AMBER;
        pillBg = COL_AMBER_BG;
    } else {
        snprintf(pill, sizeof(pill), "NEW KEY");
        pillFg = COL_MINT;
        pillBg = COL_MINT_BG;
    }
    lcdFillRect(222, 64, 82, 13, pillBg);
    lcdDrawRect(222, 64, 82, 13, pillFg);
    lcdDrawText(229, 67, pill, pillFg, pillBg, 1, 10);

    // 大字按键名 (scale=4 -> 每字符 24px 宽，11 字符 = 264px)
    char unkBuf[16];
    const char* nameStr = "PRESS KEY";
    uint16_t nameCol = COL_MUTED;
    if (s_hasEvent) {
        if (s_lastEvent.key == ir_nec::KEY_UNKNOWN) {
            snprintf(unkBuf, sizeof(unkBuf), "HEX 0x%02X", (unsigned)s_lastEvent.cmd);
            nameStr = unkBuf;
            nameCol = COL_CORAL;
        } else {
            nameStr = ir_nec::keyName(s_lastEvent.key);
            nameCol = COLOR_WHITE;
        }
    } else if (showRawOnly) {
        nameStr = "IR PULSE!";
        nameCol = COL_AMBER;
    }
    lcdFillRect(14, 79, 292, 31, COL_CARD);
    size_t nlen = strlen(nameStr);
    uint8_t scale = (nlen <= 11) ? 4 : 3;
    uint16_t charW = (uint16_t)(6 * scale);
    uint16_t textW = (uint16_t)(nlen * charW);
    uint16_t xName = (textW < 292) ? (uint16_t)(14 + (292 - textW) / 2) : 16;
    uint16_t yName = (scale == 4) ? 81 : 84;
    lcdDrawText(xName, yName, nameStr, nameCol, COL_CARD, scale, 14);

    // 主卡底行：码值或原始错误诊断
    char sub[52];
    uint16_t subCol = COL_SOFT;
    if (errNewer && ((uint32_t)(nowMs - stats.lastErrMs) <= ACTIVE_WIN_MS)) {
        snprintf(sub, sizeof(sub), "RAW:%08lX  BITS:%2u/32  ERR:%s",
                 (unsigned long)stats.lastRawBits,
                 (unsigned)stats.lastBits,
                 ir_nec::errorName(stats.lastError));
        subCol = COL_AMBER;
    } else if (s_hasEvent) {
        snprintf(sub, sizeof(sub), "ADDR:0x%04X  CMD:0x%02X  ATK:%3u  %3lus",
                 (unsigned)s_lastEvent.addr,
                 (unsigned)s_lastEvent.cmd,
                 (unsigned)s_lastEvent.atkCode,
                 (unsigned long)ageSec);
        subCol = COLOR_WHITE;
    } else if (showRawOnly) {
        snprintf(sub, sizeof(sub), "RAW:%08lX  BITS:%2u/32  ERR:%s",
                 (unsigned long)stats.lastRawBits,
                 (unsigned)stats.lastBits,
                 ir_nec::errorName(stats.lastError));
        subCol = COL_AMBER;
    } else {
        snprintf(sub, sizeof(sub), "PA1:%-4s  AIM REMOTE AT U3 (HS0038)",
                 pinHigh ? "HIGH" : "LOW");
        subCol = pinHigh ? COL_SOFT : COL_AMBER;
    }
    lcdDrawText(16, 113, sub, subCol, COL_CARD, 1, 46);

    // 3. 左中卡：引导码与最近脉宽 (y=130..171)
    char tm1[28];
    char tm2[28];
    if (stats.lastLeaderLow > 0) {
        snprintf(tm1, sizeof(tm1), "L:%u.%u/%u.%ums",
                 (unsigned)(stats.lastLeaderLow / 1000U),
                 (unsigned)((stats.lastLeaderLow % 1000U) / 100U),
                 (unsigned)(stats.lastLeaderHi / 1000U),
                 (unsigned)((stats.lastLeaderHi % 1000U) / 100U));
    } else {
        snprintf(tm1, sizeof(tm1), "L:--.-/--.-ms");
    }
    if (stats.edgeCount > 0) {
        snprintf(tm2, sizeof(tm2), "P:%u/%uu %s",
                 (unsigned)stats.lastLowUs,
                 (unsigned)stats.lastHighUs,
                 pinHigh ? "HI" : "LO");
    } else {
        snprintf(tm2, sizeof(tm2), "P:--/--u  PA1:%s", pinHigh ? "HI" : "LO");
    }
    uint16_t tm1Col = (stats.lastLeaderLow == 0)
                          ? COL_MUTED
                          : (isLeaderNominal(stats) ? COL_MINT : COL_AMBER);
    lcdDrawText(15, 147, tm1, tm1Col, COL_CARD, 1, 22);
    lcdDrawText(15, 158, tm2, (stats.edgeCount > 0) ? COL_SOFT : COL_MUTED, COL_CARD, 1, 22);

    // 4. 右中卡：信号统计 (y=130..171)
    char st1[28];
    char st2[28];
    snprintf(st1, sizeof(st1), "F:%lu R:%lu E:%lu",
             (unsigned long)stats.frameCount,
             (unsigned long)stats.repeatCount,
             (unsigned long)stats.errorCount);
    snprintf(st2, sizeof(st2), "EDG:%lu GLT:%lu",
             (unsigned long)stats.edgeCount,
             (unsigned long)stats.glitchCount);
    lcdDrawText(169, 147, st1, (stats.errorCount > 0) ? COL_AMBER : COLOR_WHITE, COL_CARD, 1, 22);
    lcdDrawText(169, 158, st2, COL_SOFT, COL_CARD, 1, 22);

    // 5. 底卡：最近 6 次按键历史（两行，每行 3 个胶囊）
    lcdFillRect(14, 191, 292, 28, COL_CARD);
    if (s_historyCnt == 0) {
        const char* hint = (stats.edgeCount > 0)
                               ? "RAW IR SEEN - CHECK ANGLE / BATTERY"
                               : "NO KEYS YET - TRY POWER / 1..9 / VOL+-";
        lcdDrawText(16, 200, hint, (stats.edgeCount > 0) ? COL_AMBER : COL_MUTED, COL_CARD, 1, 46);
    } else {
        for (uint8_t i = 0; i < s_historyCnt && i < HISTORY_MAX; i++) {
            uint16_t cx = (uint16_t)(16 + (i % 3) * 98);
            uint16_t cy = (uint16_t)(192 + (i / 3) * 14);
            uint16_t chipBg = (i == 0) ? COL_MINT_BG : COL_CHIP_BG;
            uint16_t chipFg = (i == 0) ? COL_MINT : COL_SOFT;
            lcdFillRect(cx, cy, 94, 13, chipBg);
            lcdDrawRect(cx, cy, 94, 13, (i == 0) ? COL_MINT : COL_BORDER);
            char chip[18];
            const char* shortKey = (s_history[i].key == ir_nec::KEY_UNKNOWN)
                                       ? "UNK"
                                       : ir_nec::keyName(s_history[i].key);
            snprintf(chip, sizeof(chip), "%u:%-6.6s %02X",
                     (unsigned)(i + 1),
                     shortKey,
                     (unsigned)s_history[i].cmd);
            lcdDrawText(cx + 3, cy + 3, chip, chipFg, chipBg, 1, 14);
        }
    }
}
