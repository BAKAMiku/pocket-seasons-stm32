/**
 * 正点原子 MiniSTM32 (320x240 ILI9341) — 页面 4：桌面四季 · 复古翻页时钟 + 实时天气
 *
 * 布局设计：
 *   [0..24]    顶栏：POCKET SEASONS | 四季主题徽章 [SPRING/SUMMER/AUTUMN/WINTER] | LIVE/WAIT
 *   [28..220]  左区 (x=8..194, w=187)  : 日期星期 + 拟物双机械翻页牌 (HH : MM) + 秒数进度条 + 季节标语
 *              右区 (x=201..311, w=111): 城市名 + 像素动态天气画布 + 超大温度 + 天气简述 + H/L/湿度/风速
 *   [224..239] 底部共享 STM32 MCU 资源监控条
 *
 * 触屏交互：点击页面 4 任意位置可循环切换四季氛围主题色（春/夏/秋/冬）。
 */

#include "ui_clock_weather.h"
#include "lcd_driver.h"

#include <stdio.h>
#include <string.h>

// ===================== 基础调色板 =====================
constexpr uint16_t COL_BG        = 0x0863;
constexpr uint16_t COL_HEADER    = 0x10C5;
constexpr uint16_t COL_CARD      = 0x10E6;
constexpr uint16_t COL_BORDER    = 0x29A9;
constexpr uint16_t COL_TRACK     = 0x1927;
constexpr uint16_t COL_MUTED     = 0x8C71;
constexpr uint16_t COL_AMBER     = 0xFD20;
constexpr uint16_t COL_FLIP_TOP  = 0x2147; // 翻页牌上半（微亮炭灰）
constexpr uint16_t COL_FLIP_BOT  = 0x18E5; // 翻页牌下半（深炭灰）
constexpr uint16_t COL_FLIP_SEAM = 0x0841; // 机械折痕黑缝
constexpr uint16_t COL_HINGE     = 0x6B6D; // 金属合页灰
constexpr uint16_t COL_SUN       = 0xFFE0;
constexpr uint16_t COL_SUN_GLOW  = 0xFD20;
constexpr uint16_t COL_CLOUD     = 0xCE79;
constexpr uint16_t COL_CLOUD_DK  = 0x7BEF;
constexpr uint16_t COL_RAIN      = 0x3DFF;
constexpr uint16_t COL_SNOW      = 0xFFFF;

struct SeasonTheme {
    const char* tag;
    const char* motto;
    uint16_t    accent;
    uint16_t    digitCol;
};

static const SeasonTheme SEASONS[4] = {
    { "SPRING", "SPRING BLOOM",  0xF475, 0xFFE0 }, // 樱粉 + 暖白金
    { "SUMMER", "SUMMER BREEZE", 0x07FF, 0xFFFF }, // 赛博青 + 纯白
    { "AUTUMN", "AUTUMN MAPLE",  0xFD20, 0xFF72 }, // 枫叶橙 + 暖米金
    { "WINTER", "WINTER FROST",  0x5E5F, 0xE7FF }, // 冰川蓝 + 霜白
};

static const char* WEEK_NAMES[7] = { "MON", "TUE", "WED", "THU", "FRI", "SAT", "SUN" };

static uint8_t  s_seasonIdx      = 3; // 默认冬季，收到月份后自动初始化一次
static bool     s_seasonAutoSet  = false;
static uint8_t  s_lastBadgeMode  = 255; // 0=WAIT, 1=RTC, 2=LIVE
static uint8_t  s_lastHour       = 255;
static uint8_t  s_lastMin        = 255;
static uint8_t  s_lastSec        = 255;
static uint16_t s_lastDateHash   = 0xFFFF;
static uint32_t s_lastWeatherSig = 0xFFFFFFFFUL;
static uint32_t s_lastAnimMs     = 0;
static uint8_t  s_animFrame      = 0;

static void drawStatusBadgeMode(uint8_t mode) {
    if (mode == 2) {
        lcdFillRect(248, 5, 64, 14, 0x0320);
        lcdDrawRect(248, 5, 64, 14, COLOR_GREEN);
        lcdDrawText(256, 8, "* LIVE", COLOR_GREEN, 0x0320, 1, 7);
    } else if (mode == 1) {
        lcdFillRect(248, 5, 64, 14, 0x0214);
        lcdDrawRect(248, 5, 64, 14, COLOR_CYAN);
        lcdDrawText(256, 8, "* RTC ", COLOR_CYAN, 0x0214, 1, 7);
    } else {
        lcdFillRect(248, 5, 64, 14, 0x4100);
        lcdDrawRect(248, 5, 64, 14, COL_AMBER);
        lcdDrawText(256, 8, "* WAIT", COL_AMBER, 0x4100, 1, 7);
    }
    s_lastBadgeMode = mode;
}

