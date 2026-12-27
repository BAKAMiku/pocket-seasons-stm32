/**
 * 正点原子 MiniSTM32 (320x240 ILI9341) — 页面 3：赛博鱼缸 (CYBER AQUARIUM v2.3 分带帧缓冲版)
 *
 * 特性：
 *   - 302x32 (19.3KB) 水平分带帧缓冲真图层叠加，动物重叠 100% 零黑块、零残影、零闪烁
 *   - 丰富生态：
 *       * 4 条原尺寸霓虹小鱼 (21x12)
 *       * 2 条 4 倍面积大型赛博鱼 (42x24：赛博锦鲤 + 霓虹蓝吊大鱼)
 *       * 1 只赛博小海龟 (36x20)
 *       * 1 只在缸底左右两边极其缓慢游动的荧光五角海星 (13x13)
 *   - KEY0 支持多次叠加撒食（上限 32 颗），状态徽章简洁显示 [FEEDING!] / [CRUISING]
 */

#include "ui_aquarium.h"
#include "lcd_driver.h"

#include <math.h>
#include <stdio.h>

// ===================== 调色板与区域定义 =====================
constexpr uint16_t COL_BG         = 0x0863;
constexpr uint16_t COL_HEADER     = 0x10C5;
constexpr uint16_t COL_BORDER     = 0x29A9;
constexpr uint16_t COL_MUTED      = 0x8C71;
constexpr uint16_t COL_AMBER      = 0xFD20;
constexpr uint16_t COL_WATER      = 0x00A4; // 深海赛博蓝黑
constexpr uint16_t COL_SURFACE    = 0x04D3; // 水面霓虹青蓝
constexpr uint16_t COL_SAND       = 0x1107; // 缸底深色砂床
constexpr uint16_t COL_WEED       = 0x0528; // 赛博荧光海草
constexpr uint16_t COL_WEED_HI    = 0x07EC; // 海草高光
constexpr uint16_t COL_BUBBLE     = 0x5FFF; // 气泡浅青
constexpr uint16_t COL_FOOD       = 0xFFE0; // 鱼粮明黄
constexpr uint16_t COL_FOOD_ALT   = 0xFD20; // 鱼粮暖橙
constexpr uint16_t COL_CORAL      = 0xFB2C; // 海星珊瑚粉
constexpr uint16_t COL_ROYALBLUE  = 0x23BF; // 蓝吊电光蓝
constexpr uint16_t COL_TURT_SKIN  = 0x07EC; // 乌龟亮绿皮肤
constexpr uint16_t COL_TURT_SHELL = 0x0444; // 龟壳深翡翠绿
constexpr uint16_t COL_TURT_HI    = 0x26C8; // 龟壳六角亮纹

constexpr int16_t TANK_X0  = 8;
constexpr int16_t TANK_Y0  = 30;
constexpr int16_t TANK_W   = 304;
constexpr int16_t TANK_H   = 192;

constexpr int16_t VIEW_X   = 9;
constexpr int16_t VIEW_Y   = 46;
constexpr int16_t VIEW_W   = 302;
constexpr int16_t VIEW_H   = 158; // y=46..203
constexpr int16_t STRIP_H  = 32;  // 19,328 Bytes SRAM

static uint16_t s_stripBuf[VIEW_W * STRIP_H];
static int16_t  s_curStripY0 = 0;
static int16_t  s_curStripH  = 0;

// ===================== 分带内存绘图原语 =====================
static inline void bufFillRect(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t col) {
    if (w <= 0 || h <= 0) return;
    int16_t x0 = x - VIEW_X;
    int16_t x1 = x0 + w;
    if (x0 < 0) x0 = 0;
    if (x1 > VIEW_W) x1 = VIEW_W;
    if (x0 >= x1) return;

    int16_t y0 = y - s_curStripY0;
    int16_t y1 = y0 + h;
    if (y0 < 0) y0 = 0;
    if (y1 > s_curStripH) y1 = s_curStripH;
    if (y0 >= y1) return;

    for (int16_t row = y0; row < y1; row++) {
        uint16_t* dst = &s_stripBuf[row * VIEW_W + x0];
        int16_t cnt = x1 - x0;
        while (cnt--) *dst++ = col;
    }
}

