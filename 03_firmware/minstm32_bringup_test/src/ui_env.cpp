/**
 * 正点原子 MiniSTM32 (320x240 ILI9341) — 页面 6：空气质量监测 (AIR QUALITY: 温湿度 + CO2)
 *
 * 布局（暗色赛博卡片风，局部重绘，零全屏缓冲，三行等高 61px 均分，间隙 4px）：
 *   [0..23]    顶栏：AIR QUALITY (或 DEMO) | 时钟/LOCAL | 统一状态图标
 *   [29..89]   主卡：室内温湿度超大双栏读数 (TEMPERATURE / HUMIDITY, scale=3)
 *   [94..154]  中排双卡：左卡 CO2 读数 (w=150, 四级色阶)；右卡 PM2.5 / PM10 预留 (w=150)
 *   [159..219] 底卡：44 点趋势折线图（min:x  max:x，KEY0 切通道）或 P5 I2C 诊断视图（KEY1 切换）
 *   [224..239] 共享底部 STM32 MCU 资源监控条
 */

#include "ui_env.h"
#include "lcd_driver.h"
#include "ui_status_icons.h"

#include <stdio.h>
#include <string.h>

namespace {

constexpr uint16_t COL_BG       = 0x0863;
constexpr uint16_t COL_HEADER   = 0x10C5;
constexpr uint16_t COL_CARD     = 0x10E6;
constexpr uint16_t COL_BORDER     = 0x29A9;
constexpr uint16_t COL_SEL_BORDER = 0x6B6D;
constexpr uint16_t COL_TRACK      = 0x1927;
constexpr uint16_t COL_GRID     = 0x2169;
constexpr uint16_t COL_MUTED    = 0x8C71;
constexpr uint16_t COL_SOFT     = 0xCE79;
constexpr uint16_t COL_MINT     = 0x07EC;
constexpr uint16_t COL_SKY      = 0x3DFF;
constexpr uint16_t COL_YELLOW   = 0xFFE0;
constexpr uint16_t COL_AMBER    = 0xFD20;
constexpr uint16_t COL_ORANGE   = 0xFB20;
constexpr uint16_t COL_CORAL    = 0xFB2C;
constexpr uint16_t COL_DANGER   = 0xF800;

// 国标 HJ 633-2012 / GB/T 18883-2022 六级空气质量色阶（与桌面伴侣 RGB888 一致）
constexpr uint16_t COL_GB_L1    = 0x262B; // 一级优：翠绿 #22C55E
constexpr uint16_t COL_GB_L2    = 0xED81; // 二级良：明黄 #EAB308
constexpr uint16_t COL_GB_L3    = 0xFB82; // 三级轻度污染：橙色 #F97316
constexpr uint16_t COL_GB_L4    = 0xEA28; // 四级中度污染：红色 #EF4444
constexpr uint16_t COL_GB_L5    = 0xAABE; // 五级重度污染：紫色 #A855F7
constexpr uint16_t COL_GB_L6    = 0xC8E9; // 六级严重污染：褐红 #C81E4E

enum TrendChannel : uint8_t {
    TREND_TRH  = 0, // 温湿度合并双折线
    TREND_CO2  = 1, // CO2 折线
    TREND_PM   = 2, // PM2.5 / PM10 预留折线
    TREND_CH_COUNT = 3
};

static TrendChannel s_trendCh     = TREND_TRH;
static bool         s_trend8h     = false; // false=1H (60x1m), true=8H (96x5m)
static bool         s_diagMode    = false;
static bool         s_forceRedraw = true;
static bool         s_lastOnline  = false;
static uint32_t     s_lastSig     = 0;

static uint16_t gbGradeColor(uint8_t grade) {
    switch (grade) {
        case 0:  return COL_GB_L1;
        case 1:  return COL_GB_L2;
        case 2:  return COL_GB_L3;
        case 3:  return COL_GB_L4;
        case 4:  return COL_GB_L5;
        default: return COL_GB_L6;
    }
}

static uint8_t co2GbGrade(uint16_t ppm) {
    // GB/T 18883-2022: <=1000 优, 1001..1500 良, 1501..2000 轻度污染, >2000 中度污染
    if (ppm <= 1000) return 0;
    if (ppm <= 1500) return 1;
    if (ppm <= 2000) return 2;
    return 3;
}

static uint8_t pm25GbGrade(uint16_t ug) {
    // GB 3095-2012 / HJ 633-2012: 35 / 75 / 115 / 150 / 250 ug/m3
    if (ug <= 35)  return 0;
    if (ug <= 75)  return 1;
    if (ug <= 115) return 2;
    if (ug <= 150) return 3;
    if (ug <= 250) return 4;
    return 5;
}

static uint8_t pm10GbGrade(uint16_t ug) {
    // GB 3095-2012 / HJ 633-2012: 50 / 150 / 250 / 350 / 420 ug/m3
    if (ug <= 50)  return 0;
    if (ug <= 150) return 1;
    if (ug <= 250) return 2;
    if (ug <= 350) return 3;
    if (ug <= 420) return 4;
    return 5;
}

static uint16_t co2Color(uint16_t ppm, bool valid) {
    if (!valid) return COL_MUTED;
    return gbGradeColor(co2GbGrade(ppm));
}

static uint16_t pm25Color(uint16_t ug, env_core::EnvState st) {
    if (st != env_core::ENV_OK) return COL_MUTED;
    return gbGradeColor(pm25GbGrade(ug));
}

static uint16_t pm10Color(uint16_t ug, env_core::EnvState st) {
    if (st != env_core::ENV_OK) return COL_MUTED;
    return gbGradeColor(pm10GbGrade(ug));
}

static void drawThinSegment(int16_t x0, int16_t y0, int16_t x1, int16_t y1, uint16_t col) {
    int16_t dx = (x1 > x0) ? (x1 - x0) : (x0 - x1);
    int16_t dy = (y1 > y0) ? (y1 - y0) : (y0 - y1);
    int16_t sx = (x0 < x1) ? 1 : -1;
    int16_t sy = (y0 < y1) ? 1 : -1;
    int16_t err = dx - dy;

    while (true) {
        lcdFillRect((uint16_t)x0, (uint16_t)y0, 1, 1, col);
        if (x0 == x1 && y0 == y1) break;
        int16_t e2 = err * 2;
        if (e2 > -dy) { err -= dy; x0 += sx; }
        if (e2 < dx)  { err += dx; y0 += sy; }
    }
}

static void drawCardBorder(uint16_t x, uint16_t y, uint16_t w, uint16_t h, bool selected) {
    uint16_t col = selected ? COL_SEL_BORDER : COL_BORDER;
    lcdDrawRect(x, y, w, h, col);
    lcdDrawRect((uint16_t)(x + 1), (uint16_t)(y + 1),
                (uint16_t)(w - 2), (uint16_t)(h - 2),
                selected ? COL_SEL_BORDER : COL_CARD);
}

static void formatSignedTenth(int16_t valX10, char* out, size_t cap) {
    bool neg = (valX10 < 0);
    int32_t absV = neg ? -(int32_t)valX10 : (int32_t)valX10;
    snprintf(out, cap, "%s%ld.%1ld", neg ? "-" : "", (long)(absV / 10), (long)(absV % 10));
}

static uint32_t calcSnapshotSig(const env_core::EnvCore& core, uint32_t ageSec, uint8_t pmWarmSec) {
    const env_core::EnvSnapshot& s = core.snapshot();
    uint32_t h = 2166136261UL;
    auto mix = [&](uint32_t v) { h ^= v; h *= 16777619UL; };
    mix(s.co2Ppm);
    mix((uint16_t)s.tempX10);
    mix(s.humiX10);
    mix(s.pm25Ug);
    mix(s.pm10Ug);
    mix((uint8_t)s.co2.state);
    mix((uint8_t)s.trH.state);
    mix((uint8_t)s.pm.state);
    mix(pmWarmSec);
    mix(s.co2.errCount);
    mix(s.pm.errCount);
    mix(s.diag.eeprom0x50Ack ? 1u : 0u);
    mix(s.diag.scd400x62Ack ? 1u : 0u);
    mix(s.diag.i2cNackCount);
    mix(s.diag.crcErrCount);
    mix(s.diag.recoverCount);
    mix(s.diag.pmFrameCount);
    mix(s.diag.pmCrcErrCount);
    mix(s.diag.pmRxOverflowCount);
    mix(s.trend1hHead);
    mix(s.trend1hCount);
    mix(core.getTrend1hCount());
    mix(s.trend8hHead);
    mix(s.trend8hCount);
    mix(core.getTrend8hCount());
    mix(ageSec);
    mix((uint8_t)s_trendCh);
    mix(s_trend8h ? 1u : 0u);
    mix(s_diagMode ? 1u : 0u);
    return h;
}

static void drawTrendCard(const env_core::EnvCore& core, uint8_t pmWarmSec) {
    lcdFillRect(9, 160, 302, 59, COL_CARD);

    // Plot area: x=16..303 (w=288), y=175..214 (h=40)
    constexpr int16_t GX = 16;
    constexpr int16_t GY = 175;
    constexpr int16_t GW = 288;
    constexpr int16_t GH = 40;

    lcdFillRect(GX, GY, GW, GH, COL_TRACK);
    for (int16_t dx = 4; dx < GW - 4; dx += 10) {
        lcdFillRect(GX + dx, GY + GH / 2, 4, 1, COL_GRID);
    }

    const uint8_t cnt     = s_trend8h ? core.getTrend8hCount() : core.getTrend1hCount();
    const uint8_t maxPts  = s_trend8h ? env_core::TREND_8H_LEN : env_core::TREND_1H_LEN;
    const char*   spanLbl = s_trend8h ? "8H" : "1H";

    auto readPoint = [&](uint8_t idx, env_core::TrendSlot& slot) -> bool {
        return s_trend8h ? core.getTrend8hAt(idx, slot) : core.getTrend1hAt(idx, slot);
    };

    // --- 1. PM2.5 / PM10 合并双折线统计图 (橙=PM2.5, 蓝=PM10) ---
    if (s_trendCh == TREND_PM) {
        lcdDrawText(16, 163, "PM2.5", COL_AMBER, COL_CARD, 1, 5);
        lcdDrawText(46, 163, "/", COL_MUTED, COL_CARD, 1, 1);
        lcdDrawText(52, 163, "10", COL_SKY, COL_CARD, 1, 2);
        lcdDrawText(68, 163, spanLbl, COLOR_CYAN, COL_CARD, 1, 2);

        int32_t min25 = 0, max25 = 0;
        int32_t min10 = 0, max10 = 0;
        bool hasAny = false;

        for (uint8_t i = 0; i < cnt; i++) {
            env_core::TrendSlot slot{};
            if (!readPoint(i, slot)) continue;
            if ((slot.validMask & env_core::TREND_VALID_PM) == 0) continue;

            if (!hasAny) {
                min25 = max25 = slot.pm25Ug;
                min10 = max10 = slot.pm10Ug;
                hasAny = true;
            } else {
                if (slot.pm25Ug < min25) min25 = slot.pm25Ug;
                if (slot.pm25Ug > max25) max25 = slot.pm25Ug;
                if (slot.pm10Ug < min10) min10 = slot.pm10Ug;
                if (slot.pm10Ug > max10) max10 = slot.pm10Ug;
            }
        }

        if (!hasAny) {
            const char* pmRng = "2.5:--  10:--";
            uint16_t pmLen = (uint16_t)strlen(pmRng);
            lcdDrawText((uint16_t)(304 - pmLen * 6), 163, pmRng, COL_SOFT, COL_CARD, 1, pmLen);
            const env_core::EnvSnapshot& snap = core.snapshot();
            char msg[28];
            if (snap.pm.state == env_core::ENV_WARMUP) {
                snprintf(msg, sizeof(msg), "PM WARMING UP (%us)", (unsigned)pmWarmSec);
            } else if (snap.pm.state == env_core::ENV_SLEEPING) {
                snprintf(msg, sizeof(msg), "PM SENSOR SLEEPING");
            } else {
                snprintf(msg, sizeof(msg), "WAITING FOR PM SAMPLES");
            }
            uint16_t mLen = (uint16_t)strlen(msg);
            uint16_t mX = (mLen * 6 < GW) ? (uint16_t)(GX + (GW - mLen * 6) / 2) : GX;
            lcdDrawText(mX, 191, msg, COL_MUTED, COL_TRACK, 1, mLen);
            return;
        }

        char pmRng[32];
        snprintf(pmRng, sizeof(pmRng), "2.5:%ld-%ld 10:%ld-%ld",
                 (long)min25, (long)max25, (long)min10, (long)max10);
        uint16_t pmLen = (uint16_t)strlen(pmRng);
        uint16_t pmX = (pmLen * 6 < 220) ? (uint16_t)(304 - pmLen * 6) : 84;
        lcdDrawText(pmX, 163, pmRng, COL_SOFT, COL_CARD, 1, pmLen);

        int32_t minAll = (min25 < min10) ? min25 : min10;
        int32_t maxAll = (max25 > max10) ? max25 : max10;
        if (maxAll - minAll < 20) {
            int32_t mid = (minAll + maxAll) / 2;
            minAll = (mid > 10) ? (mid - 10) : 0;
            maxAll = minAll + 20;
        }
        int32_t spanAll = (maxAll > minAll) ? (maxAll - minAll) : 1;

        // 先画 PM10 折线 (天蓝)
        bool prevValid = false;
        int16_t prevX = 0, prevY = 0;
        for (uint8_t i = 0; i < cnt; i++) {
            env_core::TrendSlot slot{};
            if (!readPoint(i, slot) || ((slot.validMask & env_core::TREND_VALID_PM) == 0)) {
                prevValid = false;
                continue;
            }
            if ((slot.validMask & env_core::TREND_GAP_BEFORE_PM) != 0) {
                prevValid = false;
            }
            int16_t px = (int16_t)(GX + 4 + ((int32_t)i * (GW - 10)) / (maxPts - 1));
            int32_t norm = (((int32_t)slot.pm10Ug - minAll) * (GH - 8)) / spanAll;
            if (norm < 0) norm = 0;
            if (norm > GH - 8) norm = GH - 8;
            int16_t py = (int16_t)(GY + GH - 5 - norm);
            if (prevValid) drawThinSegment(prevX, prevY, px, py, COL_SKY);
            else lcdFillRect((uint16_t)px, (uint16_t)py, 1, 1, COL_SKY);
            prevX = px; prevY = py; prevValid = true;
        }

        // 再画 PM2.5 折线 (琥珀橙)
        prevValid = false;
        for (uint8_t i = 0; i < cnt; i++) {
            env_core::TrendSlot slot{};
            if (!readPoint(i, slot) || ((slot.validMask & env_core::TREND_VALID_PM) == 0)) {
                prevValid = false;
                continue;
            }
            if ((slot.validMask & env_core::TREND_GAP_BEFORE_PM) != 0) {
                prevValid = false;
            }
            int16_t px = (int16_t)(GX + 4 + ((int32_t)i * (GW - 10)) / (maxPts - 1));
            int32_t norm = (((int32_t)slot.pm25Ug - minAll) * (GH - 8)) / spanAll;
            if (norm < 0) norm = 0;
            if (norm > GH - 8) norm = GH - 8;
            int16_t py = (int16_t)(GY + GH - 5 - norm);
            if (prevValid) drawThinSegment(prevX, prevY, px, py, COL_AMBER);
            else lcdFillRect((uint16_t)px, (uint16_t)py, 1, 1, COL_AMBER);
            prevX = px; prevY = py; prevValid = true;
        }
        return;
    }

    // --- 2. 温湿度合并双折线统计图 (橙=温度, 蓝=湿度) ---
    if (s_trendCh == TREND_TRH) {
        lcdDrawText(16, 163, "T", COL_AMBER, COL_CARD, 1, 1);
        lcdDrawText(22, 163, "/", COL_MUTED, COL_CARD, 1, 1);
        lcdDrawText(28, 163, "RH", COL_SKY, COL_CARD, 1, 2);
        lcdDrawText(46, 163, spanLbl, COLOR_CYAN, COL_CARD, 1, 2);

        int32_t minT = 0, maxT = 0;
        int32_t minH = 0, maxH = 0;
        bool hasAny = false;

        for (uint8_t i = 0; i < cnt; i++) {
            env_core::TrendSlot slot{};
            if (!readPoint(i, slot)) continue;
            if ((slot.validMask & env_core::TREND_VALID_TRH) == 0) continue;

            if (!hasAny) {
                minT = maxT = slot.tempX10;
                minH = maxH = slot.humiX10;
                hasAny = true;
            } else {
                if (slot.tempX10 < minT) minT = slot.tempX10;
                if (slot.tempX10 > maxT) maxT = slot.tempX10;
                if (slot.humiX10 < minH) minH = slot.humiX10;
                if (slot.humiX10 > maxH) maxH = slot.humiX10;
            }
        }

        if (!hasAny) {
            const char* emptyTrh = "T:--  RH:--";
            uint16_t eLen = (uint16_t)strlen(emptyTrh);
            lcdDrawText((uint16_t)(304 - eLen * 6), 163, emptyTrh, COL_SOFT, COL_CARD, 1, eLen);
            lcdDrawText(92, 191, "WAITING FOR SAMPLES", COL_MUTED, COL_TRACK, 1, 20);
            return;
        }

        char bT1[8], bT2[8], tRng[20], hRng[20];
        formatSignedTenth((int16_t)minT, bT1, sizeof(bT1));
        formatSignedTenth((int16_t)maxT, bT2, sizeof(bT2));
        snprintf(tRng, sizeof(tRng), "T:%s-%sC", bT1, bT2);
        snprintf(hRng, sizeof(hRng), "RH:%ld.%1ld-%ld.%1ld%%",
                 (long)(minH / 10), (long)(minH % 10),
                 (long)(maxH / 10), (long)(maxH % 10));

        uint16_t tLen = (uint16_t)strlen(tRng);
        uint16_t hLen = (uint16_t)strlen(hRng);
        uint16_t hX = (hLen * 6 < 230) ? (uint16_t)(304 - hLen * 6) : 74;
        uint16_t tW = (uint16_t)(tLen * 6);
        uint16_t tX = (hX > tW + 8) ? (uint16_t)(hX - tW - 8) : 64;
        lcdDrawText(tX, 163, tRng, COL_SOFT, COL_CARD, 1, tLen);
        lcdDrawText(hX, 163, hRng, COL_SOFT, COL_CARD, 1, hLen);

        if (maxT - minT < 10) {
            int32_t mid = (minT + maxT) / 2;
            minT = mid - 5;
            maxT = mid + 5;
        }
        if (maxH - minH < 10) {
            int32_t mid = (minH + maxH) / 2;
            minH = mid - 5;
            maxH = mid + 5;
        }
        int32_t spanT = (maxT > minT) ? (maxT - minT) : 1;
        int32_t spanH = (maxH > minH) ? (maxH - minH) : 1;

        // 先画湿度折线 (天蓝)
        bool prevValid = false;
        int16_t prevX = 0, prevY = 0;
        for (uint8_t i = 0; i < cnt; i++) {
            env_core::TrendSlot slot{};
            if (!readPoint(i, slot) || ((slot.validMask & env_core::TREND_VALID_TRH) == 0)) {
                prevValid = false;
                continue;
            }
            if ((slot.validMask & env_core::TREND_GAP_BEFORE_TRH) != 0) {
                prevValid = false;
            }
            int16_t px = (int16_t)(GX + 4 + ((int32_t)i * (GW - 10)) / (maxPts - 1));
            int32_t norm = (((int32_t)slot.humiX10 - minH) * (GH - 8)) / spanH;
            if (norm < 0) norm = 0;
            if (norm > GH - 8) norm = GH - 8;
            int16_t py = (int16_t)(GY + GH - 5 - norm);
            if (prevValid) drawThinSegment(prevX, prevY, px, py, COL_SKY);
            else lcdFillRect((uint16_t)px, (uint16_t)py, 1, 1, COL_SKY);
            prevX = px; prevY = py; prevValid = true;
        }

        // 再画温度折线 (琥珀橙)
        prevValid = false;
        for (uint8_t i = 0; i < cnt; i++) {
            env_core::TrendSlot slot{};
            if (!readPoint(i, slot) || ((slot.validMask & env_core::TREND_VALID_TRH) == 0)) {
                prevValid = false;
                continue;
            }
            if ((slot.validMask & env_core::TREND_GAP_BEFORE_TRH) != 0) {
                prevValid = false;
            }
            int16_t px = (int16_t)(GX + 4 + ((int32_t)i * (GW - 10)) / (maxPts - 1));
            int32_t norm = (((int32_t)slot.tempX10 - minT) * (GH - 8)) / spanT;
            if (norm < 0) norm = 0;
            if (norm > GH - 8) norm = GH - 8;
            int16_t py = (int16_t)(GY + GH - 5 - norm);
            if (prevValid) drawThinSegment(prevX, prevY, px, py, COL_AMBER);
            else lcdFillRect((uint16_t)px, (uint16_t)py, 1, 1, COL_AMBER);
            prevX = px; prevY = py; prevValid = true;
        }
        return;
    }

    // --- 3. CO2 统计图 ---
    lcdDrawText(16, 163, "CO2", COLOR_WHITE, COL_CARD, 1, 3);
    lcdDrawText(40, 163, spanLbl, COLOR_CYAN, COL_CARD, 1, 2);

    int32_t minV = 0;
    int32_t maxV = 0;
    bool hasAny = false;

    for (uint8_t i = 0; i < cnt; i++) {
        env_core::TrendSlot slot{};
        if (!readPoint(i, slot)) continue;
        if ((slot.validMask & env_core::TREND_VALID_CO2) == 0) continue;

        int32_t v = (int32_t)slot.co2Ppm;
        if (!hasAny) {
            minV = maxV = v;
            hasAny = true;
        } else {
            if (v < minV) minV = v;
            if (v > maxV) maxV = v;
        }
    }

    char rngBuf[28];
    if (!hasAny) {
        const char* emptyCo2 = "PPM:--";
        uint16_t eLen = (uint16_t)strlen(emptyCo2);
        lcdDrawText((uint16_t)(304 - eLen * 6), 163, emptyCo2, COL_SOFT, COL_CARD, 1, eLen);
        lcdDrawText(92, 191, "WAITING FOR SAMPLES", COL_MUTED, COL_TRACK, 1, 20);
        return;
    }

    snprintf(rngBuf, sizeof(rngBuf), "PPM:%ld-%ld", (long)minV, (long)maxV);
    uint16_t rngLen = (uint16_t)strlen(rngBuf);
    uint16_t rngX = (rngLen * 6 < 240) ? (uint16_t)(304 - rngLen * 6) : 64;
    lcdDrawText(rngX, 163, rngBuf, COL_SOFT, COL_CARD, 1, rngLen);

    if (maxV - minV < 50) {
        int32_t mid = (minV + maxV) / 2;
        minV = mid - 25;
        maxV = mid + 25;
    }
    int32_t span = maxV - minV;
    if (span <= 0) span = 1;

    bool prevValid = false;
    int16_t prevX = 0, prevY = 0;

    for (uint8_t i = 0; i < cnt; i++) {
        env_core::TrendSlot slot{};
        if (!readPoint(i, slot) || ((slot.validMask & env_core::TREND_VALID_CO2) == 0)) {
            prevValid = false;
            continue;
        }
        if ((slot.validMask & env_core::TREND_GAP_BEFORE_CO2) != 0) {
            prevValid = false;
        }

        int32_t v = (int32_t)slot.co2Ppm;
        int16_t px = (int16_t)(GX + 4 + ((int32_t)i * (GW - 10)) / (maxPts - 1));
        int32_t norm = ((v - minV) * (GH - 8)) / span;
        if (norm < 0) norm = 0;
        if (norm > GH - 8) norm = GH - 8;
        int16_t py = (int16_t)(GY + GH - 5 - norm);

        if (prevValid) {
            drawThinSegment(prevX, prevY, px, py, COL_SOFT);
        } else {
            lcdFillRect((uint16_t)px, (uint16_t)py, 1, 1, COL_SOFT);
        }
        prevX = px;
        prevY = py;
        prevValid = true;
    }
}

static void drawDiagCard(const env_core::EnvSnapshot& s, uint32_t ageSec, uint8_t pmWarmSec) {
    lcdFillRect(9, 160, 302, 59, COL_CARD);
    lcdDrawText(16, 163, "ENV & BUS DIAG", COLOR_CYAN, COL_CARD, 1, 14);
    lcdDrawText(190, 163, "K0:PM  K1:BACK", COL_AMBER, COL_CARD, 1, 14);

    char line[50];
    char pmTag[8];
    if (s.pm.state == env_core::ENV_WARMUP) {
        snprintf(pmTag, sizeof(pmTag), "W%02us", (unsigned)pmWarmSec);
    } else {
        snprintf(pmTag, sizeof(pmTag), "%s", env_core::stateLabel(s.pm.state));
    }
    const char* eepStr = !s.diag.probed ? "PEND" : (s.diag.eeprom0x50Ack ? "ACK" : "NACK");
    const char* scdStr = !s.diag.probed ? "PEND" : (s.diag.scd400x62Ack  ? "ACK" : "NACK");
    snprintf(line, sizeof(line), "I2C 50:%-4s 62:%-4s PM:%-5s", eepStr, scdStr, pmTag);
    lcdDrawText(16, 175, line, s.diag.scd400x62Ack ? COL_MINT : COL_AMBER, COL_CARD, 1, 46);

    snprintf(line, sizeof(line), "ST  CO2:%-5s TRH:%-5s PER:%lus",
             env_core::stateLabel(s.co2.state),
             env_core::stateLabel(s.trH.state),
             (unsigned long)(s.periodMs / 1000UL));
    lcdDrawText(16, 186, line, COL_SOFT, COL_CARD, 1, 46);

    snprintf(line, sizeof(line), "ERR N:%lu C:%lu PMF:%lu E:%lu O:%lu",
             (unsigned long)s.diag.i2cNackCount,
             (unsigned long)s.diag.crcErrCount,
             (unsigned long)s.diag.pmFrameCount,
             (unsigned long)s.diag.pmCrcErrCount,
             (unsigned long)s.diag.pmRxOverflowCount);
    lcdDrawText(16, 197, line, (s.co2.errCount > 0 || s.pm.errCount > 0) ? COL_CORAL : COL_MUTED, COL_CARD, 1, 46);

    if (s.co2.everValid) {
        snprintf(line, sizeof(line), "AGE:%lus 1H:%u/%u 8H:%u/%u",
                 (unsigned long)ageSec,
                 (unsigned)s.trend1hCount,
                 (unsigned)env_core::TREND_1H_LEN,
                 (unsigned)s.trend8hCount,
                 (unsigned)env_core::TREND_8H_LEN);
    } else {
        snprintf(line, sizeof(line), "AGE:-- 1H:%u/%u 8H:%u/%u",
                 (unsigned)s.trend1hCount,
                 (unsigned)env_core::TREND_1H_LEN,
                 (unsigned)s.trend8hCount,
                 (unsigned)env_core::TREND_8H_LEN);
    }
    lcdDrawText(16, 208, line, COL_MUTED, COL_CARD, 1, 46);
}

} // namespace