// 粗体矢量感 7 段大数字（宽 28px，高 60px，笔画 6px），专为复古翻页牌设计
static void drawBigDigit(uint16_t x, uint16_t y, uint8_t digit, uint16_t col) {
    // bit0=A(top), bit1=B(top-right), bit2=C(bot-right), bit3=D(bot),
    // bit4=E(bot-left), bit5=F(top-left), bit6=G(mid)
    static const uint8_t SEG_MAP[10] = {
        0x3F, // 0
        0x06, // 1
        0x5B, // 2
        0x4F, // 3
        0x66, // 4
        0x6D, // 5
        0x7D, // 6
        0x07, // 7
        0x7F, // 8
        0x6F  // 9
    };
    uint8_t mask = (digit <= 9) ? SEG_MAP[digit] : 0x40;
    constexpr uint16_t W = 28;
    constexpr uint16_t H = 60;
    constexpr uint16_t T = 6;
    constexpr uint16_t HALF = H / 2;

    if (mask & 0x01) lcdFillRect(x + 2,     y,            W - 4, T, col);          // A
    if (mask & 0x02) lcdFillRect(x + W - T, y + 2,        T, HALF - 3, col);       // B
    if (mask & 0x04) lcdFillRect(x + W - T, y + HALF + 1, T, HALF - 3, col);       // C
    if (mask & 0x08) lcdFillRect(x + 2,     y + H - T,    W - 4, T, col);          // D
    if (mask & 0x10) lcdFillRect(x,         y + HALF + 1, T, HALF - 3, col);       // E
    if (mask & 0x20) lcdFillRect(x,         y + 2,        T, HALF - 3, col);       // F
    if (mask & 0x40) lcdFillRect(x + 2,     y + HALF - 3, W - 4, T, col);          // G
}

// 绘制单张机械翻页牌（x, y, w=82, h=96）显示两位数 00..59
static void drawFlipCard(uint16_t x, uint16_t y, uint8_t value, uint16_t digitCol, uint16_t accentCol) {
    constexpr uint16_t CW = 82;
    constexpr uint16_t CH = 96;
    constexpr uint16_t MID = CH / 2;

    // 上半牌面 + 下半牌面
    lcdFillRect(x + 1, y + 1,       CW - 2, MID - 1, COL_FLIP_TOP);
    lcdFillRect(x + 1, y + MID + 1, CW - 2, MID - 2, COL_FLIP_BOT);
    lcdDrawRect(x, y, CW, CH, COL_BORDER);
    lcdDrawHLine(x + 2, y + 1, CW - 4, accentCol); // 顶部季节微光边

    // 绘制两位大数字
    uint8_t d1 = (value / 10) % 10;
    uint8_t d2 = value % 10;
    drawBigDigit(x + 9,  y + 18, d1, digitCol);
    drawBigDigit(x + 45, y + 18, d2, digitCol);

    // 机械翻页中央折痕缝 + 左右金属合页铆钉（叠加在数字上，增强真实机械感）
    lcdFillRect(x + 1, y + MID - 1, CW - 2, 2, COL_FLIP_SEAM);
    lcdFillRect(x + 1,      y + MID - 5, 3, 10, COL_HINGE);
    lcdFillRect(x + CW - 4, y + MID - 5, 3, 10, COL_HINGE);
}

static void drawColon(bool on, uint16_t col) {
    uint16_t c = on ? col : COL_TRACK;
    lcdFillRect(99, 90,  4, 6, c);
    lcdFillRect(99, 116, 4, 6, c);
}

