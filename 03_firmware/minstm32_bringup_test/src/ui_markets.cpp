/**
 * 正点原子 MiniSTM32 (320x240 ILI9341) — 页面 5：全球金融行情迷你看板
 *
 * 6 个标的（2 列 × 3 行卡片网格，每卡 149×61 px）：
 *   Row 0: A50    | QQQ
 *   Row 1: DJI    | BTC
 *   Row 2: ETH    | USDCNY
 *
 * 特性：
 *   - 固定采用红涨绿跌配色（不可调整）
 *   - 实时最新价（2x 大字）+ 彩色涨跌幅胶囊 + 10 点连续分时折线图（含水平中线与终点光点）
 *   - PC 端每 5 分钟刷新一次实时行情数据
 */

#include "ui_markets.h"
#include "lcd_driver.h"

#include <stdio.h>
#include <string.h>

constexpr uint16_t COL_BG       = 0x0863;
constexpr uint16_t COL_HEADER   = 0x10C5;
constexpr uint16_t COL_CARD     = 0x10E6;
constexpr uint16_t COL_BORDER   = 0x29A9;
constexpr uint16_t COL_TRACK    = 0x1927;
constexpr uint16_t COL_GRID     = 0x2169; // 折线图虚线中轴色
constexpr uint16_t COL_MUTED    = 0x8C71;
constexpr uint16_t COL_AMBER    = 0xFD20;

// 固定红涨绿跌配色
constexpr uint16_t COL_RISE     = 0xFB2C; // 上涨：珊瑚亮红
constexpr uint16_t COL_RISE_BG  = 0x4842; // 上涨：深红徽章底
constexpr uint16_t COL_FALL     = 0x07EC; // 下跌：翡翠绿
constexpr uint16_t COL_FALL_BG  = 0x0262; // 下跌：深绿徽章底
constexpr uint16_t COL_FLAT     = 0x8C71;
constexpr uint16_t COL_FLAT_BG  = 0x2126;

constexpr uint16_t COL_SKY      = 0x3DFF;
constexpr uint16_t COL_SKY_BG   = 0x0212;
constexpr uint16_t COL_1Y_BG    = 0x4100;

static const char* DEFAULT_SYMS[MARKET_COUNT] = {
    "A50", "QQQ", "DJI", "BTC", "ETH", "USDCNY"
};

static bool        s_lastOnline = false;
static MarketRange s_range      = MARKET_RANGE_DAY;
static MarketRange s_lastRange  = MARKET_RANGE_DAY;
static uint32_t    s_cardSig[MARKET_COUNT] = { 0 };
static bool        s_cardDrawn[MARKET_COUNT] = { false };

static void drawRangeBadge(MarketRange r) {
    if (r == MARKET_RANGE_1Y) {
        lcdFillRect(94, 5, 44, 14, COL_1Y_BG);
        lcdDrawRect(94, 5, 44, 14, COL_AMBER);
        lcdDrawText(100, 8, " 1Y  ", COL_AMBER, COL_1Y_BG, 1, 5);
    } else {
        lcdFillRect(94, 5, 44, 14, COL_SKY_BG);
        lcdDrawRect(94, 5, 44, 14, COL_SKY);
        lcdDrawText(100, 8, " 1D  ", COL_SKY, COL_SKY_BG, 1, 5);
    }
    s_lastRange = r;
}

static uint32_t calcQuoteSig(const MarketQuote& q, bool online) {
    uint32_t h = 2166136261UL;
    auto mix = [&](uint8_t b) { h ^= b; h *= 16777619UL; };
    mix(q.valid ? 1 : 0);
    mix(online ? 1 : 0);
    mix((uint8_t)(q.chgPctX100 & 0xFF));
    mix((uint8_t)((q.chgPctX100 >> 8) & 0xFF));
    for (uint8_t i = 0; i < 10 && q.priceStr[i]; i++) mix((uint8_t)q.priceStr[i]);
    for (uint8_t i = 0; i < SPARK_LEN; i++) mix(q.spark[i]);
    return h;
}

static void drawStatusBadge(bool online) {
    if (online) {
        lcdFillRect(248, 5, 64, 14, 0x0320);
        lcdDrawRect(248, 5, 64, 14, COLOR_GREEN);
        lcdDrawText(256, 8, "* LIVE", COLOR_GREEN, 0x0320, 1, 7);
    } else {
        lcdFillRect(248, 5, 64, 14, 0x4100);
        lcdDrawRect(248, 5, 64, 14, COL_AMBER);
        lcdDrawText(256, 8, "* WAIT", COL_AMBER, 0x4100, 1, 7);
    }
    s_lastOnline = online;
}

static void pickTrendColors(int16_t chgX100, bool valid, uint16_t& fg, uint16_t& bg) {
    if (!valid || chgX100 == 0) {
        fg = COL_FLAT;
        bg = COL_FLAT_BG;
        return;
    }
    if (chgX100 > 0) {
        fg = COL_RISE;
        bg = COL_RISE_BG;
    } else {
        fg = COL_FALL;
        bg = COL_FALL_BG;
    }
}

