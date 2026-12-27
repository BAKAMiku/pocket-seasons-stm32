/**
 * 正点原子 MiniSTM32 (320x240 ILI9341) — 页面 6：室内空气监测 (SCD40 CO2 + 温湿度)
 *
 * 布局（暗色赛博卡片风，局部重绘，零全屏缓冲，纯 5x7 ASCII 字体）：
 *   [0..23]    顶栏：INDOOR AIR (或 DEMO) | 时钟/LOCAL | SCD40 状态徽章
 *   [28..93]   主卡：CO2 超大读数 (scale=4) + ppm + 量程进度条 + 样本年龄
 *   [98..147]  中排双卡：左卡 室内 TEMP / RH；右卡 PM2.5 / PM10 预留占位（阶段 3）
 *   [152..219] 底卡：44 点趋势折线图（断口不补零，KEY0 切 CO2/TEMP/RH）或 P5 I2C 诊断视图（KEY1 切换）
 *   [224..239] 共享底部 STM32 MCU 资源监控条
 */

#include "ui_env.h"
#include "lcd_driver.h"

#include <stdio.h>
#include <string.h>

namespace {

constexpr uint16_t COL_BG       = 0x0863;
constexpr uint16_t COL_HEADER   = 0x10C5;
constexpr uint16_t COL_CARD     = 0x10E6;
constexpr uint16_t COL_BORDER   = 0x29A9;
constexpr uint16_t COL_TRACK    = 0x1927;
constexpr uint16_t COL_GRID     = 0x2169;
constexpr uint16_t COL_MUTED    = 0x8C71;
constexpr uint16_t COL_SOFT     = 0xCE79;
constexpr uint16_t COL_MINT     = 0x07EC;
constexpr uint16_t COL_SKY      = 0x3DFF;
constexpr uint16_t COL_AMBER    = 0xFD20;
constexpr uint16_t COL_CORAL    = 0xFB2C;
constexpr uint16_t COL_DANGER   = 0xF800;

enum TrendChannel : uint8_t {
    TREND_CO2  = 0,
    TREND_TEMP = 1,
    TREND_HUMI = 2,
    TREND_CH_COUNT = 3
};

static TrendChannel s_trendCh     = TREND_CO2;
static bool         s_diagMode    = false;
static bool         s_forceRedraw = true;
static uint8_t      s_lastState   = 0xFF;
static bool         s_lastOnline  = false;
static uint32_t     s_lastSig     = 0;

static uint16_t co2Color(uint16_t ppm, bool valid) {
    if (!valid) return COL_MUTED;
    if (ppm >= 1500) return COL_CORAL;
    if (ppm >= 1000) return COL_AMBER;
    return COL_MINT;
}

static void stateBadgeColors(env_core::EnvState st, uint16_t& fg, uint16_t& bg) {
    switch (st) {
        case env_core::ENV_OK:
            fg = COLOR_GREEN; bg = 0x0320; break;
        case env_core::ENV_FAULT:
            fg = COL_CORAL;   bg = 0x4842; break;
        case env_core::ENV_STALE:
            fg = COL_AMBER;   bg = 0x4100; break;
        case env_core::ENV_SLEEPING:
            fg = COL_SKY;     bg = 0x0212; break;
        default:
            fg = COL_AMBER;   bg = 0x4100; break;
    }
}

static void drawStatusBadge(env_core::EnvState st) {
    uint16_t fg, bg;
    stateBadgeColors(st, fg, bg);
    lcdFillRect(242, 5, 70, 14, bg);
    lcdDrawRect(242, 5, 70, 14, fg);
    char buf[10];
    snprintf(buf, sizeof(buf), "* %-5s", env_core::stateLabel(st));
    lcdDrawText(248, 8, buf, fg, bg, 1, 8);
}

static void drawThickSegment(int16_t x0, int16_t y0, int16_t x1, int16_t y1, uint16_t col) {
    int16_t dx = (x1 > x0) ? (x1 - x0) : (x0 - x1);
    int16_t dy = (y1 > y0) ? (y1 - y0) : (y0 - y1);
    int16_t sx = (x0 < x1) ? 1 : -1;
    int16_t sy = (y0 < y1) ? 1 : -1;
    int16_t err = dx - dy;

    while (true) {
        lcdFillRect((uint16_t)x0, (uint16_t)y0, 1, 2, col);
        if (x0 == x1 && y0 == y1) break;
        int16_t e2 = err * 2;
        if (e2 > -dy) { err -= dy; x0 += sx; }
        if (e2 < dx)  { err += dx; y0 += sy; }
    }
}

static void drawProgressBar(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint8_t pct, uint16_t fillCol) {
    if (pct > 100) pct = 100;
    uint16_t fw = (uint16_t)(((uint32_t)w * pct) / 100);
    if (fw > 0) lcdFillRect(x, y, fw, h, fillCol);
    if (fw < w) lcdFillRect(x + fw, y, w - fw, h, COL_TRACK);
}

static void formatSignedTenth(int16_t valX10, char* out, size_t cap) {
    bool neg = (valX10 < 0);
    int32_t absV = neg ? -(int32_t)valX10 : (int32_t)valX10;
    snprintf(out, cap, "%s%ld.%1ld", neg ? "-" : "", (long)(absV / 10), (long)(absV % 10));
}

static uint32_t calcSnapshotSig(const env_core::EnvSnapshot& s, uint32_t ageSec) {
    uint32_t h = 2166136261UL;
    auto mix = [&](uint32_t v) { h ^= v; h *= 16777619UL; };
    mix(s.co2Ppm);
    mix((uint16_t)s.tempX10);
    mix(s.humiX10);
    mix((uint8_t)s.co2.state);
    mix((uint8_t)s.trH.state);
    mix(s.co2.errCount);
    mix(s.diag.eeprom0x50Ack ? 1u : 0u);
    mix(s.diag.scd400x62Ack ? 1u : 0u);
    mix(s.diag.i2cNackCount);
    mix(s.diag.crcErrCount);
    mix(s.diag.recoverCount);
    mix(s.trendHead);
    mix(s.trendCount);
    mix(ageSec);
    mix((uint8_t)s_trendCh);
    mix(s_diagMode ? 1u : 0u);
    return h;
}

static void drawTrendCard(const env_core::EnvCore& core) {
    const env_core::EnvSnapshot& s = core.snapshot();

    lcdFillRect(9, 153, 302, 65, COL_CARD);

    const char* chTitle = (s_trendCh == TREND_CO2)
                              ? "TREND: CO2 (ppm)"
                              : ((s_trendCh == TREND_TEMP) ? "TREND: TEMP (C)" : "TREND: RH (%RH)");
    uint16_t lineCol = (s_trendCh == TREND_CO2)
                           ? COL_MINT
                           : ((s_trendCh == TREND_TEMP) ? COL_AMBER : COL_SKY);

    lcdDrawText(16, 156, chTitle, COLOR_WHITE, COL_CARD, 1, 18);

    // Plot area: x=16..303 (w=288), y=169..213 (h=44)
    constexpr int16_t GX = 16;
    constexpr int16_t GY = 169;
    constexpr int16_t GW = 288;
    constexpr int16_t GH = 44;

    lcdFillRect(GX, GY, GW, GH, COL_TRACK);
    for (int16_t dx = 4; dx < GW - 4; dx += 10) {
        lcdFillRect(GX + dx, GY + GH / 2, 4, 1, COL_GRID);
    }

    uint8_t cnt = s.trendCount;
    int32_t minV = 0;
    int32_t maxV = 0;
    bool hasAny = false;

    for (uint8_t i = 0; i < cnt; i++) {
        uint16_t co2 = 0, humi = 0;
        int16_t temp = 0;
        uint8_t mask = 0;
        if (!core.getTrendAt(i, co2, temp, humi, mask)) continue;

        bool ok = (s_trendCh == TREND_CO2)
                      ? ((mask & env_core::TREND_VALID_CO2) != 0)
                      : ((mask & env_core::TREND_VALID_TRH) != 0);
        if (!ok) continue;

        int32_t v = (s_trendCh == TREND_CO2) ? (int32_t)co2
                                             : ((s_trendCh == TREND_TEMP) ? (int32_t)temp : (int32_t)humi);
        if (!hasAny) {
            minV = maxV = v;
            hasAny = true;
        } else {
            if (v < minV) minV = v;
            if (v > maxV) maxV = v;
        }
    }

    char rngBuf[22];
    if (!hasAny) {
        snprintf(rngBuf, sizeof(rngBuf), "K0:CH  K1:DIAG");
        lcdDrawText(214, 156, rngBuf, COL_MUTED, COL_CARD, 1, 15);
        lcdDrawText(92, 187, "WAITING FOR SAMPLES", COL_MUTED, COL_TRACK, 1, 20);
        return;
    }

    if (s_trendCh == TREND_CO2) {
        snprintf(rngBuf, sizeof(rngBuf), "%ld-%ld", (long)minV, (long)maxV);
    } else if (s_trendCh == TREND_TEMP) {
        char b1[8], b2[8];
        formatSignedTenth((int16_t)minV, b1, sizeof(b1));
        formatSignedTenth((int16_t)maxV, b2, sizeof(b2));
        snprintf(rngBuf, sizeof(rngBuf), "%s..%sC", b1, b2);
    } else {
        snprintf(rngBuf, sizeof(rngBuf), "%ld.%1ld..%ld.%1ld%%",
                 (long)(minV / 10), (long)(minV % 10),
                 (long)(maxV / 10), (long)(maxV % 10));
    }
    lcdDrawText(206, 156, rngBuf, COL_SOFT, COL_CARD, 1, 16);

    // Pad vertical range so flat lines stay centered
    int32_t pad = (s_trendCh == TREND_CO2) ? 50 : 10;
    if (maxV - minV < pad) {
        int32_t mid = (minV + maxV) / 2;
        minV = mid - pad / 2;
        maxV = mid + pad / 2;
    }
    int32_t span = maxV - minV;
    if (span <= 0) span = 1;

    bool prevValid = false;
    int16_t prevX = 0, prevY = 0;

    for (uint8_t i = 0; i < cnt; i++) {
        uint16_t co2 = 0, humi = 0;
        int16_t temp = 0;
        uint8_t mask = 0;
        if (!core.getTrendAt(i, co2, temp, humi, mask)) {
            prevValid = false;
            continue;
        }
        bool ok = (s_trendCh == TREND_CO2)
                      ? ((mask & env_core::TREND_VALID_CO2) != 0)
                      : ((mask & env_core::TREND_VALID_TRH) != 0);
        if (!ok) {
            // Break line cleanly across gaps (never interpolate to 0)
            prevValid = false;
            continue;
        }

        int32_t v = (s_trendCh == TREND_CO2) ? (int32_t)co2
                                             : ((s_trendCh == TREND_TEMP) ? (int32_t)temp : (int32_t)humi);
        int16_t px = (int16_t)(GX + 4 + ((int32_t)i * (GW - 10)) / (env_core::TREND_LEN - 1));
        int32_t norm = ((v - minV) * (GH - 8)) / span;
        if (norm < 0) norm = 0;
        if (norm > GH - 8) norm = GH - 8;
        int16_t py = (int16_t)(GY + GH - 5 - norm);

        if (prevValid) {
            drawThickSegment(prevX, prevY, px, py, lineCol);
        } else {
            lcdFillRect((uint16_t)px, (uint16_t)py, 2, 2, lineCol);
        }
        prevX = px;
        prevY = py;
        prevValid = true;
    }

    if (prevValid) {
        lcdFillRect((uint16_t)(prevX - 1), (uint16_t)(prevY - 1), 3, 3, COLOR_WHITE);
    }
}

static void drawDiagCard(const env_core::EnvSnapshot& s, uint32_t ageSec) {
    lcdFillRect(9, 153, 302, 65, COL_CARD);
    lcdDrawText(16, 156, "P5 I2C & SENSOR DIAG", COLOR_CYAN, COL_CARD, 1, 22);
    lcdDrawText(254, 156, "K1:BACK", COL_AMBER, COL_CARD, 1, 8);

    char line[50];
    const char* eepStr = !s.diag.probed ? "PEND" : (s.diag.eeprom0x50Ack ? "ACK" : "NACK");
    const char* scdStr = !s.diag.probed ? "PEND" : (s.diag.scd400x62Ack  ? "ACK" : "NACK");
    snprintf(line, sizeof(line), "I2C 0x50(EEP):%-4s 0x62(SCD):%-4s", eepStr, scdStr);
    lcdDrawText(16, 170, line, s.diag.scd400x62Ack ? COL_MINT : COL_AMBER, COL_CARD, 1, 46);

    snprintf(line, sizeof(line), "ST  CO2:%-5s TRH:%-5s PER:%lus",
             env_core::stateLabel(s.co2.state),
             env_core::stateLabel(s.trH.state),
             (unsigned long)(s.periodMs / 1000UL));
    lcdDrawText(16, 183, line, COL_SOFT, COL_CARD, 1, 46);

    snprintf(line, sizeof(line), "ERR NACK:%lu CRC:%lu Z0:%lu REC:%lu",
             (unsigned long)s.diag.i2cNackCount,
             (unsigned long)s.diag.crcErrCount,
             (unsigned long)s.diag.zeroCo2Count,
             (unsigned long)s.diag.recoverCount);
    lcdDrawText(16, 196, line, (s.co2.errCount > 0) ? COL_CORAL : COL_MUTED, COL_CARD, 1, 46);

    if (s.co2.everValid) {
        snprintf(line, sizeof(line), "AGE:%lus  PTS:%u/%u  SRC:%s",
                 (unsigned long)ageSec,
                 (unsigned)s.trendCount,
                 (unsigned)env_core::TREND_LEN,
                 s.demoMode ? "DEMO" : "SCD40");
    } else {
        snprintf(line, sizeof(line), "AGE:--  PTS:%u/%u  SRC:%s",
                 (unsigned)s.trendCount,
                 (unsigned)env_core::TREND_LEN,
                 s.demoMode ? "DEMO" : "NONE");
    }
    lcdDrawText(16, 208, line, COL_MUTED, COL_CARD, 1, 46);
}

} // namespace