// 绘制像素风动态天气图标（画布 x=211, y=49, w=90, h=54）
static void drawWeatherIconAnim(uint8_t code, uint8_t frame) {
    constexpr uint16_t IX = 211;
    constexpr uint16_t IY = 49;
    constexpr uint16_t IW = 90;
    constexpr uint16_t IH = 54;

    lcdFillRect(IX, IY, IW, IH, COL_TRACK);
    lcdDrawRect(IX, IY, IW, IH, COL_BORDER);

    int16_t cx = IX + 45;
    int16_t cy = IY + 26;
    uint8_t p = frame % 4;

    auto drawSun = [&](int16_t sx, int16_t sy, bool big) {
        int16_t r = big ? 11 : 8;
        lcdFillRect(sx - r + 2, sy - r,     2 * r - 4, 2 * r,     COL_SUN);
        lcdFillRect(sx - r,     sy - r + 2, 2 * r,     2 * r - 4, COL_SUN);
        int16_t ray = r + 3 + (p % 2);
        // 十字主光芒
        lcdFillRect(sx - 1, sy - ray - 3, 3, 4, COL_SUN_GLOW);
        lcdFillRect(sx - 1, sy + ray,     3, 4, COL_SUN_GLOW);
        lcdFillRect(sx - ray - 3, sy - 1, 4, 3, COL_SUN_GLOW);
        lcdFillRect(sx + ray,     sy - 1, 4, 3, COL_SUN_GLOW);
        // 对角光芒交替闪烁
        if (p % 2 == 0) {
            lcdFillRect(sx - ray + 1, sy - ray + 1, 3, 3, COL_SUN_GLOW);
            lcdFillRect(sx + ray - 3, sy - ray + 1, 3, 3, COL_SUN_GLOW);
            lcdFillRect(sx - ray + 1, sy + ray - 3, 3, 3, COL_SUN_GLOW);
            lcdFillRect(sx + ray - 3, sy + ray - 3, 3, 3, COL_SUN_GLOW);
        }
    };

    auto drawCloud = [&](int16_t clx, int16_t cly, uint16_t col) {
        lcdFillRect(clx - 18, cly,      36, 12, col);
        lcdFillRect(clx - 14, cly - 6,  14, 8,  col);
        lcdFillRect(clx - 2,  cly - 10, 16, 12, col);
        lcdFillRect(clx + 8,  cly - 4,  10, 6,  col);
    };

    if (code == 0) {
        // 晴天：大太阳脉动
        drawSun(cx, cy, true);
    } else if (code == 1) {
        // 多云间晴：太阳 + 飘动白云
        int8_t dx = (p == 1 || p == 2) ? 2 : 0;
        drawSun(cx - 10, cy - 6, false);
        drawCloud(cx + 4 + dx, cy + 4, COL_CLOUD);
    } else if (code == 2) {
        // 阴天：双层云飘动
        int8_t dx = (p == 1 || p == 2) ? 2 : -1;
        drawCloud(cx - 6 - dx, cy - 2, COL_CLOUD_DK);
        drawCloud(cx + 6 + dx, cy + 6, COL_CLOUD);
    } else if (code == 3) {
        // 雨天：暗云 + 动态斜落雨滴
        drawCloud(cx, cy - 6, COL_CLOUD_DK);
        for (uint8_t i = 0; i < 4; i++) {
            int16_t rx = cx - 16 + i * 11;
            int16_t ry = IY + 34 + ((p * 4 + i * 3) % 13);
            lcdFillRect(rx, ry, 2, 5, COL_RAIN);
        }
    } else if (code == 4) {
        // 雷暴：暗云 + 间歇闪电
        drawCloud(cx, cy - 7, COL_CLOUD_DK);
        if (p == 0 || p == 2) {
            lcdFillRect(cx - 2, cy + 6,  6, 4, COL_SUN);
            lcdFillRect(cx - 5, cy + 10, 6, 4, COL_SUN);
            lcdFillRect(cx - 2, cy + 14, 5, 5, COL_SUN_GLOW);
        } else {
            lcdFillRect(cx - 12, cy + 10, 2, 5, COL_RAIN);
            lcdFillRect(cx + 10, cy + 12, 2, 5, COL_RAIN);
        }
    } else if (code == 5) {
        // 降雪：云 + 飘落雪花
        drawCloud(cx, cy - 7, COL_CLOUD);
        for (uint8_t i = 0; i < 4; i++) {
            int16_t sx = cx - 16 + i * 11 + ((p % 2) ? 1 : -1);
            int16_t sy = IY + 34 + ((p * 3 + i * 4) % 14);
            lcdFillRect(sx, sy, 3, 3, COL_SNOW);
        }
    } else {
        // 雾霾：流动柔光雾带
        int8_t dx = (p % 2) ? 4 : -4;
        lcdFillRect(IX + 14 + dx, IY + 14, 54, 4, COL_CLOUD_DK);
        lcdFillRect(IX + 20 - dx, IY + 25, 54, 4, COL_CLOUD);
        lcdFillRect(IX + 12 + dx, IY + 36, 58, 4, COL_CLOUD_DK);
    }
}