// Bresenham 2px 粗细平滑折线段，保证在 2.8" 屏上清晰锐利
static void drawThickLine(int16_t x0, int16_t y0, int16_t x1, int16_t y1, uint16_t col) {
    int16_t dx = (x1 > x0) ? (x1 - x0) : (x0 - x1);
    int16_t dy = (y1 > y0) ? (y1 - y0) : (y0 - y1);
    int16_t sx = (x0 < x1) ? 1 : -1;
    int16_t sy = (y0 < y1) ? 1 : -1;
    int16_t err = dx - dy;

    while (true) {
        lcdFillRect((uint16_t)x0, (uint16_t)y0, 1, 2, col);
        if (x0 == x1 && y0 == y1) break;
        int16_t e2 = err * 2;
        if (e2 > -dy) {
            err -= dy;
            x0 += sx;
        }
        if (e2 < dx) {
            err += dx;
            y0 += sy;
        }
    }
}

static void cardOrigin(uint8_t idx, uint16_t& cx, uint16_t& cy) {
    uint8_t col = idx % 2;
    uint8_t row = idx / 2;
    cx = (col == 0) ? 8 : 163;
    cy = (uint16_t)(28 + row * 66); // 28, 94, 160 (h=61, gap=5)
}

static void drawCardFrame(uint8_t idx, const char* sym) {
    uint16_t cx, cy;
    cardOrigin(idx, cx, cy);
    lcdFillRect(cx, cy, 149, 61, COL_CARD);
    lcdDrawRect(cx, cy, 149, 61, COL_BORDER);
    lcdFillRect(cx, cy, 3, 61, COL_FLAT);
    lcdDrawText(cx + 8, cy + 5, sym, COLOR_WHITE, COL_CARD, 1, 6);
    lcdFillRect(cx + 95, cy + 4, 48, 11, COL_FLAT_BG);
    lcdDrawText(cx + 98, cy + 6, "  --% ", COL_MUTED, COL_FLAT_BG, 1, 7);
    lcdDrawText(cx + 8, cy + 19, "Loading", COL_MUTED, COL_CARD, 2, 10);
    lcdFillRect(cx + 8, cy + 41, 134, 16, COL_TRACK);
}

static void drawQuoteCard(uint8_t idx, const MarketQuote& q, bool online) {
    uint16_t cx, cy;
    cardOrigin(idx, cx, cy);

    bool staleOffline = q.valid && !online;
    uint16_t fg = COL_FLAT;
    uint16_t bg = COL_FLAT_BG;
    if (staleOffline) {
        fg = COL_AMBER;
        bg = 0x4100;
    } else {
        pickTrendColors(q.chgPctX100, q.valid, fg, bg);
    }

    // 左侧涨跌指示竖条
    lcdFillRect(cx, cy + 1, 3, 59, fg);

    // 标的名称
    const char* sym = q.symbol[0] ? q.symbol : DEFAULT_SYMS[idx];
    lcdDrawText(cx + 8, cy + 5, sym, staleOffline ? COL_MUTED : COLOR_WHITE, COL_CARD, 1, 6);

    // 右上角涨跌幅胶囊徽章（离线时标记 STALE，避免过期行情冒充实时 LIVE）
    char pctBuf[12];
    if (staleOffline) {
        snprintf(pctBuf, sizeof(pctBuf), " STALE ");
    } else if (q.valid) {
        int32_t absVal = (q.chgPctX100 < 0) ? -(int32_t)q.chgPctX100 : (int32_t)q.chgPctX100;
        char sign = (q.chgPctX100 > 0) ? '+' : ((q.chgPctX100 < 0) ? '-' : ' ');
        if (absVal >= 10000) {
            snprintf(pctBuf, sizeof(pctBuf), "%c%3ld%%", sign, (long)(absVal / 100));
        } else if (absVal >= 1000) {
            snprintf(pctBuf, sizeof(pctBuf), "%c%2ld.%1ld%%", sign, (long)(absVal / 100), (long)((absVal % 100) / 10));
        } else {
            snprintf(pctBuf, sizeof(pctBuf), "%c%1ld.%02ld%%", sign, (long)(absVal / 100), (long)(absVal % 100));
        }
    } else {
        snprintf(pctBuf, sizeof(pctBuf), "  --%% ");
    }
    lcdFillRect(cx + 95, cy + 4, 48, 11, bg);
    lcdDrawText(cx + 98, cy + 6, pctBuf, fg, bg, 1, 7);

    // 中部大字实时价格 (scale=2)
    const char* pstr = (q.valid && q.priceStr[0]) ? q.priceStr : "--";
    uint16_t priceCol = (q.valid && online) ? COLOR_WHITE : COL_MUTED;
    lcdDrawText(cx + 8, cy + 19, pstr, priceCol, COL_CARD, 2, 10);

    // 底部 10 点连续分时折线图 (x=cx+8, y=cy+41, w=134, h=16)
    constexpr int16_t GX = 8;
    constexpr int16_t GY = 41;
    constexpr int16_t GW = 134;
    constexpr int16_t GH = 16;

    // 清空折线图槽并画淡色水平中虚线
    lcdFillRect(cx + GX, cy + GY, GW, GH, COL_TRACK);
    for (int16_t dx = 4; dx < GW - 4; dx += 8) {
        lcdFillRect(cx + GX + dx, cy + GY + GH / 2, 4, 1, COL_GRID);
    }

    if (q.valid) {
        int16_t px[SPARK_LEN];
        int16_t py[SPARK_LEN];
        uint16_t lineCol = staleOffline ? COL_MUTED : fg;
        for (uint8_t i = 0; i < SPARK_LEN; i++) {
            uint8_t v = (q.spark[i] > 100) ? 100 : q.spark[i];
            px[i] = (int16_t)(cx + GX + 4 + (i * (GW - 10)) / (SPARK_LEN - 1));
            // v=100 在顶 (cy+GY+2), v=0 在底 (cy+GY+GH-4)
            py[i] = (int16_t)(cy + GY + GH - 4 - ((uint16_t)v * (GH - 6)) / 100);
        }
        for (uint8_t i = 0; i < SPARK_LEN - 1; i++) {
            drawThickLine(px[i], py[i], px[i + 1], py[i + 1], lineCol);
        }
        // 最新终点微高亮圆点
        lcdFillRect((uint16_t)(px[SPARK_LEN - 1] - 1), (uint16_t)(py[SPARK_LEN - 1] - 1), 3, 3,
                    staleOffline ? COL_MUTED : COLOR_WHITE);
    }
}