void envUiInit() {
    s_trendCh     = TREND_TRH;
    s_trend8h     = false;
    s_diagMode    = false;
    s_forceRedraw = true;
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

void envUiSetDiagMode(bool enable) {
    if (s_diagMode != enable) {
        s_diagMode    = enable;
        s_forceRedraw = true;
    }
}

bool envUiIsDiagMode() {
    return s_diagMode;
}

bool envUiHandleTouch(uint16_t x, uint16_t y) {
    // 点击底部折线图区域：切换 1H / 8H 统计图
    if (y >= 158 && y <= 221 && x >= 4 && x <= 315) {
        if (s_diagMode) {
            s_diagMode = false;
        } else {
            s_trend8h = !s_trend8h;
        }
        s_forceRedraw = true;
        return true;
    }

    TrendChannel target = s_trendCh;
    bool hit = false;

    if (y >= 20 && y <= 92 && x >= 4 && x <= 315) {
        target = TREND_TRH;
        hit = true;
    } else if (y >= 93 && y <= 156 && x >= 4 && x <= 159) {
        target = TREND_CO2;
        hit = true;
    } else if (y >= 93 && y <= 156 && x >= 160 && x <= 315) {
        target = TREND_PM;
        hit = true;
    }

    if (!hit) return false;
    if (s_trendCh == target && !s_diagMode) return false;

    s_trendCh     = target;
    s_diagMode    = false;
    s_forceRedraw = true;
    return true;
}

void envUiDrawStatic(bool pcOnline) {
    lcdFillRect(0, 0, LCD_W, LCD_H, COL_BG);

    // Top bar (y=0..23)
    lcdFillRect(0, 0, LCD_W, 24, COL_HEADER);
    lcdDrawHLine(0, 24, LCD_W, COLOR_CYAN);
    lcdDrawText(8, 8, "AIR QUALITY", COLOR_WHITE, COL_HEADER, 1, 14);
    lcdDrawText(152, 8, pcOnline ? "--:--:--" : "LOCAL   ", COL_MUTED, COL_HEADER, 1, 8);
    statusIconsDraw(true);

    // Card 1: Main Temp / Humidity (x=8..311, y=29..89, h=61)
    lcdFillRect(8, 29, 304, 61, COL_CARD);
    lcdDrawRect(8, 29, 304, 61, COL_BORDER);
    lcdDrawText(20, 35, "TEMPERATURE", COL_MUTED, COL_CARD, 1, 14);
    lcdDrawText(20, 54, "--.-", COL_MUTED, COL_CARD, 3, 4);
    lcdDrawRect(95, 55, 5, 5, COL_MUTED);
    lcdDrawChar(103, 54, 'C', COL_MUTED, COL_CARD, 3);
    lcdFillRect(160, 36, 1, 47, COL_BORDER);
    lcdDrawText(174, 35, "HUMIDITY", COL_MUTED, COL_CARD, 1, 12);
    lcdDrawText(174, 54, "--.-%", COL_MUTED, COL_CARD, 3, 5);

    // Card 2L: CO2 (x=8..157, y=94..154, w=150, h=61)
    lcdFillRect(8, 94, 150, 61, COL_CARD);
    lcdDrawRect(8, 94, 150, 61, COL_BORDER);
    lcdFillRect(8, 95, 4, 59, COL_MUTED);
    lcdDrawText(22, 100, "CO2", COL_MUTED, COL_CARD, 1, 6);
    lcdDrawText(22, 119, "----", COL_MUTED, COL_CARD, 3, 4);
    lcdDrawText(99, 126, "ppm", COL_MUTED, COL_CARD, 2, 3);

    // Card 2R: PM2.5 / PM10 Placeholder (x=162..311, y=94..154, w=150, h=61)
    lcdFillRect(162, 94, 150, 61, COL_CARD);
    lcdDrawRect(162, 94, 150, 61, COL_BORDER);
    lcdFillRect(162, 95, 3, 59, COL_MUTED);
    lcdDrawText(176, 100, "PM2.5 / PM10", COL_MUTED, COL_CARD, 1, 14);
    lcdDrawText(176, 118, "2.5: -- ug/m3", COL_MUTED, COL_CARD, 1, 15);
    lcdDrawText(176, 134, " 10: -- ug/m3", COL_MUTED, COL_CARD, 1, 15);

    // Card 3: Trend / Diagnostics (x=8..311, y=159..219, h=61)
    lcdFillRect(8, 159, 304, 61, COL_CARD);
    lcdDrawRect(8, 159, 304, 61, COL_BORDER);

    s_forceRedraw = true;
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

    // Top bar clock / LOCAL indicator + unified status icons
    if (pcOnline) {
        char tbuf[12];
        snprintf(tbuf, sizeof(tbuf), "%02u:%02u:%02u", (unsigned)hour, (unsigned)minute, (unsigned)second);
        lcdDrawText(152, 8, tbuf, COLOR_CYAN, COL_HEADER, 1, 8);
    } else if (s_forceRedraw || s_lastOnline) {
        lcdDrawText(152, 8, "LOCAL   ", COL_MINT, COL_HEADER, 1, 8);
    }
    s_lastOnline = pcOnline;
    statusIconsDraw(false);

    if (s_forceRedraw) {
        lcdDrawText(8, 8, s.demoMode ? "AIR DEMO   " : "AIR QUALITY", s.demoMode ? COL_AMBER : COLOR_WHITE, COL_HEADER, 1, 14);
    }

    uint32_t ageSec = s.co2.everValid ? ((uint32_t)(nowMs - s.co2.lastValidMs) / 1000UL) : 0UL;
    uint8_t pmWarmSec = core.pmWarmupRemainSec(nowMs);
    uint32_t sig = calcSnapshotSig(core, s_diagMode ? ageSec : 0UL, pmWarmSec);

    if (!s_forceRedraw && sig == s_lastSig) {
        return;
    }
    s_lastSig = sig;

    // 1. Main Temp / Humidity card (top)
    bool trhOk = (s.trH.state == env_core::ENV_OK);
    char tStr[10];
    char hStr[10];
    if (trhOk) {
        formatSignedTenth(s.tempX10, tStr, sizeof(tStr));
        snprintf(hStr, sizeof(hStr), "%u.%1u", (unsigned)(s.humiX10 / 10), (unsigned)(s.humiX10 % 10));
    } else {
        snprintf(tStr, sizeof(tStr), "--.-");
        snprintf(hStr, sizeof(hStr), "--.-");
    }
    lcdFillRect(16, 51, 140, 28, COL_CARD);
    uint16_t tCol = trhOk ? COLOR_WHITE : COL_MUTED;
    uint16_t tLen = (uint16_t)strlen(tStr);
    lcdDrawText(20, 54, tStr, tCol, COL_CARD, 3, tLen);
    uint16_t degX = (uint16_t)(20 + tLen * 18 + 3);
    uint16_t degCol = trhOk ? COL_AMBER : COL_MUTED;
    lcdDrawRect(degX, 55, 5, 5, degCol);
    lcdDrawChar((uint16_t)(degX + 8), 54, 'C', degCol, COL_CARD, 3);

    lcdFillRect(170, 51, 136, 28, COL_CARD);
    uint16_t hLen = (uint16_t)strlen(hStr);
    lcdDrawText(174, 54, hStr, tCol, COL_CARD, 3, hLen);
    lcdDrawChar((uint16_t)(174 + hLen * 18), 54, '%', trhOk ? COL_SKY : COL_MUTED, COL_CARD, 3);

    // 2. CO2 card (mid-left, w=150, h=61)
    bool co2Ok = (s.co2.state == env_core::ENV_OK);
    uint16_t cCol = co2Color(s.co2Ppm, co2Ok);

    char co2Buf[8];
    if (co2Ok) {
        snprintf(co2Buf, sizeof(co2Buf), "%u", (unsigned)s.co2Ppm);
    } else {
        snprintf(co2Buf, sizeof(co2Buf), "----");
    }
    lcdFillRect(18, 117, 136, 25, COL_CARD);
    uint16_t cLen = (uint16_t)strlen(co2Buf);
    lcdDrawText(22, 119, co2Buf, cCol, COL_CARD, 3, cLen);
    uint16_t ppmX = (uint16_t)(22 + cLen * 18 + ((cLen >= 5) ? 3 : 5));
    lcdDrawText(ppmX, 126, "ppm", co2Ok ? COL_SOFT : COL_MUTED, COL_CARD, 2, 3);

    // 2R. PM2.5 / PM10 card (mid-right, x=162..311, y=94..154, w=150, h=61)
    bool pmOk = (s.pm.state == env_core::ENV_OK);
    uint16_t p25Col = pm25Color(s.pm25Ug, s.pm.state);
    uint16_t p10Col = pm10Color(s.pm10Ug, s.pm.state);
    uint16_t pBarCol = COL_MUTED;
    if (pmOk) {
        uint8_t g25 = pm25GbGrade(s.pm25Ug);
        uint8_t g10 = pm10GbGrade(s.pm10Ug);
        pBarCol = gbGradeColor((g25 >= g10) ? g25 : g10);
    }

    lcdFillRect(168, 98, 141, 53, COL_CARD);
    lcdDrawText(172, 100, "PM2.5/10", COL_MUTED, COL_CARD, 1, 8);

    char pmBadge[10];
    if (pmOk) {
        pmBadge[0] = '\0';
    } else if (s.pm.state == env_core::ENV_WARMUP) {
        snprintf(pmBadge, sizeof(pmBadge), "WARM %2us", (unsigned)pmWarmSec);
    } else if (s.pm.state == env_core::ENV_SLEEPING) {
        snprintf(pmBadge, sizeof(pmBadge), "SLEEP");
    } else {
        snprintf(pmBadge, sizeof(pmBadge), "%s", env_core::stateLabel(s.pm.state));
    }
    uint16_t bLen = (uint16_t)strlen(pmBadge);
    if (bLen > 0) {
        lcdDrawText((uint16_t)(308 - bLen * 6), 100, pmBadge, COL_MUTED, COL_CARD, 1, bLen);
    }

    char pm25Buf[8];
    char pm10Buf[8];
    if (pmOk) {
        snprintf(pm25Buf, sizeof(pm25Buf), "%u", (unsigned)s.pm25Ug);
        snprintf(pm10Buf, sizeof(pm10Buf), "%u", (unsigned)s.pm10Ug);
    } else {
        snprintf(pm25Buf, sizeof(pm25Buf), "---");
        snprintf(pm10Buf, sizeof(pm10Buf), "---");
    }
    lcdDrawText(172, 117, "2.5", COL_MUTED, COL_CARD, 1, 3);
    lcdDrawText(196, 113, pm25Buf, p25Col, COL_CARD, 2, (uint16_t)strlen(pm25Buf));
    lcdDrawText(252, 117, "ug/m3", COL_MUTED, COL_CARD, 1, 5);

    lcdDrawText(172, 136, " 10", COL_MUTED, COL_CARD, 1, 3);
    lcdDrawText(196, 132, pm10Buf, p10Col, COL_CARD, 2, (uint16_t)strlen(pm10Buf));
    lcdDrawText(252, 136, "ug/m3", COL_MUTED, COL_CARD, 1, 5);

    // Highlight active card with bold gray border
    drawCardBorder(8, 29, 304, 61, !s_diagMode && s_trendCh == TREND_TRH);
    drawCardBorder(8, 94, 150, 61, !s_diagMode && s_trendCh == TREND_CO2);
    lcdFillRect(8, 95, 4, 59, cCol);
    drawCardBorder(162, 94, 150, 61, !s_diagMode && s_trendCh == TREND_PM);
    lcdFillRect(162, 95, 4, 59, pBarCol);

    // 3. Bottom Trend / Diagnostics card
    if (s_diagMode) {
        drawDiagCard(s, ageSec, pmWarmSec);
    } else {
        drawTrendCard(core, pmWarmSec);
    }

    s_forceRedraw = false;
}