void clockWeatherInit() {
    s_seasonIdx = 3;
    s_seasonAutoSet = false;
    s_lastBadgeMode = 255;
    s_lastHour = 255;
    s_lastMin = 255;
    s_lastSec = 255;
    s_lastDateHash = 0xFFFF;
    s_lastWeatherSig = 0xFFFFFFFFUL;
    s_lastAnimMs = 0;
    s_animFrame = 0;
}

void clockWeatherCycleSeason() {
    s_seasonIdx = (uint8_t)((s_seasonIdx + 1) % 4);
    s_seasonAutoSet = true;
    // 强制下次刷新重绘全部元素
    s_lastHour = 255;
    s_lastMin = 255;
    s_lastSec = 255;
    s_lastDateHash = 0xFFFF;
    s_lastWeatherSig = 0xFFFFFFFFUL;
}

// 在右区卡片居中绘制超大温度数字 + 间隔 + °C（带空心度数圆环）
static void drawBigTempC(bool valid, int8_t tempC, uint16_t numCol, uint16_t accentCol) {
    // 清空右卡温度区 (x=205..308, y=108..134)
    lcdFillRect(205, 108, 103, 26, COL_CARD);

    char numBuf[8];
    if (valid) {
        snprintf(numBuf, sizeof(numBuf), "%d", (int)tempC);
    } else {
        snprintf(numBuf, sizeof(numBuf), "--");
    }

    uint16_t len    = (uint16_t)strlen(numBuf);
    uint16_t numW   = (uint16_t)(len * 18); // scale=3 每字符 6*3=18px（末列含 3px 留白）
    constexpr uint16_t GAP_PX = 4;          // 数字与 °C 之间的额外清晰间隔
    constexpr uint16_t DEG_W  = 5;          // 5x5 空心度数圆环
    constexpr uint16_t UNIT_W = DEG_W + 2 + 15; // ° + 2px + 'C'(scale=3 宽15px)
    uint16_t totalW = (uint16_t)(numW + GAP_PX + UNIT_W);

    uint16_t startX = (totalW < 102) ? (uint16_t)(205 + (103 - totalW) / 2) : 206;
    lcdDrawText(startX, 110, numBuf, numCol, COL_CARD, 3, len);

    uint16_t degX = (uint16_t)(startX + numW + GAP_PX);
    lcdDrawRect(degX, 111, DEG_W, DEG_W, accentCol);
    lcdDrawChar((uint16_t)(degX + DEG_W + 2), 110, 'C', numCol, COL_CARD, 3);
}

// 在右区明细行绘制 "文本 + 间隔 + °C"（scale=1，3x3 空心度数符号）
static void drawTempLineWithDeg(uint16_t x, uint16_t y, const char* text, uint16_t textCol, uint16_t degCol) {
    lcdFillRect(205, y, 103, 9, COL_CARD);
    uint16_t len = (uint16_t)strlen(text);
    lcdDrawText(x, y, text, textCol, COL_CARD, 1, len);
    uint16_t degX = (uint16_t)(x + len * 6 + 3); // 数字与 °C 间保留清晰间隔
    if (degX + 10 <= 309) {
        lcdDrawRect(degX, y, 3, 3, degCol);
        lcdDrawChar((uint16_t)(degX + 4), y, 'C', textCol, COL_CARD, 1);
    }
}