void marketsInit() {
    s_lastOnline = false;
    s_range      = MARKET_RANGE_DAY;
    s_lastRange  = MARKET_RANGE_DAY;
    memset(s_cardDrawn, 0, sizeof(s_cardDrawn));
}

void marketsToggleRange() {
    s_range = (s_range == MARKET_RANGE_DAY) ? MARKET_RANGE_1Y : MARKET_RANGE_DAY;
    memset(s_cardDrawn, 0, sizeof(s_cardDrawn));
}

MarketRange marketsGetRange() {
    return s_range;
}

void marketsDrawStatic(bool online) {
    lcdFillRect(0, 0, LCD_W, 224, COL_BG);
    lcdFillRect(0, 0, LCD_W, 24, COL_HEADER);
    lcdDrawHLine(0, 24, LCD_W, (s_range == MARKET_RANGE_1Y) ? COL_AMBER : COL_SKY);
    lcdDrawText(8, 8, "MARKETS", COLOR_WHITE, COL_HEADER, 1, 8);
    drawRangeBadge(s_range);
    lcdDrawText(152, 8, "--:--:--", COL_MUTED, COL_HEADER, 1, 8);
    drawStatusBadge(online);

    for (uint8_t i = 0; i < MARKET_COUNT; i++) {
        drawCardFrame(i, DEFAULT_SYMS[i]);
        s_cardDrawn[i] = false;
    }
}

void marketsUpdate(const MarketBoard& mbDay, const MarketBoard& mb1y, bool online, uint8_t hour, uint8_t minute, uint8_t second) {
    if (online != s_lastOnline) {
        drawStatusBadge(online);
    }
    if (s_range != s_lastRange) {
        lcdDrawHLine(0, 24, LCD_W, (s_range == MARKET_RANGE_1Y) ? COL_AMBER : COL_SKY);
        drawRangeBadge(s_range);
        memset(s_cardDrawn, 0, sizeof(s_cardDrawn));
    }

    char tbuf[12];
    snprintf(tbuf, sizeof(tbuf), "%02u:%02u:%02u", (unsigned)hour, (unsigned)minute, (unsigned)second);
    lcdDrawText(152, 8, tbuf, online ? COLOR_CYAN : COL_MUTED, COL_HEADER, 1, 8);

    const MarketBoard& mb = (s_range == MARKET_RANGE_1Y) ? mb1y : mbDay;
    uint8_t cnt = (mb.count <= MARKET_COUNT) ? mb.count : MARKET_COUNT;
    for (uint8_t i = 0; i < MARKET_COUNT; i++) {
        MarketQuote emptyQ{};
        const MarketQuote& q = (i < cnt) ? mb.items[i] : emptyQ;
        uint32_t sig = calcQuoteSig(q, online) ^ ((uint32_t)s_range * 0x9E3779B9UL);
        if (!s_cardDrawn[i] || sig != s_cardSig[i]) {
            s_cardSig[i] = sig;
            s_cardDrawn[i] = true;
            drawQuoteCard(i, q, online);
        }
    }
}
