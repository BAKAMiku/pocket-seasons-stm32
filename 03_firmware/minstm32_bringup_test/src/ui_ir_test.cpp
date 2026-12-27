/**
 * 正点原子 MiniSTM32 (320x240 ILI9341) — 页面 7：红外遥控测试页 (PA1 / TIM5_CH2 NEC)
 *
 * 布局（暗色赛博卡片风，局部重绘，纯 5x7 ASCII 字体）：
 *   [0..23]    顶栏：IR REMOTE TEST | 模式徽章 (CAPTURE 拦截测试 / LIVE 正常遥控)
 *   [28..103]  主卡：超大按键名称 (scale=4) + NEW/REP 状态徽章 + PA1 电平与按键年龄
 *   [108..155] 中排双卡：左卡 NEC ADDR/CMD/ATK 码值；右卡帧数/连发/误码/边沿与引导码脉宽
 *   [160..219] 底卡：最近 6 次按键历史记录 + 按键提示 (KEY0 切模式, KEY1 清空)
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
constexpr uint16_t COL_SKY      = 0x3DFF;
constexpr uint16_t COL_AMBER    = 0xFD20;
constexpr uint16_t COL_CORAL    = 0xFB2C;

constexpr uint8_t HISTORY_MAX = 6;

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
    uint16_t bg = captureMode ? 0x0320   : 0x0212;
    lcdFillRect(230, 5, 82, 14, bg);
    lcdDrawRect(230, 5, 82, 14, fg);
    lcdDrawText(236, 8, captureMode ? "* CAPTURE" : "* LIVE", fg, bg, 1, 11);
}

static uint32_t calcSig(const ir_nec::IrStats& st, bool pinHigh, uint32_t ageSec) {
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
    mix(st.frameCount);
    mix(st.repeatCount);
    mix(st.errorCount);
    mix(st.lastLeaderLow);
    mix(st.lastLeaderHi);
    mix(pinHigh ? 1u : 0u);
    mix(ageSec);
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

void irTestDrawStatic(bool pcOnline) {
    (void)pcOnline;
    lcdFillRect(0, 0, LCD_W, 224, COL_BG);

    // 1. 顶栏 (0..23)
    lcdFillRect(0, 0, LCD_W, 24, COL_HEADER);
    lcdDrawHLine(0, 24, LCD_W, COL_BORDER);
    lcdDrawText(10, 8, "IR REMOTE TEST", COLOR_CYAN, COL_HEADER, 1, 16);
    lcdDrawText(118, 8, "PA1/TIM5", COL_MUTED, COL_HEADER, 1, 10);
    drawModeBadge(s_captureMode);

    // 2. 主按键展示卡 (y=28..103)
    lcdFillRect(8, 28, 304, 76, COL_CARD);
    lcdDrawRect(8, 28, 304, 76, COL_BORDER);
    lcdDrawText(16, 35, "LAST PRESSED KEY", COL_MUTED, COL_CARD, 1, 18);

    // 3. 中排左卡：NEC 码值 (y=108..155)
    lcdFillRect(8, 108, 148, 48, COL_CARD);
    lcdDrawRect(8, 108, 148, 48, COL_BORDER);
    lcdDrawText(16, 114, "NEC DECODE", COL_SKY, COL_CARD, 1, 14);

    // 4. 中排右卡：硬件信号统计 (y=108..155)
    lcdFillRect(162, 108, 150, 48, COL_CARD);
    lcdDrawRect(162, 108, 150, 48, COL_BORDER);
    lcdDrawText(170, 114, "SIGNAL STATS", COL_MINT, COL_CARD, 1, 14);

    // 5. 底卡：历史按键记录 (y=160..219)
    lcdFillRect(8, 160, 304, 60, COL_CARD);
    lcdDrawRect(8, 160, 304, 60, COL_BORDER);
    lcdDrawText(16, 166, "RECENT KEYS", COL_MUTED, COL_CARD, 1, 14);
    lcdDrawText(198, 166, "K0:MODE  K1:CLR", COL_SOFT, COL_CARD, 1, 18);

    s_forceRedraw = true;
}

void irTestUpdate(const ir_nec::IrStats& stats, bool pinHigh, bool pcOnline, uint32_t nowMs) {
    (void)pcOnline;
    uint32_t ageSec = s_hasEvent ? ((uint32_t)(nowMs - s_lastEvent.timestampMs) / 1000UL) : 9999UL;
    if (ageSec > 999UL) ageSec = 999UL;

    uint32_t sig = calcSig(stats, pinHigh, ageSec);
    if (!s_forceRedraw && sig == s_lastSig) {
        return;
    }
    s_lastSig = sig;
    s_forceRedraw = false;

    drawModeBadge(s_captureMode);

    // 1. 主按键卡动态区
    char pill[16];
    uint16_t pillFg = COL_MUTED;
    uint16_t pillBg = COL_CHIP_BG;
    if (!s_hasEvent) {
        snprintf(pill, sizeof(pill), "WAITING");
    } else if (s_lastEvent.isRepeat) {
        snprintf(pill, sizeof(pill), "REP #%u", (unsigned)s_lastEvent.repeatCount);
        pillFg = COL_AMBER;
        pillBg = 0x4100;
    } else {
        snprintf(pill, sizeof(pill), "NEW KEY");
        pillFg = COL_MINT;
        pillBg = 0x0320;
    }
    lcdFillRect(226, 33, 78, 14, pillBg);
    lcdDrawRect(226, 33, 78, 14, pillFg);
    lcdDrawText(232, 36, pill, pillFg, pillBg, 1, 10);

    // 大字按键名 (scale=4 -> 每字符 24px 宽，12 字符 = 288px)
    const char* nameStr = s_hasEvent ? ir_nec::keyName(s_lastEvent.key) : "PRESS KEY";
    uint16_t nameCol = !s_hasEvent ? COL_MUTED
                       : (s_lastEvent.key == ir_nec::KEY_UNKNOWN ? COL_CORAL : COLOR_WHITE);
    lcdFillRect(14, 52, 292, 30, COL_CARD);
    size_t nlen = strlen(nameStr);
    uint8_t scale = (nlen <= 11) ? 4 : 3;
    uint16_t charW = (uint16_t)(6 * scale);
    uint16_t textW = (uint16_t)(nlen * charW);
    uint16_t xName = (textW < 292) ? (uint16_t)(14 + (292 - textW) / 2) : 16;
    uint16_t yName = (scale == 4) ? 54 : 58;
    lcdDrawText(xName, yName, nameStr, nameCol, COL_CARD, scale, 14);

    // 主卡底行：PA1 电平 + 最近按键时间
    char sub[48];
    if (s_hasEvent) {
        snprintf(sub, sizeof(sub), "PA1:%-4s  AGE:%3lus  %s",
                 pinHigh ? "HIGH" : "LOW",
                 (unsigned long)ageSec,
                 s_captureMode ? "SAFE TEST" : "LIVE CTRL");
    } else {
        snprintf(sub, sizeof(sub), "PA1:%-4s  AIM REMOTE AT U3 (HS0038)",
                 pinHigh ? "HIGH" : "LOW");
    }
    lcdDrawText(16, 90, sub, pinHigh ? COL_SOFT : COL_AMBER, COL_CARD, 1, 46);

    // 2. 左中卡：NEC 地址与命令码
    char line1[28];
    char line2[28];
    if (s_hasEvent) {
        snprintf(line1, sizeof(line1), "ADDR:0x%04X", (unsigned)s_lastEvent.addr);
        snprintf(line2, sizeof(line2), "CMD:0x%02X ATK:%3u",
                 (unsigned)s_lastEvent.cmd, (unsigned)s_lastEvent.atkCode);
    } else {
        snprintf(line1, sizeof(line1), "ADDR:------");
        snprintf(line2, sizeof(line2), "CMD:---- ATK:---");
    }
    lcdDrawText(16, 128, line1, COLOR_WHITE, COL_CARD, 1, 22);
    lcdDrawText(16, 141, line2, COL_AMBER,   COL_CARD, 1, 22);

    // 3. 右中卡：信号统计
    char st1[28];
    char st2[28];
    snprintf(st1, sizeof(st1), "F:%lu R:%lu E:%lu",
             (unsigned long)stats.frameCount,
             (unsigned long)stats.repeatCount,
             (unsigned long)stats.errorCount);
    snprintf(st2, sizeof(st2), "EDG:%lu L:%u.%u",
             (unsigned long)stats.edgeCount,
             (unsigned)(stats.lastLeaderLow / 1000U),
             (unsigned)((stats.lastLeaderLow % 1000U) / 100U));
    lcdDrawText(170, 128, st1, (stats.errorCount > 0) ? COL_AMBER : COLOR_WHITE, COL_CARD, 1, 22);
    lcdDrawText(170, 141, st2, COL_SOFT, COL_CARD, 1, 22);

    // 4. 底卡：最近 6 次按键历史（两行，每行 3 个胶囊）
    lcdFillRect(14, 180, 292, 34, COL_CARD);
    if (s_historyCnt == 0) {
        lcdDrawText(16, 192, "NO KEYS YET - TRY POWER / 1..9 / VOL+-", COL_MUTED, COL_CARD, 1, 46);
    } else {
        for (uint8_t i = 0; i < s_historyCnt && i < HISTORY_MAX; i++) {
            uint16_t cx = (uint16_t)(16 + (i % 3) * 98);
            uint16_t cy = (uint16_t)(180 + (i / 3) * 18);
            uint16_t chipBg = (i == 0) ? 0x0320 : COL_CHIP_BG;
            uint16_t chipFg = (i == 0) ? COL_MINT : COL_SOFT;
            lcdFillRect(cx, cy, 94, 15, chipBg);
            lcdDrawRect(cx, cy, 94, 15, (i == 0) ? COL_MINT : COL_BORDER);
            char chip[18];
            snprintf(chip, sizeof(chip), "%u:%-6.6s %02X",
                     (unsigned)(i + 1),
                     ir_nec::keyName(s_history[i].key),
                     (unsigned)s_history[i].cmd);
            lcdDrawText(cx + 3, cy + 4, chip, chipFg, chipBg, 1, 14);
        }
    }
}