void envUiInit() {
    s_trendCh     = TREND_CO2;
    s_diagMode    = false;
    s_forceRedraw = true;
    s_lastState   = 0xFF;
    s_lastOnline  = false;
    s_lastSig     = 0;
}

void envUiCycleTrendChannel() {
    s_trendCh = static_cast<TrendChannel>((static_cast<uint8_t>(s_trendCh) + 1) % TREND_CH_COUNT);
    if (s_diagMode) {
        s_diagMode = false;
    }
    s_forceRedraw = true;
}

void envUiToggleDiagMode() {
    s_diagMode    = !s_diagMode;
    s_forceRedraw = true;
}

void envUiDrawStatic(bool pcOnline) {
    lcdFillRect(0, 0, LCD_W, LCD_H, COL_BG);

    // Top bar (y=0..23)
    lcdFillRect(0, 0, LCD_W, 24, COL_HEADER);
    lcdDrawHLine(0, 24, LCD_W, COL_MINT);
    lcdDrawText(8, 8, "INDOOR AIR", COLOR_WHITE, COL_HEADER, 1, 14);
    lcdDrawText(152, 8, pcOnline ? "--:--:--" : "LOCAL   ", COL_MUTED, COL_HEADER, 1, 8);
    drawStatusBadge(env_core::ENV_WAIT);

    // Card 1: Main CO2 (x=8..311, y=28..93, h=66)
    lcdFillRect(8, 28, 304, 66, COL_CARD);
    lcdDrawRect(8, 28, 304, 66, COL_BORDER);
    lcdFillRect(8, 28, 3, 66, COL_MINT);
    lcdDrawText(16, 33, "CO2 (SCD40)", COL_MUTED, COL_CARD, 1, 16);
    lcdDrawText(16, 50, "----", COL_MUTED, COL_CARD, 4, 4);
    lcdDrawText(118, 66, "ppm", COL_MUTED, COL_CARD, 2, 3);
    lcdDrawText(186, 36, "RANGE 400-2000", COL_MUTED, COL_CARD, 1, 16);
    lcdDrawRect(186, 50, 116, 12, COL_BORDER);
    lcdFillRect(187, 51, 114, 10, COL_TRACK);
    lcdDrawText(186, 68, "WAIT SENSOR...", COL_MUTED, COL_CARD, 1, 18);

    // Card 2L: Indoor Temp / RH (x=8..187, y=98..147, h=50)
    lcdFillRect(8, 98, 180, 50, COL_CARD);
    lcdDrawRect(8, 98, 180, 50, COL_BORDER);
    lcdFillRect(8, 98, 3, 50, COL_AMBER);
    lcdDrawText(16, 103, "TEMP / HUMIDITY", COL_MUTED, COL_CARD, 1, 18);
    lcdDrawText(16, 119, "--.-", COL_MUTED, COL_CARD, 2, 4);
    lcdDrawRect(68, 120, 4, 4, COL_MUTED);
    lcdDrawChar(74, 119, 'C', COL_MUTED, COL_CARD, 2);
    lcdDrawText(114, 119, "--.-%", COL_MUTED, COL_CARD, 2, 5);

    // Card 2R: PM2.5 / PM10 Placeholder (x=192..311, y=98..147, h=50)
    lcdFillRect(192, 98, 120, 50, COL_CARD);
    lcdDrawRect(192, 98, 120, 50, COL_BORDER);
    lcdFillRect(192, 98, 3, 50, COL_MUTED);
    lcdDrawText(200, 103, "PM2.5 / PM10", COL_MUTED, COL_CARD, 1, 14);
    lcdDrawText(200, 117, "2.5: -- ug/m3", COL_MUTED, COL_CARD, 1, 15);
    lcdDrawText(200, 130, " 10: -- ug/m3", COL_MUTED, COL_CARD, 1, 15);

    // Card 3: Trend / Diagnostics (x=8..311, y=152..219, h=68)
    lcdFillRect(8, 152, 304, 68, COL_CARD);
    lcdDrawRect(8, 152, 304, 68, COL_BORDER);

    s_forceRedraw = true;
    s_lastState   = 0xFF;
    s_lastOnline  = pcOnline;
    s_lastSig     = 0;
}