void clockWeatherDrawStatic(bool online) {
    const SeasonTheme& th = SEASONS[s_seasonIdx];

    lcdFillRect(0, 0, LCD_W, LCD_H, COL_BG);
    lcdFillRect(0, 0, LCD_W, 24, COL_HEADER);
    lcdDrawHLine(0, 24, LCD_W, th.accent);
    lcdDrawText(8, 8, "POCKET SEASONS", COLOR_WHITE, COL_HEADER, 1, 14);
    lcdDrawText(152, 8, th.tag, th.accent, COL_HEADER, 1, 8);
    drawStatusBadgeMode(online ? 2 : 0);

    // 左区卡片：复古翻页时钟 (x=8, y=28, w=187, h=192)
    lcdFillRect(8, 28, 187, 192, COL_CARD);
    lcdDrawRect(8, 28, 187, 192, COL_BORDER);
    lcdFillRect(8, 28, 3, 18, th.accent);
    lcdDrawText(22, 37, "----/--/--  ---", COL_MUTED, COL_CARD, 1, 18);

    drawFlipCard(14, 58, 0, th.digitCol, th.accent);
    drawColon(true, th.accent);
    drawFlipCard(107, 58, 0, th.digitCol, th.accent);

    // 底部季节标语与提示（已移除秒进度条，整体更舒展简洁）
    lcdDrawHLine(16, 170, 170, COL_TRACK);
    lcdDrawText(16, 180, th.motto, th.accent, COL_CARD, 1, 16);
    lcdDrawText(16, 198, "TAP: SWITCH SEASON", COL_MUTED, COL_CARD, 1, 20);

    // 右区卡片：实时天气 (x=201, y=28, w=111, h=192)
    lcdFillRect(201, 28, 111, 192, COL_CARD);
    lcdDrawRect(201, 28, 111, 192, COL_BORDER);
    lcdFillRect(201, 28, 3, 18, th.accent);
    lcdDrawText(210, 35, "Loading...", COLOR_WHITE, COL_CARD, 1, 15);

    drawWeatherIconAnim(0, 0);

    drawBigTempC(false, 0, COLOR_WHITE, th.accent);
    lcdDrawText(210, 140, "Waiting...", COL_MUTED, COL_CARD, 1, 15);
    lcdDrawHLine(209, 154, 94, COL_TRACK);

    drawTempLineWithDeg(209, 161, "H/L: --/--", COL_MUTED, COL_MUTED);
    lcdDrawText(209, 177, "HUM: --%",    COL_MUTED, COL_CARD, 1, 15);
    lcdDrawText(209, 193, "WND: --kmh",  COL_MUTED, COL_CARD, 1, 15);
    drawTempLineWithDeg(209, 207, "FL : --",    COL_MUTED, COL_MUTED);

    s_lastHour = 255;
    s_lastMin = 255;
    s_lastSec = 255;
    s_lastDateHash = 0xFFFF;
    s_lastWeatherSig = 0xFFFFFFFFUL;
}