static void bufClearWater(int16_t rows) {
    uint32_t pair = ((uint32_t)COL_WATER << 16) | (uint32_t)COL_WATER;
    uint32_t* p32 = reinterpret_cast<uint32_t*>(s_stripBuf);
    uint32_t count32 = ((uint32_t)VIEW_W * (uint32_t)rows) >> 1;
    while (count32--) *p32++ = pair;
}

// ===================== 实体数据结构 =====================
constexpr uint8_t NUM_FISH    = 6;  // 4 条小鱼 + 2 条 4 倍面积大鱼
constexpr uint8_t NUM_BUBBLES = 6;
constexpr uint8_t MAX_FOOD    = 32; // 支持多次按 KEY0 叠加撒食
constexpr uint8_t FEED_BATCH  = 7;

enum FishSpecies : uint8_t {
    SPECIES_SMALL    = 0, // 原尺寸小鱼 (21x12)
    SPECIES_BIG_KOI  = 1, // 4倍面积赛博锦鲤 (42x24)
    SPECIES_BIG_TANG = 2, // 4倍面积霓虹蓝吊 (42x24)
};

struct Fish {
    FishSpecies species;
    int16_t     w, h;
    float       x, y;
    float       vx, vy;
    float       cruiseVx;
    float       homeY;
    bool        facingRight;
    uint16_t    bodyCol;
    uint16_t    finCol;
    uint16_t    stripeCol;
    uint8_t     phase;
};

struct Turtle {
    float x, y;
    float vx, vy;
    float cruiseVx;
    float homeY;
    bool  facingRight;
};

struct Starfish {
    float x, y;
    float vx;
    float baseY;
};

struct Bubble {
    float x, y;
    float vy;
};

struct FoodPellet {
    float x, y;
    bool  active;
};

static Fish       s_fish[NUM_FISH];
static Turtle     s_turtle;
static Starfish   s_star;
static Bubble     s_bubbles[NUM_BUBBLES];
static FoodPellet s_food[MAX_FOOD];

static bool     s_feeding       = false;
static uint32_t s_feedEndMs     = 0;
static bool     s_lastOnline    = false;
static bool     s_lastFeedBadge = false;
static uint8_t  s_lastSec       = 255;
static uint32_t s_tickCount     = 0;
static uint32_t s_rngState      = 0x3579BDF1UL;