void envUiUpdate(const env_core::EnvCore& core,
                 bool pcOnline,
                 uint8_t hour,
                 uint8_t minute,
                 uint8_t second,
                 uint32_t nowMs) {
    const env_core::EnvSnapshot& s = core.snapshot();

    // Top bar clock / LOCAL indicator
    if (pcOnline) {
        char tbuf[12];
        snprintf(tbuf, sizeof(tbuf), "%02u:%02u:%02u", (unsigned)hour, (unsigned)minute, (unsigned)second);
        lcdDrawText(152, 8, tbuf, COLOR_CYAN, COL_HEADER, 1, 8);
    } else if (s_forceRedraw || s_lastOnline) {
        lcdDrawText(152, 8, "LOCAL   ", COL_MINT, COL_HEADER, 1, 8);
    }
    s_lastOnline = pcOnline;

    if (s_forceRedraw) {
        lcdDrawText(8, 8, s.demoMode ? "INDOOR DEMO" : "INDOOR AIR ", s.demoMode ? COL_AMBER : COLOR_WHITE, COL_HEADER, 1, 14);
    }

    uint32_t ageSec = s.co2.everValid ? ((uint32_t)(nowMs - s.co2.lastValidMs) / 1000UL) : 0UL;
    uint32_t sig = calcSnapshotSig(s, ageSec);

    if (!s_forceRedraw && sig == s_lastSig) {
        return;
    }
    s_lastSig = sig;

    // Status badge
    if (s_forceRedraw || s_lastState != (uint8_t)s.co2.state) {
        drawStatusBadge(s.co2.state);
        s_lastState = (uint8_t)s.co2.state;
    }

    // 1. Main CO2 card
    bool co2Ok = (s.co2.state == env_core::ENV_OK);
    uint16_t cCol = co2Color(s.co2Ppm, co2Ok);
    lcdFillRect(8, 29, 3, 64, cCol);

    char co2Buf[8];
    if (co2Ok) {
        snprintf(co2Buf, sizeof(co2Buf), "%4u", (unsigned)s.co2Ppm);
    } else {
        snprintf(co2Buf, sizeof(co2Buf), "----");
    }
    lcdDrawText(16, 50, co2Buf, cCol, COL_CARD, 4, 4);
    lcdDrawText(118, 66, "ppm", co2Ok ? COL_SOFT : COL_MUTED, COL_CARD, 2, 3);

    uint8_t barPct = 0;
    if (co2Ok && s.co2Ppm > 400) {
        uint32_t rel = (uint32_t)(s.co2Ppm - 400);
        barPct = (rel >= 1600UL) ? 100 : (uint8_t)((rel * 100UL) / 1600UL);
    }
    drawProgressBar(187, 51, 114, 10, barPct, cCol);

    char subBuf[22];
    if (co2Ok) {
        snprintf(subBuf, sizeof(subBuf), "AGE:%lus  OK", (unsigned long)ageSec);
    } else if (s.co2.state == env_core::ENV_SLEEPING) {
        snprintf(subBuf, sizeof(subBuf), "MODE: SLEEP");
    } else if (s.co2.state == env_core::ENV_STALE) {
        snprintf(subBuf, sizeof(subBuf), "STALE (%lus)", (unsigned long)ageSec);
    } else if (s.co2.state == env_core::ENV_FAULT) {
        if (s.diag.probed && !s.diag.scd400x62Ack) {
            snprintf(subBuf, sizeof(subBuf), "NO SCD40 (0x62)");
        } else {
            snprintf(subBuf, sizeof(subBuf), "FAULT ERR:%lu", (unsigned long)s.co2.errCount);
        }
    } else {
        snprintf(subBuf, sizeof(subBuf), "WAIT SAMPLE...");
    }
    lcdDrawText(186, 68, subBuf, co2Ok ? COL_SOFT : COL_AMBER, COL_CARD, 1, 18);

    // 2. Temp / RH card
    bool trhOk = (s.trH.state == env_core::ENV_OK);
    char tStr[10];
    char hStr[10];
    if (trhOk) {
        formatSignedTenth(s.tempX10, tStr, sizeof(tStr));
        snprintf(hStr, sizeof(hStr), "%u.%1u%%", (unsigned)(s.humiX10 / 10), (unsigned)(s.humiX10 % 10));
    } else {
        snprintf(tStr, sizeof(tStr), "--.-");
        snprintf(hStr, sizeof(hStr), "--.-%%");
    }
    lcdFillRect(14, 118, 170, 18, COL_CARD);
    uint16_t tCol = trhOk ? COLOR_WHITE : COL_MUTED;
    uint16_t tLen = (uint16_t)strlen(tStr);
    lcdDrawText(16, 119, tStr, tCol, COL_CARD, 2, tLen);
    uint16_t degX = (uint16_t)(16 + tLen * 12 + 3);
    lcdDrawRect(degX, 120, 4, 4, trhOk ? COL_AMBER : COL_MUTED);
    lcdDrawChar((uint16_t)(degX + 6), 119, 'C', tCol, COL_CARD, 2);
    lcdDrawText(114, 119, hStr, tCol, COL_CARD, 2, 6);

    // 3. Bottom Trend / Diagnostics card
    if (s_diagMode) {
        drawDiagCard(s, ageSec);
    } else {
        drawTrendCard(core);
    }

    s_forceRedraw = false;
}