void clockWeatherUpdate(const WeatherInfo& w, bool online, uint8_t hour, uint8_t minute, uint8_t second, uint32_t nowMs,
                        bool rtcValid, uint16_t rtcYear, uint8_t rtcMonth, uint8_t rtcDay, uint8_t rtcWeekday) {
    uint8_t curMonth = (w.dateValid && w.month >= 1 && w.month <= 12) ? w.month
                     : ((rtcValid && rtcMonth >= 1 && rtcMonth <= 12) ? rtcMonth : 0);
    // 首次收到有效月份时，自动匹配当前季节（3-5春, 6-8夏, 9-11秋, 12-2冬）
    if (!s_seasonAutoSet && curMonth >= 1 && curMonth <= 12) {
        if (curMonth >= 3 && curMonth <= 5) s_seasonIdx = 0;
        else if (curMonth >= 6 && curMonth <= 8) s_seasonIdx = 1;
        else if (curMonth >= 9 && curMonth <= 11) s_seasonIdx = 2;
        else s_seasonIdx = 3;
        s_seasonAutoSet = true;
        clockWeatherDrawStatic(online);
    }

    const SeasonTheme& th = SEASONS[s_seasonIdx];
    char buf[32];

    uint8_t badgeMode = online ? 2 : (rtcValid ? 1 : 0);
    if (badgeMode != s_lastBadgeMode) {
        drawStatusBadgeMode(badgeMode);
    }

    // 1. 翻页时钟刷新（仅在小时/分钟/秒实际变化时局部重绘，零闪烁）
    if (hour != s_lastHour) {
        s_lastHour = hour;
        drawFlipCard(14, 58, hour, th.digitCol, th.accent);
    }
    if (minute != s_lastMin) {
        s_lastMin = minute;
        drawFlipCard(107, 58, minute, th.digitCol, th.accent);
    }
    if (second != s_lastSec) {
        s_lastSec = second;
        drawColon((second % 2) == 0, th.accent);
    }

    // 2. 日期与星期（优先在线日期，离线时使用板载 RTC 日期）
    bool useOnlineDate = (w.dateValid && w.year >= 2020);
    bool useRtcDate    = (!useOnlineDate && rtcValid && rtcYear >= 2020);
    if (useOnlineDate || useRtcDate) {
        uint16_t dy = useOnlineDate ? w.year    : rtcYear;
        uint8_t  dm = useOnlineDate ? w.month   : rtcMonth;
        uint8_t  dd = useOnlineDate ? w.day     : rtcDay;
        uint8_t  dw = useOnlineDate ? w.weekday : rtcWeekday;
        uint16_t dh = (uint16_t)((dy & 0x3F) << 10) | ((uint16_t)dm << 5) | dd;
        if (dh != s_lastDateHash) {
            s_lastDateHash = dh;
            const char* wk = WEEK_NAMES[dw % 7];
            snprintf(buf, sizeof(buf), "%04u-%02u-%02u  %s", (unsigned)dy, (unsigned)dm, (unsigned)dd, wk);
            lcdDrawText(22, 37, buf, COLOR_WHITE, COL_CARD, 1, 18);
        }
    }

    // 3. 天气文字数据（FNV-1a 全字段签名，覆盖 valid/code/temp/feels/min/max/hum/wind/city/cond）
    uint32_t wsig = 2166136261UL;
    auto mixByte = [&](uint8_t b) { wsig ^= b; wsig *= 16777619UL; };
    mixByte(w.valid ? 1u : 0u);
    mixByte(w.weatherCode);
    mixByte((uint8_t)w.tempC);
    mixByte((uint8_t)w.feelsC);
    mixByte((uint8_t)w.tempMinC);
    mixByte((uint8_t)w.tempMaxC);
    mixByte(w.humidity);
    mixByte(w.windKmh);
    for (uint8_t i = 0; i < sizeof(w.city) && w.city[i]; i++) mixByte((uint8_t)w.city[i]);
    mixByte(0xFFu);
    for (uint8_t i = 0; i < sizeof(w.cond) && w.cond[i]; i++) mixByte((uint8_t)w.cond[i]);

    if (wsig != s_lastWeatherSig) {
        s_lastWeatherSig = wsig;
        lcdDrawText(210, 35, w.city[0] ? w.city : "Local", COLOR_WHITE, COL_CARD, 1, 15);

        if (w.valid) {
            drawBigTempC(true, w.tempC, th.digitCol, th.accent);
            lcdDrawText(210, 140, w.cond[0] ? w.cond : "Fair", th.accent, COL_CARD, 1, 15);
            snprintf(buf, sizeof(buf), "H/L: %d/%d", (int)w.tempMaxC, (int)w.tempMinC);
            drawTempLineWithDeg(209, 161, buf, COLOR_WHITE, th.accent);
            snprintf(buf, sizeof(buf), "HUM: %3u%%", (unsigned)w.humidity);
            lcdDrawText(209, 177, buf, COL_MUTED, COL_CARD, 1, 15);
            snprintf(buf, sizeof(buf), "WND: %3ukmh", (unsigned)w.windKmh);
            lcdDrawText(209, 193, buf, COL_MUTED, COL_CARD, 1, 15);
            snprintf(buf, sizeof(buf), "FL : %d", (int)w.feelsC);
            drawTempLineWithDeg(209, 207, buf, COL_MUTED, th.accent);
        } else {
            drawBigTempC(false, 0, COLOR_WHITE, th.accent);
            lcdDrawText(210, 140, w.cond[0] ? w.cond : "Waiting...", COL_MUTED, COL_CARD, 1, 15);
            drawTempLineWithDeg(209, 161, "H/L: --/--", COL_MUTED, COL_MUTED);
            lcdDrawText(209, 177, "HUM: --%", COL_MUTED, COL_CARD, 1, 15);
            lcdDrawText(209, 193, "WND: --kmh", COL_MUTED, COL_CARD, 1, 15);
            drawTempLineWithDeg(209, 207, "FL : --", COL_MUTED, COL_MUTED);
        }
    }

    // 4. 像素天气动画（每 280 ms 刷新一帧，流畅不闪）
    if (nowMs - s_lastAnimMs >= 280UL) {
        s_lastAnimMs = nowMs;
        s_animFrame++;
        drawWeatherIconAnim(w.valid ? w.weatherCode : 0, s_animFrame);
    }
}