static uint32_t fastRand() {
    s_rngState = s_rngState * 1664525UL + 1013904223UL;
    return s_rngState;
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

static void drawTankStateBadge(bool feeding) {
    if (feeding) {
        lcdDrawText(238, 33, "[FEEDING!]", COL_AMBER, COL_WATER, 1, 10);
    } else {
        lcdDrawText(238, 33, "[CRUISING]", COLOR_CYAN, COL_WATER, 1, 10);
    }
    s_lastFeedBadge = feeding;
}

// ===================== 内存图层精灵绘制 =====================
static void drawSeaweedToBuf(int16_t x, int16_t baseY, int16_t h) {
    for (int16_t dy = 0; dy < h; dy += 4) {
        int16_t sway = ((dy / 4) % 2 == 0) ? 0 : 2;
        bufFillRect(x + sway, baseY - dy - 4, 3, 4, (dy > h / 2) ? COL_WEED_HI : COL_WEED);
    }
}

// 原尺寸小鱼 (21x12)
static void drawSmallFishToBuf(int16_t x, int16_t y, const Fish& f, bool tailUp) {
    if (y + 12 <= s_curStripY0 || y >= s_curStripY0 + s_curStripH) return;
    int8_t t = tailUp ? -1 : 1;
    if (f.facingRight) {
        bufFillRect(x,      y + 3 + t, 2, 6, f.finCol);
        bufFillRect(x + 2,  y + 4 + t, 2, 4, f.finCol);
        bufFillRect(x + 4,  y + 3, 13, 6, f.bodyCol);
        bufFillRect(x + 6,  y + 2,  9, 8, f.bodyCol);
        bufFillRect(x + 17, y + 4,  3, 4, f.bodyCol);
        bufFillRect(x + 8,  y + 1,  4, 1, f.finCol);
        bufFillRect(x + 9,  y + 10, 3, 1, f.finCol);
        bufFillRect(x + 14, y + 4,  2, 2, COLOR_WHITE);
        bufFillRect(x + 15, y + 4,  1, 1, COLOR_BLACK);
    } else {
        bufFillRect(x + 18, y + 3 + t, 2, 6, f.finCol);
        bufFillRect(x + 16, y + 4 + t, 2, 4, f.finCol);
        bufFillRect(x + 3,  y + 3, 13, 6, f.bodyCol);
        bufFillRect(x + 5,  y + 2,  9, 8, f.bodyCol);
        bufFillRect(x,      y + 4,  3, 4, f.bodyCol);
        bufFillRect(x + 8,  y + 1,  4, 1, f.finCol);
        bufFillRect(x + 8,  y + 10, 3, 1, f.finCol);
        bufFillRect(x + 4,  y + 4,  2, 2, COLOR_WHITE);
        bufFillRect(x + 4,  y + 4,  1, 1, COLOR_BLACK);
    }
}

// 4倍面积大型赛博鱼 (42x24)
static void drawBigFishToBuf(int16_t x, int16_t y, const Fish& f, bool tailUp) {
    if (y + 24 <= s_curStripY0 || y >= s_curStripY0 + s_curStripH) return;
    int8_t t = tailUp ? -2 : 2;
    bool koi = (f.species == SPECIES_BIG_KOI);

    if (f.facingRight) {
        bufFillRect(x,      y + 5 + t,  4, 14, f.finCol);
        bufFillRect(x + 4,  y + 7 + t,  4, 10, f.finCol);
        bufFillRect(x,      y + 10 + t, 2,  4, COL_WATER);
        bufFillRect(x + 8,  y + 6, 26, 12, f.bodyCol);
        bufFillRect(x + 12, y + 4, 18, 16, f.bodyCol);
        bufFillRect(x + 34, y + 8,  6,  8, f.bodyCol);
        bufFillRect(x + 39, y + 10, 2,  4, f.bodyCol);
        if (koi) {
            bufFillRect(x + 15, y + 5,  4, 14, f.stripeCol);
            bufFillRect(x + 24, y + 6,  3, 12, f.stripeCol);
            bufFillRect(x + 14, y + 1, 12,  3, f.finCol);
            bufFillRect(x + 16, y + 20, 9,  3, f.finCol);
        } else {
            bufFillRect(x + 12, y + 1, 16,  3, f.finCol);
            bufFillRect(x + 14, y + 20, 12, 3, f.finCol);
            bufFillRect(x + 13, y + 10, 18, 3, f.stripeCol);
        }
        bufFillRect(x + 31, y + 8,  4, 4, COLOR_WHITE);
        bufFillRect(x + 33, y + 9,  2, 2, COLOR_BLACK);
    } else {
        bufFillRect(x + 38, y + 5 + t,  4, 14, f.finCol);
        bufFillRect(x + 34, y + 7 + t,  4, 10, f.finCol);
        bufFillRect(x + 40, y + 10 + t, 2,  4, COL_WATER);
        bufFillRect(x + 8,  y + 6, 26, 12, f.bodyCol);
        bufFillRect(x + 12, y + 4, 18, 16, f.bodyCol);
        bufFillRect(x + 2,  y + 8,  6,  8, f.bodyCol);
        bufFillRect(x + 1,  y + 10, 2,  4, f.bodyCol);
        if (koi) {
            bufFillRect(x + 23, y + 5,  4, 14, f.stripeCol);
            bufFillRect(x + 15, y + 6,  3, 12, f.stripeCol);
            bufFillRect(x + 16, y + 1, 12,  3, f.finCol);
            bufFillRect(x + 17, y + 20, 9,  3, f.finCol);
        } else {
            bufFillRect(x + 14, y + 1, 16,  3, f.finCol);
            bufFillRect(x + 16, y + 20, 12, 3, f.finCol);
            bufFillRect(x + 11, y + 10, 18, 3, f.stripeCol);
        }
        bufFillRect(x + 7,  y + 8,  4, 4, COLOR_WHITE);
        bufFillRect(x + 7,  y + 9,  2, 2, COLOR_BLACK);
    }
}

// 赛博小海龟 (36x20)
static void drawTurtleToBuf(int16_t x, int16_t y, bool right, bool flipDown) {
    if (y + 20 <= s_curStripY0 || y >= s_curStripY0 + s_curStripH) return;
    int8_t fOff = flipDown ? 2 : 0;
    if (right) {
        bufFillRect(x + 1,  y + 11, 4, 2, COL_TURT_SKIN);
        bufFillRect(x + 9,  y + 2, 12, 3, COL_TURT_SHELL);
        bufFillRect(x + 6,  y + 5, 18, 7, COL_TURT_SHELL);
        bufFillRect(x + 5,  y + 12, 20, 2, COL_TURT_HI);
        bufFillRect(x + 10, y + 5,  4, 4, COL_TURT_HI);
        bufFillRect(x + 16, y + 5,  4, 4, COL_TURT_HI);
        bufFillRect(x + 13, y + 9,  4, 2, COL_TURT_HI);
        bufFillRect(x + 25, y + 8,  5, 4, COL_TURT_SKIN);
        bufFillRect(x + 28, y + 5,  7, 6, COL_TURT_SKIN);
        bufFillRect(x + 32, y + 6,  2, 2, COLOR_WHITE);
        bufFillRect(x + 33, y + 6,  1, 1, COLOR_BLACK);
        bufFillRect(x + 7,  y + 14 + (2 - fOff), 5, 3, COL_TURT_SKIN);
        bufFillRect(x + 20, y + 14 + fOff,       6, 3, COL_TURT_SKIN);
        bufFillRect(x + 22, y + 16 + fOff,       4, 2, COL_TURT_SKIN);
    } else {
        bufFillRect(x + 31, y + 11, 4, 2, COL_TURT_SKIN);
        bufFillRect(x + 15, y + 2, 12, 3, COL_TURT_SHELL);
        bufFillRect(x + 12, y + 5, 18, 7, COL_TURT_SHELL);
        bufFillRect(x + 11, y + 12, 20, 2, COL_TURT_HI);
        bufFillRect(x + 16, y + 5,  4, 4, COL_TURT_HI);
        bufFillRect(x + 22, y + 5,  4, 4, COL_TURT_HI);
        bufFillRect(x + 19, y + 9,  4, 2, COL_TURT_HI);
        bufFillRect(x + 6,  y + 8,  5, 4, COL_TURT_SKIN);
        bufFillRect(x + 1,  y + 5,  7, 6, COL_TURT_SKIN);
        bufFillRect(x + 2,  y + 6,  2, 2, COLOR_WHITE);
        bufFillRect(x + 2,  y + 6,  1, 1, COLOR_BLACK);
        bufFillRect(x + 24, y + 14 + (2 - fOff), 5, 3, COL_TURT_SKIN);
        bufFillRect(x + 10, y + 14 + fOff,       6, 3, COL_TURT_SKIN);
        bufFillRect(x + 10, y + 16 + fOff,       4, 2, COL_TURT_SKIN);
    }
}

// 底部缓慢游动的五角荧光海星 (13x13)
static void drawStarfishToBuf(int16_t x, int16_t y, bool altPose) {
    if (y + 13 <= s_curStripY0 || y >= s_curStripY0 + s_curStripH) return;
    bufFillRect(x + 4, y + 4, 5, 5, COL_CORAL);
    bufFillRect(x + 5, y + 5, 3, 3, 0xFFE0);
    bufFillRect(x + 5, y + (altPose ? 0 : 1), 3, 4, COL_CORAL);
    bufFillRect(x + (altPose ? 0 : 1), y + 4, 4, 3, COL_CORAL);
    bufFillRect(x + (altPose ? 9 : 8), y + 4, 4, 3, COL_CORAL);
    bufFillRect(x + 2, y + 8, 3, 4, COL_CORAL);
    bufFillRect(x + 8, y + 8, 3, 4, COL_CORAL);
    bufFillRect(x + 1, y + 10, 2, 2, COL_CORAL);
    bufFillRect(x + 10, y + 10, 2, 2, COL_CORAL);
}

void aquariumInit() {
    const struct {
        FishSpecies sp; int16_t w, h; float x, y, vx; uint16_t body, fin, stripe;
    } PRESETS[NUM_FISH] = {
        // 4 条原尺寸霓虹小鱼
        { SPECIES_SMALL,    21, 12,  52,  68,  0.52f, COLOR_CYAN,    0x3DFF,      COLOR_WHITE },
        { SPECIES_SMALL,    21, 12, 224,  90, -0.46f, 0xFFE0,        COL_AMBER,   COLOR_WHITE },
        { SPECIES_SMALL,    21, 12, 118, 138,  0.56f, 0x07EC,        COLOR_CYAN,  COLOR_WHITE },
        { SPECIES_SMALL,    21, 12, 198, 152, -0.44f, 0xF81F,        COLOR_CYAN,  COLOR_WHITE },
        // 2 条 4 倍面积大型赛博鱼 (42x24)
        { SPECIES_BIG_KOI,  42, 24,  68, 102,  0.38f, COL_AMBER,     0xFFE0,      COLOR_WHITE },
        { SPECIES_BIG_TANG, 42, 24, 178, 126, -0.34f, COL_ROYALBLUE, 0xFFE0,      COLOR_CYAN  },
    };

    for (uint8_t i = 0; i < NUM_FISH; i++) {
        s_fish[i].species     = PRESETS[i].sp;
        s_fish[i].w           = PRESETS[i].w;
        s_fish[i].h           = PRESETS[i].h;
        s_fish[i].x           = PRESETS[i].x;
        s_fish[i].y           = PRESETS[i].y;
        s_fish[i].vx          = PRESETS[i].vx;
        s_fish[i].vy          = 0.0f;
        s_fish[i].cruiseVx    = PRESETS[i].vx;
        s_fish[i].homeY       = PRESETS[i].y;
        s_fish[i].facingRight = (PRESETS[i].vx >= 0.0f);
        s_fish[i].bodyCol     = PRESETS[i].body;
        s_fish[i].finCol      = PRESETS[i].fin;
        s_fish[i].stripeCol   = PRESETS[i].stripe;
        s_fish[i].phase       = i * 19;
    }

    s_turtle.x           = 130.0f;
    s_turtle.y           = 166.0f;
    s_turtle.vx          = 0.25f;
    s_turtle.vy          = 0.0f;
    s_turtle.cruiseVx    = 0.25f;
    s_turtle.homeY       = 166.0f;
    s_turtle.facingRight = true;

    // 1 只在缸底左右两边非常缓慢游动的荧光海星 (0.08 px/帧)
    s_star.x     = 60.0f;
    s_star.y     = 190.0f;
    s_star.vx    = 0.08f;
    s_star.baseY = 190.0f;

    for (uint8_t i = 0; i < NUM_BUBBLES; i++) {
        s_bubbles[i].x  = (float)(32 + i * 48);
        s_bubbles[i].y  = (float)(72 + (i * 21) % 115);
        s_bubbles[i].vy = 0.35f + (i % 3) * 0.14f;
    }

    for (uint8_t i = 0; i < MAX_FOOD; i++) {
        s_food[i].active = false;
    }

    s_feeding = false;
    s_feedEndMs = 0;
    s_lastSec = 255;
    s_tickCount = 0;
}

void aquariumDrawStatic(bool online) {
    lcdFillRect(0, 0, LCD_W, LCD_H, COL_BG);
    lcdFillRect(0, 0, LCD_W, 24, COL_HEADER);
    lcdDrawHLine(0, 24, LCD_W, COLOR_CYAN);
    lcdDrawText(8, 8, "CYBER AQUARIUM", COLOR_WHITE, COL_HEADER, 1, 14);
    lcdDrawText(152, 8, "--:--:--", COL_MUTED, COL_HEADER, 1, 8);
    drawStatusBadge(online);

    lcdFillRect(TANK_X0, TANK_Y0, TANK_W, TANK_H, COL_WATER);
    lcdDrawRect(TANK_X0, TANK_Y0, TANK_W, TANK_H, COL_BORDER);
    lcdFillRect(TANK_X0, TANK_Y0, 3, 18, COLOR_CYAN);
    lcdDrawText(16, 33, "TANK #01", COLOR_CYAN, COL_WATER, 1, 9);
    drawTankStateBadge(s_feeding);

    for (int16_t wx = 12; wx < 306; wx += 14) {
        lcdDrawHLine(wx, 44, 8, COL_SURFACE);
    }

    lcdFillRect(TANK_X0 + 1, 204, TANK_W - 2, 17, COL_SAND);
    lcdDrawHLine(TANK_X0 + 1, 204, TANK_W - 2, 0x218A);
    for (int16_t px = 20; px < 300; px += 28) {
        lcdFillRect(px, 210 + (px % 5), 4, 2, 0x29A9);
    }

    s_lastSec = 255;
}

void aquariumFeed() {
    s_feeding = true;
    s_feedEndMs = millis() + 10000UL;
    uint8_t added = 0;
    for (uint8_t i = 0; i < MAX_FOOD && added < FEED_BATCH; i++) {
        if (!s_food[i].active) {
            s_food[i].x      = (float)(32 + (fastRand() % 248));
            s_food[i].y      = (float)(47 + (fastRand() % 10));
            s_food[i].active = true;
            added++;
        }
    }
}

void aquariumFeedAt(int16_t targetX) {
    if (targetX < 28) targetX = 28;
    if (targetX > 288) targetX = 288;
    s_feeding = true;
    s_feedEndMs = millis() + 10000UL;
    uint8_t added = 0;
    for (uint8_t i = 0; i < MAX_FOOD && added < FEED_BATCH; i++) {
        if (!s_food[i].active) {
            int16_t jitter = (int16_t)(fastRand() % 49) - 24; // ±24px 自然散布
            int16_t fx = targetX + jitter;
            if (fx < 20) fx = 20;
            if (fx > 296) fx = 296;
            s_food[i].x      = (float)fx;
            s_food[i].y      = (float)(47 + (fastRand() % 10));
            s_food[i].active = true;
            added++;
        }
    }
}

static int8_t findNearestFood(float cx, float cy, float& outDist2) {
    int8_t bestIdx = -1;
    outDist2 = 1e9f;
    for (uint8_t k = 0; k < MAX_FOOD; k++) {
        if (!s_food[k].active) continue;
        float dx = s_food[k].x - cx;
        float dy = s_food[k].y - cy;
        float d2 = dx * dx + dy * dy;
        if (d2 < outDist2) {
            outDist2 = d2;
            bestIdx = (int8_t)k;
        }
    }
    return bestIdx;
}

void aquariumTick(uint32_t nowMs, bool online, uint8_t hour, uint8_t minute, uint8_t second) {
    s_tickCount++;

    if (online != s_lastOnline) {
        drawStatusBadge(online);
    }
    if (second != s_lastSec) {
        s_lastSec = second;
        char tbuf[12];
        snprintf(tbuf, sizeof(tbuf), "%02u:%02u:%02u", (unsigned)hour, (unsigned)minute, (unsigned)second);
        lcdDrawText(152, 8, tbuf, online ? COLOR_CYAN : COL_MUTED, COL_HEADER, 1, 8);
    }

    uint8_t activeFoodCount = 0;
    for (uint8_t i = 0; i < MAX_FOOD; i++) {
        if (s_food[i].active) activeFoodCount++;
    }
    if (s_feeding && (nowMs >= s_feedEndMs || activeFoodCount == 0)) {
        s_feeding = false;
        for (uint8_t i = 0; i < MAX_FOOD; i++) s_food[i].active = false;
        for (uint8_t i = 0; i < NUM_FISH; i++) s_fish[i].vy = 0.25f + (i % 3) * 0.10f;
        s_turtle.vy = 0.25f;
    }
    if (s_feeding != s_lastFeedBadge) {
        drawTankStateBadge(s_feeding);
    }

    // 物理更新：气泡、鱼粮
    for (uint8_t i = 0; i < NUM_BUBBLES; i++) {
        s_bubbles[i].y -= s_bubbles[i].vy;
        if (s_bubbles[i].y < 50.0f) {
            s_bubbles[i].y = 198.0f;
            s_bubbles[i].x = (float)(20 + (fastRand() % 276));
        }
    }
    for (uint8_t i = 0; i < MAX_FOOD; i++) {
        if (s_food[i].active && s_food[i].y < 60.0f && (s_tickCount % 10 == 0)) {
            s_food[i].y += 0.25f;
        }
    }

    // 物理更新：6 条鱼（4 小 + 2 大）
    for (uint8_t i = 0; i < NUM_FISH; i++) {
        Fish& f = s_fish[i];
        float maxX = (float)(308 - f.w);
        float maxY = (float)(192 - f.h);

        if (s_feeding) {
            float d2 = 0.0f;
            float cx = f.x + f.w * 0.5f;
            float cy = f.y + f.h * 0.5f;
            int8_t bestIdx = findNearestFood(cx, cy, d2);
            if (bestIdx >= 0) {
                float dx = s_food[bestIdx].x - cx;
                float dy = s_food[bestIdx].y - cy;
                float dist = sqrtf(d2);
                float eatRad = (f.species == SPECIES_SMALL) ? 11.0f : 18.0f;
                if (dist < eatRad) {
                    s_food[bestIdx].active = false;
                } else {
                    float spd = (f.species == SPECIES_SMALL) ? 1.15f : 0.90f;
                    f.vx = f.vx * 0.80f + (dx / dist) * spd * 0.20f;
                    f.vy = f.vy * 0.80f + (dy / dist) * spd * 0.20f;
                }
            }
            f.x += f.vx;
            f.y += f.vy;
        } else {
            float dyHome = (f.homeY + sinf((s_tickCount + f.phase) * 0.035f) * 10.0f) - f.y;
            f.vy = dyHome * 0.03f;
            if (f.vy > 0.45f) f.vy = 0.45f;
            if (f.vy < -0.45f) f.vy = -0.45f;
            float targetVx = f.facingRight ? fabsf(f.cruiseVx) : -fabsf(f.cruiseVx);
            f.vx = f.vx * 0.90f + targetVx * 0.10f;
            f.x += f.vx;
            f.y += f.vy;
        }

        if (f.x < 12.0f) { f.x = 12.0f; f.vx = fabsf(f.vx); f.facingRight = true; }
        else if (f.x > maxX) { f.x = maxX; f.vx = -fabsf(f.vx); f.facingRight = false; }
        if (f.y < 48.0f) f.y = 48.0f;
        if (f.y > maxY) f.y = maxY;
        if (fabsf(f.vx) > 0.08f) f.facingRight = (f.vx > 0.0f);
    }

    // 物理更新：小海龟
    if (s_feeding) {
        float d2 = 0.0f;
        int8_t bestIdx = findNearestFood(s_turtle.x + 18.0f, s_turtle.y + 10.0f, d2);
        if (bestIdx >= 0) {
            float dx = s_food[bestIdx].x - (s_turtle.x + 18.0f);
            float dy = s_food[bestIdx].y - (s_turtle.y + 10.0f);
            float dist = sqrtf(d2);
            if (dist < 16.0f) {
                s_food[bestIdx].active = false;
            } else {
                float spd = 0.72f;
                s_turtle.vx = s_turtle.vx * 0.85f + (dx / dist) * spd * 0.15f;
                s_turtle.vy = s_turtle.vy * 0.85f + (dy / dist) * spd * 0.15f;
            }
        }
        s_turtle.x += s_turtle.vx;
        s_turtle.y += s_turtle.vy;
    } else {
        float dyHome = (s_turtle.homeY + sinf(s_tickCount * 0.025f) * 6.0f) - s_turtle.y;
        s_turtle.vy = dyHome * 0.025f;
        if (s_turtle.vy > 0.35f) s_turtle.vy = 0.35f;
        if (s_turtle.vy < -0.35f) s_turtle.vy = -0.35f;
        float targetVx = s_turtle.facingRight ? fabsf(s_turtle.cruiseVx) : -fabsf(s_turtle.cruiseVx);
        s_turtle.vx = s_turtle.vx * 0.92f + targetVx * 0.08f;
        s_turtle.x += s_turtle.vx;
        s_turtle.y += s_turtle.vy;
    }
    if (s_turtle.x < 12.0f) { s_turtle.x = 12.0f; s_turtle.vx = fabsf(s_turtle.vx); s_turtle.facingRight = true; }
    else if (s_turtle.x > 270.0f) { s_turtle.x = 270.0f; s_turtle.vx = -fabsf(s_turtle.vx); s_turtle.facingRight = false; }
    if (s_turtle.y < 48.0f) s_turtle.y = 48.0f;
    if (s_turtle.y > 176.0f) s_turtle.y = 176.0f;
    if (fabsf(s_turtle.vx) > 0.06f) s_turtle.facingRight = (s_turtle.vx > 0.0f);

    // 物理更新：1 只在底部左右两边很缓慢游动的海星
    s_star.x += s_star.vx;
    if (s_star.x < 18.0f) {
        s_star.x = 18.0f;
        s_star.vx = fabsf(s_star.vx);
    } else if (s_star.x > 286.0f) {
        s_star.x = 286.0f;
        s_star.vx = -fabsf(s_star.vx);
    }
    s_star.y = s_star.baseY + sinf(s_tickCount * 0.03f) * 1.5f;

    // 分带合成渲染（零黑块、零残影、零闪烁）
    uint8_t wagDiv  = s_feeding ? 4 : 8;
    bool flipDown   = ((s_tickCount / (s_feeding ? 6 : 12)) % 2) == 0;
    bool starAlt    = ((s_tickCount / 18) % 2) == 0;

    for (int16_t sy = 0; sy < VIEW_H; sy += STRIP_H) {
        s_curStripY0 = VIEW_Y + sy;
        s_curStripH  = (sy + STRIP_H <= VIEW_H) ? STRIP_H : (VIEW_H - sy);

        bufClearWater(s_curStripH);

        // Layer 1: 水草
        drawSeaweedToBuf(14, 204, 42);
        drawSeaweedToBuf(22, 204, 28);
        drawSeaweedToBuf(292, 204, 46);
        drawSeaweedToBuf(300, 204, 30);

        // Layer 2: 底部缓慢游动的荧光海星
        drawStarfishToBuf((int16_t)s_star.x, (int16_t)s_star.y, starAlt);

        // Layer 3: 上升气泡
        for (uint8_t i = 0; i < NUM_BUBBLES; i++) {
            int16_t bx = (int16_t)s_bubbles[i].x;
            int16_t by = (int16_t)s_bubbles[i].y;
            bufFillRect(bx, by, 3, 3, COL_BUBBLE);
            bufFillRect(bx + 1, by + 1, 1, 1, COL_WATER);
        }

        // Layer 4: 水面发光鱼粮
        for (uint8_t i = 0; i < MAX_FOOD; i++) {
            if (!s_food[i].active) continue;
            bufFillRect((int16_t)s_food[i].x, (int16_t)s_food[i].y, 4, 4, (i % 2 == 0) ? COL_FOOD : COL_FOOD_ALT);
        }

        // Layer 5: 4 条小鱼 + 2 条 4 倍大鱼
        for (uint8_t i = 0; i < NUM_FISH; i++) {
            bool tailUp = (((s_tickCount / wagDiv) + i) % 2) == 0;
            if (s_fish[i].species == SPECIES_SMALL) {
                drawSmallFishToBuf((int16_t)s_fish[i].x, (int16_t)s_fish[i].y, s_fish[i], tailUp);
            } else {
                drawBigFishToBuf((int16_t)s_fish[i].x, (int16_t)s_fish[i].y, s_fish[i], tailUp);
            }
        }

        // Layer 6: 小海龟
        drawTurtleToBuf((int16_t)s_turtle.x, (int16_t)s_turtle.y, s_turtle.facingRight, flipDown);

        lcdBlitRect(VIEW_X, s_curStripY0, VIEW_W, s_curStripH, s_stripBuf);
    }
}
