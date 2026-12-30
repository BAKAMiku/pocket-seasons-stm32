/**
 * 正点原子 MiniSTM32 (320x240 ILI9341) — 经典坦克大战 (Battle City)
 *
 * 入口：在 P7（红外测试页）点击屏幕进入；按 KEY1 或点击右下角 EXIT 返回 P7。
 * 遥控器键位（遥控器逆时针左旋 90° 横握如手柄）：
 *   - PLAY  : 开始游戏 / 暂停与继续 / 结束后重开或进入下一关
 *   - RIGHT -> 上, LEFT -> 下, UP -> 左, DOWN -> 右（支持长按连发 + 拐角 4px 自动对齐）
 *   - BACK / 8 (兼 DELETE) : 开炮（支持连发，场内最多同时 2 发己方炮弹）
 *
 * 画面布局（y=0..223，底部 16px 保留共享 MCU 状态栏）：
 *   - 左侧战场 [0..239, 0..223]：15 x 14 网格，每格 16x16 像素（总 240x224）
 *   - 右侧 HUD [240..319, 0..223]：关卡、剩余敌坦图标、分数、生命值、键位提示与 EXIT 按钮
 * 渲染方式：30 FPS 差量局部重绘（擦除移动实体覆盖的格块再绘制），零闪烁且静态 RAM < 1.2 KB。
 */

#include "ui_tank_battle.h"
#include "lcd_driver.h"

#include <stdio.h>
#include <string.h>

namespace {

constexpr uint8_t  MAP_COLS    = 15;
constexpr uint8_t  MAP_ROWS    = 14;
constexpr uint16_t TILE_SZ     = 16;
constexpr uint16_t FIELD_W     = MAP_COLS * TILE_SZ; // 240
constexpr uint16_t FIELD_H     = MAP_ROWS * TILE_SZ; // 224
constexpr uint16_t HUD_X       = FIELD_W;            // 240
constexpr uint16_t HUD_W       = LCD_W - FIELD_W;    // 80

constexpr uint8_t  MAX_ENEMIES       = 4;
constexpr uint8_t  ENEMIES_PER_STAGE = 10;
constexpr uint8_t  MAX_BULLETS       = 8;
constexpr uint8_t  MAX_EXPLOSIONS    = 6;
constexpr uint8_t  STAGE_COUNT       = 3;

constexpr uint32_t TICK_MS           = 33UL;   // ~30 FPS
constexpr uint32_t MOVE_HOLD_MS      = 240UL;  // 兼容 NEC 108ms 连发周期，保证松手即停、按住丝滑
constexpr uint32_t PLAYER_FIRE_CD_MS = 260UL;
constexpr uint32_t SPAWN_SHIELD_MS   = 2200UL;
constexpr uint32_t ENEMY_SPAWN_MS    = 2400UL;

// 调色板 (RGB565)
constexpr uint16_t COL_FIELD_BG   = 0x0000;
constexpr uint16_t COL_HUD_BG     = 0x10C5;
constexpr uint16_t COL_HUD_CARD   = 0x1927;
constexpr uint16_t COL_HUD_BORDER = 0x31E9;
constexpr uint16_t COL_BRICK      = 0xC244; // 经典红砖
constexpr uint16_t COL_BRICK_DARK = 0x7102; // 砖缝
constexpr uint16_t COL_BRICK_HI   = 0xE3A7;
constexpr uint16_t COL_STEEL      = 0xBDF7; // 钢墙
constexpr uint16_t COL_STEEL_DARK = 0x5AEB;
constexpr uint16_t COL_STEEL_HI   = 0xFFFF;
constexpr uint16_t COL_BUSH       = 0x1462; // 草丛
constexpr uint16_t COL_BUSH_HI    = 0x2E44;
constexpr uint16_t COL_EAGLE      = 0xFFE0;
constexpr uint16_t COL_EAGLE_BODY = 0xFD20;
constexpr uint16_t COL_P1_BODY    = 0xFFE0; // 玩家金黄坦克
constexpr uint16_t COL_P1_DARK    = 0xB460;
constexpr uint16_t COL_P1_TREAD   = 0x7320;
constexpr uint16_t COL_E_NORM     = 0xDEFB; // 普通银白敌坦
constexpr uint16_t COL_E_NORM_D   = 0x7BEF;
constexpr uint16_t COL_E_FAST     = 0x5FFF; // 疾速青色敌坦
constexpr uint16_t COL_E_FAST_D   = 0x04D5;
constexpr uint16_t COL_E_HEAVY    = 0x07E8; // 重装绿色敌坦 (2HP)
constexpr uint16_t COL_E_HEAVY_D  = 0x0484;
constexpr uint16_t COL_E_HURT     = 0xFD20; // 重装受损橙色 (1HP)
constexpr uint16_t COL_E_HURT_D   = 0xA2A0;
constexpr uint16_t COL_MINT       = 0x07EC;
constexpr uint16_t COL_CORAL      = 0xF986;
constexpr uint16_t COL_MUTED      = 0x8C71;

enum Tile : uint8_t {
    TILE_EMPTY = 0,
    TILE_BRICK = 1,
    TILE_STEEL = 2,
    TILE_BUSH  = 3,
    TILE_BASE  = 4,
    TILE_BASE_DEAD = 5
};

enum Dir : uint8_t {
    DIR_UP = 0,
    DIR_RIGHT = 1,
    DIR_DOWN = 2,
    DIR_LEFT = 3
};

enum GameState : uint8_t {
    GS_TITLE = 0,
    GS_PLAYING,
    GS_PAUSED,
    GS_STAGE_CLEAR,
    GS_GAMEOVER
};

enum EnemyKind : uint8_t {
    EK_NORMAL = 0,
    EK_FAST   = 1,
    EK_HEAVY  = 2
};

struct Tank {
    int16_t  x, y;
    int16_t  prevX, prevY;
    Dir      dir;
    bool     alive;
    bool     wasAlive;
    uint8_t  hp;
    EnemyKind kind;
    uint32_t shieldUntilMs;
    uint32_t nextFireMs;
    uint32_t nextAiMs;
};

struct Bullet {
    int16_t x, y;
    int16_t prevX, prevY;
    Dir     dir;
    bool    active;
    bool    wasActive;
    bool    fromPlayer;
};

struct Explosion {
    int16_t  x, y;
    uint8_t  frame; // 0..6
    bool     active;
    bool     big;
};

// 3 张经典 15x14 关卡地图（'.'空, '#'砖墙, '@'钢墙, '%'草丛, 'B'基地）
static const char* const STAGE_MAPS[STAGE_COUNT][MAP_ROWS] = {
    // Stage 1: 经典对称城防
    {
        "...............",
        ".##.##...##.##.",
        ".##.##.#.##.##.",
        ".##.##.#.##.##.",
        "....##.@.##....",
        ".##....#....##.",
        "..#.##...##.#..",
        "..#.#..@..#.#..",
        ".##...###...##.",
        "....#.....#....",
        ".##.#.###.#.##.",
        ".##.........##.",
        "......###......",
        "......#B#......",
    },
    // Stage 2: 钢堡与草丛伏击
    {
        "...............",
        "..@..##.##..@..",
        "..#..%%.%%..#..",
        "..#..##.##..#..",
        ".....@...@.....",
        ".%%.##...##.%%.",
        ".%%.#..@..#.%%.",
        "....#..#..#....",
        ".##...###...##.",
        ".##.@.....@.##.",
        "....#.###.#....",
        ".##.........##.",
        "......###......",
        "......#B#......",
    },
    // Stage 3: 钢铁回廊要塞
    {
        "...............",
        ".#..###.###..#.",
        ".#..#@...@#..#.",
        ".#....###....#.",
        ".@@.%%...%%.@@.",
        "....%%.@.%%....",
        ".##.##...##.##.",
        ".##....#....##.",
        "....#.#@#.#....",
        ".##.#.....#.##.",
        ".##..#####..##.",
        "...............",
        "......###......",
        "......#B#......",
    }
};

// 游戏运行态
static uint8_t   s_map[MAP_ROWS][MAP_COLS];
static GameState s_state          = GS_TITLE;
static uint8_t   s_stage          = 1;
static uint16_t  s_score          = 0;
static uint16_t  s_hiScore        = 0;
static uint8_t   s_lives          = 3;
static uint8_t   s_enemiesToSpawn = ENEMIES_PER_STAGE;
static uint8_t   s_enemiesLeft    = ENEMIES_PER_STAGE;
static uint8_t   s_spawnSlot      = 0;
static uint32_t  s_lastTickMs     = 0;
static uint32_t  s_nextSpawnMs    = 0;
static uint32_t  s_stateChangeMs  = 0;
static uint32_t  s_rng            = 0x13572468UL;

static Tank      s_player;
static Dir       s_inputDir       = DIR_UP;
static uint32_t  s_moveHoldUntil  = 0;
static uint32_t  s_lastFireMs     = 0;

static Tank      s_enemies[MAX_ENEMIES];
static Bullet    s_bullets[MAX_BULLETS];
static Explosion s_explosions[MAX_EXPLOSIONS];
static bool      s_hudDirty       = true;

static uint32_t nextRand() {
    s_rng ^= s_rng << 13;
    s_rng ^= s_rng >> 17;
    s_rng ^= s_rng << 5;
    return s_rng;
}

static void dirDelta(Dir d, int16_t& dx, int16_t& dy) {
    dx = 0; dy = 0;
    if (d == DIR_UP)    dy = -1;
    if (d == DIR_DOWN)  dy = +1;
    if (d == DIR_LEFT)  dx = -1;
    if (d == DIR_RIGHT) dx = +1;
}

// ===================== 地图与基础精灵渲染 =====================
static void drawTile(uint8_t col, uint8_t row) {
    if (col >= MAP_COLS || row >= MAP_ROWS) return;
    uint16_t x = (uint16_t)(col * TILE_SZ);
    uint16_t y = (uint16_t)(row * TILE_SZ);
    uint8_t t = s_map[row][col];

    switch (t) {
        case TILE_EMPTY:
            lcdFillRect(x, y, TILE_SZ, TILE_SZ, COL_FIELD_BG);
            break;

        case TILE_BRICK:
            lcdFillRect(x, y, TILE_SZ, TILE_SZ, COL_BRICK);
            // 经典四行交错砖缝
            lcdDrawHLine(x, y + 3,  TILE_SZ, COL_BRICK_DARK);
            lcdDrawHLine(x, y + 7,  TILE_SZ, COL_BRICK_DARK);
            lcdDrawHLine(x, y + 11, TILE_SZ, COL_BRICK_DARK);
            lcdDrawHLine(x, y + 15, TILE_SZ, COL_BRICK_DARK);
            lcdDrawVLine(x + 7,  y,      4, COL_BRICK_DARK);
            lcdDrawVLine(x + 15, y,      4, COL_BRICK_DARK);
            lcdDrawVLine(x + 3,  y + 4,  4, COL_BRICK_DARK);
            lcdDrawVLine(x + 11, y + 4,  4, COL_BRICK_DARK);
            lcdDrawVLine(x + 7,  y + 8,  4, COL_BRICK_DARK);
            lcdDrawVLine(x + 15, y + 8,  4, COL_BRICK_DARK);
            lcdDrawVLine(x + 3,  y + 12, 4, COL_BRICK_DARK);
            lcdDrawVLine(x + 11, y + 12, 4, COL_BRICK_DARK);
            lcdDrawHLine(x + 1, y + 1, 5, COL_BRICK_HI);
            lcdDrawHLine(x + 9, y + 9, 5, COL_BRICK_HI);
            break;

        case TILE_STEEL:
            lcdFillRect(x, y, TILE_SZ, TILE_SZ, COL_STEEL_DARK);
            lcdFillRect(x + 1, y + 1, 6, 6, COL_STEEL);
            lcdFillRect(x + 9, y + 1, 6, 6, COL_STEEL);
            lcdFillRect(x + 1, y + 9, 6, 6, COL_STEEL);
            lcdFillRect(x + 9, y + 9, 6, 6, COL_STEEL);
            lcdFillRect(x + 2, y + 2, 2, 2, COL_STEEL_HI);
            lcdFillRect(x + 10, y + 2, 2, 2, COL_STEEL_HI);
            lcdFillRect(x + 2, y + 10, 2, 2, COL_STEEL_HI);
            lcdFillRect(x + 10, y + 10, 2, 2, COL_STEEL_HI);
            break;

        case TILE_BUSH:
            lcdFillRect(x, y, TILE_SZ, TILE_SZ, COL_FIELD_BG);
            lcdFillRect(x + 1, y + 1, 14, 14, COL_BUSH);
            lcdFillRect(x + 2, y + 3, 4, 3, COL_BUSH_HI);
            lcdFillRect(x + 9, y + 2, 4, 4, COL_BUSH_HI);
            lcdFillRect(x + 4, y + 9, 5, 4, COL_BUSH_HI);
            lcdFillRect(x + 11, y + 10, 3, 3, COL_BUSH_HI);
            break;

        case TILE_BASE:
            lcdFillRect(x, y, TILE_SZ, TILE_SZ, COL_FIELD_BG);
            lcdDrawRect(x + 1, y + 1, 14, 14, COL_EAGLE_BODY);
            // 复古小鹰徽章
            lcdFillRect(x + 6, y + 3, 4, 3, COL_EAGLE);      // 头
            lcdFillRect(x + 3, y + 6, 10, 3, COL_EAGLE);     // 展翅
            lcdFillRect(x + 5, y + 9, 6, 3, COL_EAGLE_BODY); // 躯干
            lcdFillRect(x + 4, y + 12, 8, 2, COL_EAGLE);     // 底座
            break;

        case TILE_BASE_DEAD:
            lcdFillRect(x, y, TILE_SZ, TILE_SZ, 0x3000);
            lcdDrawRect(x + 1, y + 1, 14, 14, COL_CORAL);
            lcdFillRect(x + 3, y + 3, 3, 3, COL_CORAL);
            lcdFillRect(x + 10, y + 3, 3, 3, COL_CORAL);
            lcdFillRect(x + 6, y + 6, 4, 4, COLOR_RED);
            lcdFillRect(x + 3, y + 10, 3, 3, COL_CORAL);
            lcdFillRect(x + 10, y + 10, 3, 3, COL_CORAL);
            break;
    }
}

static void redrawTilesUnderRect(int16_t rx, int16_t ry, int16_t rw, int16_t rh) {
    if (rx < 0) { rw += rx; rx = 0; }
    if (ry < 0) { rh += ry; ry = 0; }
    if (rw <= 0 || rh <= 0) return;
    int16_t c0 = rx / (int16_t)TILE_SZ;
    int16_t r0 = ry / (int16_t)TILE_SZ;
    int16_t c1 = (rx + rw - 1) / (int16_t)TILE_SZ;
    int16_t r1 = (ry + rh - 1) / (int16_t)TILE_SZ;
    if (c0 < 0) c0 = 0;
    if (r0 < 0) r0 = 0;
    if (c1 >= MAP_COLS) c1 = MAP_COLS - 1;
    if (r1 >= MAP_ROWS) r1 = MAP_ROWS - 1;
    for (int16_t r = r0; r <= r1; r++) {
        for (int16_t c = c0; c <= c1; c++) {
            drawTile((uint8_t)c, (uint8_t)r);
        }
    }
}

static bool rectAllEmpty(int16_t rx, int16_t ry, int16_t rw, int16_t rh) {
    if (rx < 0) { rw += rx; rx = 0; }
    if (ry < 0) { rh += ry; ry = 0; }
    if (rw <= 0 || rh <= 0) return true;
    int16_t c0 = rx / (int16_t)TILE_SZ;
    int16_t r0 = ry / (int16_t)TILE_SZ;
    int16_t c1 = (rx + rw - 1) / (int16_t)TILE_SZ;
    int16_t r1 = (ry + rh - 1) / (int16_t)TILE_SZ;
    if (c0 < 0) c0 = 0;
    if (r0 < 0) r0 = 0;
    if (c1 >= MAP_COLS) c1 = MAP_COLS - 1;
    if (r1 >= MAP_ROWS) r1 = MAP_ROWS - 1;
    for (int16_t r = r0; r <= r1; r++) {
        for (int16_t c = c0; c <= c1; c++) {
            if (s_map[r][c] != TILE_EMPTY) return false;
        }
    }
    return true;
}

static void eraseRectFast(int16_t rx, int16_t ry, int16_t rw, int16_t rh) {
    if (rx < 0) { rw += rx; rx = 0; }
    if (ry < 0) { rh += ry; ry = 0; }
    if (rw <= 0 || rh <= 0) return;
    if (rx + rw > (int16_t)FIELD_W) rw = (int16_t)FIELD_W - rx;
    if (ry + rh > (int16_t)FIELD_H) rh = (int16_t)FIELD_H - ry;
    if (rw <= 0 || rh <= 0) return;
    if (rectAllEmpty(rx, ry, rw, rh)) {
        lcdFillRect((uint16_t)rx, (uint16_t)ry, (uint16_t)rw, (uint16_t)rh, COL_FIELD_BG);
    } else {
        redrawTilesUnderRect(rx, ry, rw, rh);
    }
}

static void drawTankSprite(const Tank& t, bool isPlayer, uint32_t nowMs) {
    if (!t.alive) return;
    uint16_t x = (uint16_t)t.x;
    uint16_t y = (uint16_t)t.y;

    uint16_t body = COL_P1_BODY;
    uint16_t dark = COL_P1_DARK;
    uint16_t tread = COL_P1_TREAD;

    if (!isPlayer) {
        if (t.kind == EK_FAST) {
            body = COL_E_FAST; dark = COL_E_FAST_D; tread = 0x02B0;
        } else if (t.kind == EK_HEAVY) {
            if (t.hp >= 2) {
                body = COL_E_HEAVY; dark = COL_E_HEAVY_D; tread = 0x0262;
            } else {
                body = COL_E_HURT; dark = COL_E_HURT_D; tread = 0x6140;
            }
        } else {
            body = COL_E_NORM; dark = COL_E_NORM_D; tread = 0x4208;
        }
    }

    // 履带 + 车体
    if (t.dir == DIR_UP || t.dir == DIR_DOWN) {
        lcdFillRect(x + 1,  y + 1, 3, 14, tread);
        lcdFillRect(x + 12, y + 1, 3, 14, tread);
        lcdFillRect(x + 4,  y + 2, 8, 12, body);
        lcdFillRect(x + 5,  y + 5, 6, 6,  dark);
        // 炮管
        if (t.dir == DIR_UP) {
            lcdFillRect(x + 7, y, 2, 7, COLOR_WHITE);
        } else {
            lcdFillRect(x + 7, y + 9, 2, 7, COLOR_WHITE);
        }
    } else {
        lcdFillRect(x + 1, y + 1,  14, 3, tread);
        lcdFillRect(x + 1, y + 12, 14, 3, tread);
        lcdFillRect(x + 2, y + 4,  12, 8, body);
        lcdFillRect(x + 5, y + 5,  6,  6, dark);
        if (t.dir == DIR_LEFT) {
            lcdFillRect(x, y + 7, 7, 2, COLOR_WHITE);
        } else {
            lcdFillRect(x + 9, y + 7, 7, 2, COLOR_WHITE);
        }
    }

    // 出生无敌护盾闪烁边框
    if (isPlayer && ((int32_t)(t.shieldUntilMs - nowMs) > 0)) {
        uint16_t sc = ((nowMs / 120UL) & 1UL) ? COLOR_CYAN : COLOR_WHITE;
        lcdDrawRect(x, y, TILE_SZ, TILE_SZ, sc);
    }
}

static void drawBulletSprite(const Bullet& b) {
    if (!b.active) return;
    uint16_t col = b.fromPlayer ? COLOR_YELLOW : COLOR_WHITE;
    lcdFillRect((uint16_t)b.x, (uint16_t)b.y, 4, 4, col);
}

static void drawExplosionSprite(const Explosion& ex) {
    if (!ex.active) return;
    int16_t r = ex.big ? (int16_t)(4 + ex.frame * 2) : (int16_t)(2 + ex.frame);
    int16_t x0 = ex.x - r;
    int16_t y0 = ex.y - r;
    int16_t sz = (int16_t)(r * 2);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x0 + sz > (int16_t)FIELD_W) sz = (int16_t)FIELD_W - x0;
    if (y0 + sz > (int16_t)FIELD_H) sz = (int16_t)FIELD_H - y0;
    if (sz <= 0) return;

    uint16_t outer = (ex.frame < 3) ? COLOR_ORANGE : COLOR_RED;
    uint16_t inner = (ex.frame < 2) ? COLOR_WHITE : COLOR_YELLOW;
    lcdFillRect((uint16_t)x0, (uint16_t)y0, (uint16_t)sz, (uint16_t)sz, outer);
    if (sz > 6) {
        lcdFillRect((uint16_t)(x0 + 3), (uint16_t)(y0 + 3), (uint16_t)(sz - 6), (uint16_t)(sz - 6), inner);
    }
}

static void redrawBushesOverRect(int16_t rx, int16_t ry, int16_t rw, int16_t rh) {
    int16_t c0 = rx / (int16_t)TILE_SZ;
    int16_t r0 = ry / (int16_t)TILE_SZ;
    int16_t c1 = (rx + rw - 1) / (int16_t)TILE_SZ;
    int16_t r1 = (ry + rh - 1) / (int16_t)TILE_SZ;
    if (c0 < 0) c0 = 0;
    if (r0 < 0) r0 = 0;
    if (c1 >= MAP_COLS) c1 = MAP_COLS - 1;
    if (r1 >= MAP_ROWS) r1 = MAP_ROWS - 1;
    for (int16_t r = r0; r <= r1; r++) {
        for (int16_t c = c0; c <= c1; c++) {
            if (s_map[r][c] == TILE_BUSH) {
                drawTile((uint8_t)c, (uint8_t)r);
            }
        }
    }
}

static void drawFullField() {
    for (uint8_t r = 0; r < MAP_ROWS; r++) {
        for (uint8_t c = 0; c < MAP_COLS; c++) {
            drawTile(c, r);
        }
    }
}

// ===================== 右侧 HUD 与弹窗 =====================
static void drawHudStatic() {
    lcdFillRect(HUD_X, 0, HUD_W, FIELD_H, COL_HUD_BG);
    lcdDrawVLine(HUD_X, 0, FIELD_H, COL_HUD_BORDER);

    // 标题
    lcdDrawText(HUD_X + 8, 6,  "TANK",   COLOR_YELLOW, COL_HUD_BG, 2, 4);
    lcdDrawText(HUD_X + 8, 24, "BATTLE", COLOR_ORANGE, COL_HUD_BG, 1, 8);
    lcdDrawHLine(HUD_X + 4, 36, HUD_W - 8, COL_HUD_BORDER);

    // 键位图例（下方）
    lcdDrawHLine(HUD_X + 4, 152, HUD_W - 8, COL_HUD_BORDER);
    lcdDrawText(HUD_X + 6, 157, "PLAY:GO",   COL_MINT,  COL_HUD_BG, 1, 11);
    lcdDrawText(HUD_X + 6, 167, "DIR:MOVE",  COLOR_WHITE, COL_HUD_BG, 1, 11);
    lcdDrawText(HUD_X + 6, 177, "BCK/8:FR",  COLOR_YELLOW, COL_HUD_BG, 1, 11);
    lcdDrawText(HUD_X + 6, 187, "K0:GO K1:R", COL_MUTED, COL_HUD_BG, 1, 11);

    // 右下角触控 RESTART 按钮 (x=246..313, y=200..218)
    lcdFillRect(HUD_X + 6, 200, 68, 18, COL_HUD_CARD);
    lcdDrawRect(HUD_X + 6, 200, 68, 18, COLOR_CYAN);
    lcdDrawText(HUD_X + 18, 205, "RESTART", COLOR_CYAN, COL_HUD_CARD, 1, 8);
}

static void drawHudDynamic() {
    char buf[16];

    // 关卡与分数
    snprintf(buf, sizeof(buf), "STG %02u", (unsigned)s_stage);
    lcdDrawText(HUD_X + 8, 42, buf, COLOR_CYAN, COL_HUD_BG, 1, 10);

    lcdDrawText(HUD_X + 8, 54, "SCORE", COL_MUTED, COL_HUD_BG, 1, 8);
    snprintf(buf, sizeof(buf), "%05u", (unsigned)s_score);
    lcdDrawText(HUD_X + 8, 64, buf, COLOR_WHITE, COL_HUD_BG, 1, 8);

    // 玩家生命
    lcdDrawText(HUD_X + 8, 78, "P1 LIFE", COL_MUTED, COL_HUD_BG, 1, 10);
    lcdFillRect(HUD_X + 8, 88, 64, 12, COL_HUD_BG);
    for (uint8_t i = 0; i < s_lives && i < 5; i++) {
        uint16_t lx = (uint16_t)(HUD_X + 8 + i * 12);
        lcdFillRect(lx, 89, 8, 8, COL_P1_BODY);
        lcdFillRect(lx + 3, 87, 2, 3, COLOR_WHITE);
    }

    // 剩余敌坦图标（最多 10 个，2 行 x 5 列）
    lcdDrawText(HUD_X + 8, 106, "ENEMIES", COL_MUTED, COL_HUD_BG, 1, 10);
    lcdFillRect(HUD_X + 8, 117, 66, 30, COL_HUD_BG);
    for (uint8_t i = 0; i < s_enemiesLeft && i < 10; i++) {
        uint16_t ex = (uint16_t)(HUD_X + 9 + (i % 5) * 13);
        uint16_t ey = (uint16_t)(119 + (i / 5) * 13);
        lcdFillRect(ex, ey, 9, 8, COL_CORAL);
        lcdFillRect(ex + 3, ey + 7, 3, 3, COLOR_WHITE);
    }
}

static void drawOverlayBanner(const char* title, const char* sub1, const char* sub2, uint16_t accent) {
    lcdFillRect(22, 68, 196, 86, 0x0842);
    lcdDrawRect(22, 68, 196, 86, accent);
    lcdDrawRect(24, 70, 192, 82, COL_HUD_BORDER);

    size_t tlen = strlen(title);
    uint8_t scale = (tlen <= 9) ? 2 : 1;
    uint16_t tw = (uint16_t)(tlen * 6 * scale);
    uint16_t tx = (tw < 188) ? (uint16_t)(26 + (188 - tw) / 2) : 28;
    lcdDrawText(tx, 80, title, accent, 0x0842, scale, 24);

    if (sub1 && sub1[0]) {
        size_t l1 = strlen(sub1);
        uint16_t w1 = (uint16_t)(l1 * 6);
        uint16_t x1 = (w1 < 188) ? (uint16_t)(26 + (188 - w1) / 2) : 28;
        lcdDrawText(x1, 110, sub1, COLOR_WHITE, 0x0842, 1, 30);
    }
    if (sub2 && sub2[0]) {
        size_t l2 = strlen(sub2);
        uint16_t w2 = (uint16_t)(l2 * 6);
        uint16_t x2 = (w2 < 188) ? (uint16_t)(26 + (188 - w2) / 2) : 28;
        lcdDrawText(x2, 128, sub2, COL_MUTED, 0x0842, 1, 30);
    }
}

// ===================== 碰撞与关卡逻辑 =====================
static bool rectHitsSolid(int16_t x, int16_t y, int16_t w, int16_t h) {
    if (x < 0 || y < 0 || x + w > (int16_t)FIELD_W || y + h > (int16_t)FIELD_H) {
        return true;
    }
    int16_t c0 = x / (int16_t)TILE_SZ;
    int16_t r0 = y / (int16_t)TILE_SZ;
    int16_t c1 = (x + w - 1) / (int16_t)TILE_SZ;
    int16_t r1 = (y + h - 1) / (int16_t)TILE_SZ;
    for (int16_t r = r0; r <= r1; r++) {
        for (int16_t c = c0; c <= c1; c++) {
            uint8_t t = s_map[r][c];
            if (t == TILE_BRICK || t == TILE_STEEL || t == TILE_BASE || t == TILE_BASE_DEAD) {
                return true;
            }
        }
    }
    return false;
}

static bool rectsOverlap(int16_t ax, int16_t ay, int16_t aw, int16_t ah,
                         int16_t bx, int16_t by, int16_t bw, int16_t bh) {
    return (ax < bx + bw) && (ax + aw > bx) && (ay < by + bh) && (ay + ah > by);
}

static bool tankHitsOtherTank(int16_t x, int16_t y, const Tank* self) {
    if (self != &s_player && s_player.alive) {
        if (rectsOverlap(x + 1, y + 1, 14, 14, s_player.x + 1, s_player.y + 1, 14, 14)) {
            return true;
        }
    }
    for (uint8_t i = 0; i < MAX_ENEMIES; i++) {
        if (&s_enemies[i] == self || !s_enemies[i].alive) continue;
        if (rectsOverlap(x + 1, y + 1, 14, 14, s_enemies[i].x + 1, s_enemies[i].y + 1, 14, 14)) {
            return true;
        }
    }
    return false;
}

static void spawnExplosion(int16_t cx, int16_t cy, bool big) {
    for (uint8_t i = 0; i < MAX_EXPLOSIONS; i++) {
        if (!s_explosions[i].active) {
            s_explosions[i].x      = cx;
            s_explosions[i].y      = cy;
            s_explosions[i].frame  = 0;
            s_explosions[i].active = true;
            s_explosions[i].big    = big;
            return;
        }
    }
}

static void fireBullet(const Tank& shooter, bool fromPlayer) {
    // 玩家场内最多同时 2 发炮弹
    if (fromPlayer) {
        uint8_t activeP1 = 0;
        for (uint8_t i = 0; i < MAX_BULLETS; i++) {
            if (s_bullets[i].active && s_bullets[i].fromPlayer) activeP1++;
        }
        if (activeP1 >= 2) return;
    }

    for (uint8_t i = 0; i < MAX_BULLETS; i++) {
        if (!s_bullets[i].active) {
            int16_t bx = shooter.x + 6;
            int16_t by = shooter.y + 6;
            if (shooter.dir == DIR_UP)    by = shooter.y - 3;
            if (shooter.dir == DIR_DOWN)  by = shooter.y + TILE_SZ - 1;
            if (shooter.dir == DIR_LEFT)  bx = shooter.x - 3;
            if (shooter.dir == DIR_RIGHT) bx = shooter.x + TILE_SZ - 1;

            s_bullets[i].x          = bx;
            s_bullets[i].y          = by;
            s_bullets[i].prevX      = bx;
            s_bullets[i].prevY      = by;
            s_bullets[i].dir        = shooter.dir;
            s_bullets[i].active     = true;
            s_bullets[i].wasActive  = false;
            s_bullets[i].fromPlayer = fromPlayer;
            return;
        }
    }
}

static void respawnPlayer(uint32_t nowMs) {
    s_player.x             = 5 * TILE_SZ;
    s_player.y             = 13 * TILE_SZ;
    s_player.prevX         = s_player.x;
    s_player.prevY         = s_player.y;
    s_player.dir           = DIR_UP;
    s_player.alive         = true;
    s_player.wasAlive      = false;
    s_player.hp            = 1;
    s_player.shieldUntilMs = nowMs + SPAWN_SHIELD_MS;
    s_moveHoldUntil        = 0;
}

static void loadStage(uint8_t stageNum, uint32_t nowMs) {
    s_stage = stageNum;
    uint8_t idx = (uint8_t)((stageNum - 1U) % STAGE_COUNT);
    for (uint8_t r = 0; r < MAP_ROWS; r++) {
        const char* rowStr = STAGE_MAPS[idx][r];
        for (uint8_t c = 0; c < MAP_COLS; c++) {
            char ch = rowStr[c];
            uint8_t t = TILE_EMPTY;
            if (ch == '#') t = TILE_BRICK;
            else if (ch == '@') t = TILE_STEEL;
            else if (ch == '%') t = TILE_BUSH;
            else if (ch == 'B') t = TILE_BASE;
            s_map[r][c] = t;
        }
    }

    memset(s_enemies, 0, sizeof(s_enemies));
    memset(s_bullets, 0, sizeof(s_bullets));
    memset(s_explosions, 0, sizeof(s_explosions));

    s_enemiesToSpawn = ENEMIES_PER_STAGE;
    s_enemiesLeft    = ENEMIES_PER_STAGE;
    s_spawnSlot      = 0;
    s_nextSpawnMs    = nowMs + 600UL;
    respawnPlayer(nowMs);
    s_hudDirty       = true;
}

static void trySpawnEnemy(uint32_t nowMs) {
    if (s_enemiesToSpawn == 0 || ((int32_t)(nowMs - s_nextSpawnMs) < 0)) return;

    uint8_t activeCnt = 0;
    int8_t freeIdx = -1;
    for (uint8_t i = 0; i < MAX_ENEMIES; i++) {
        if (s_enemies[i].alive) activeCnt++;
        else if (freeIdx < 0) freeIdx = (int8_t)i;
    }
    if (activeCnt >= MAX_ENEMIES || freeIdx < 0) return;

    static const uint8_t SPAWN_COLS[3] = { 0, 7, 14 };
    int16_t sx = (int16_t)(SPAWN_COLS[s_spawnSlot % 3U] * TILE_SZ);
    int16_t sy = 0;
    s_spawnSlot++;

    if (tankHitsOtherTank(sx, sy, nullptr)) {
        s_nextSpawnMs = nowMs + 500UL;
        return;
    }

    Tank& e = s_enemies[freeIdx];
    e.x         = sx;
    e.y         = sy;
    e.prevX     = sx;
    e.prevY     = sy;
    e.dir       = DIR_DOWN;
    e.alive     = true;
    e.wasAlive  = false;
    uint32_t r  = nextRand() % 10UL;
    if (r < 2UL + (s_stage > 1 ? 1UL : 0UL)) {
        e.kind = EK_HEAVY;
        e.hp   = 2;
    } else if (r < 5UL) {
        e.kind = EK_FAST;
        e.hp   = 1;
    } else {
        e.kind = EK_NORMAL;
        e.hp   = 1;
    }
    e.nextFireMs = nowMs + 900UL + (nextRand() % 1200UL);
    e.nextAiMs   = nowMs + 800UL + (nextRand() % 1200UL);

    s_enemiesToSpawn--;
    uint32_t cd = (s_stage >= 3) ? 1800UL : ENEMY_SPAWN_MS;
    s_nextSpawnMs = nowMs + cd;
}

static void startNewGame(uint32_t nowMs) {
    s_score = 0;
    s_lives = 3;
    s_state = GS_PLAYING;
    loadStage(1, nowMs);
    drawFullField();
    drawHudDynamic();
    s_hudDirty = false;
}

static void stepPlayer(uint32_t nowMs) {
    if (!s_player.alive) return;
    if ((int32_t)(s_moveHoldUntil - nowMs) <= 0) return;

    s_player.dir = s_inputDir;
    int16_t dx, dy;
    dirDelta(s_player.dir, dx, dy);
    int16_t nx = (int16_t)(s_player.x + dx * 2);
    int16_t ny = (int16_t)(s_player.y + dy * 2);

    // 拐角 4px 自动对齐辅助，避免遥控器操控卡砖角
    if (dx != 0) {
        int16_t rem = ny % (int16_t)TILE_SZ;
        if (rem != 0 && rem <= 4) ny -= rem;
        else if (rem >= 12) ny += (int16_t)TILE_SZ - rem;
    } else if (dy != 0) {
        int16_t rem = nx % (int16_t)TILE_SZ;
        if (rem != 0 && rem <= 4) nx -= rem;
        else if (rem >= 12) nx += (int16_t)TILE_SZ - rem;
    }

    if (!rectHitsSolid(nx, ny, TILE_SZ, TILE_SZ) && !tankHitsOtherTank(nx, ny, &s_player)) {
        s_player.x = nx;
        s_player.y = ny;
    }
}

static void stepEnemies(uint32_t nowMs) {
    for (uint8_t i = 0; i < MAX_ENEMIES; i++) {
        Tank& e = s_enemies[i];
        if (!e.alive) continue;

        int16_t spd = (e.kind == EK_FAST) ? 2 : 1;
        int16_t dx, dy;
        dirDelta(e.dir, dx, dy);
        int16_t nx = (int16_t)(e.x + dx * spd);
        int16_t ny = (int16_t)(e.y + dy * spd);

        bool blocked = rectHitsSolid(nx, ny, TILE_SZ, TILE_SZ) || tankHitsOtherTank(nx, ny, &e);
        if (!blocked) {
            e.x = nx;
            e.y = ny;
        }

        if (blocked || ((int32_t)(nowMs - e.nextAiMs) >= 0)) {
            uint32_t r = nextRand() % 10UL;
            if (r < 4UL) e.dir = DIR_DOWN; // 适度朝基地推进
            else e.dir = static_cast<Dir>(nextRand() & 3UL);
            e.nextAiMs = nowMs + 700UL + (nextRand() % 1400UL);
        }

        if ((int32_t)(nowMs - e.nextFireMs) >= 0) {
            fireBullet(e, false);
            e.nextFireMs = nowMs + 1100UL + (nextRand() % 1500UL);
        }
    }
}

static void stepBullets(uint32_t nowMs) {
    for (uint8_t i = 0; i < MAX_BULLETS; i++) {
        Bullet& b = s_bullets[i];
        if (!b.active) continue;

        int16_t dx, dy;
        dirDelta(b.dir, dx, dy);
        b.x = (int16_t)(b.x + dx * 4);
        b.y = (int16_t)(b.y + dy * 4);

        // 出界
        if (b.x < 0 || b.y < 0 || b.x + 4 > (int16_t)FIELD_W || b.y + 4 > (int16_t)FIELD_H) {
            b.active = false;
            continue;
        }

        // 地图碰撞
        int16_t c0 = b.x / (int16_t)TILE_SZ;
        int16_t r0 = b.y / (int16_t)TILE_SZ;
        int16_t c1 = (b.x + 3) / (int16_t)TILE_SZ;
        int16_t r1 = (b.y + 3) / (int16_t)TILE_SZ;
        bool hitWall = false;
        for (int16_t r = r0; r <= r1; r++) {
            for (int16_t c = c0; c <= c1; c++) {
                uint8_t t = s_map[r][c];
                if (t == TILE_BRICK) {
                    s_map[r][c] = TILE_EMPTY;
                    drawTile((uint8_t)c, (uint8_t)r);
                    hitWall = true;
                } else if (t == TILE_STEEL) {
                    hitWall = true;
                } else if (t == TILE_BASE) {
                    s_map[r][c] = TILE_BASE_DEAD;
                    drawTile((uint8_t)c, (uint8_t)r);
                    spawnExplosion((int16_t)(c * TILE_SZ + 8), (int16_t)(r * TILE_SZ + 8), true);
                    hitWall = true;
                    s_state = GS_GAMEOVER;
                    s_stateChangeMs = nowMs;
                    if (s_score > s_hiScore) s_hiScore = s_score;
                    drawOverlayBanner("GAME OVER", "HQ DESTROYED!", "PRESS PLAY TO RETRY", COL_CORAL);
                }
            }
        }
        if (hitWall) {
            spawnExplosion(b.x + 2, b.y + 2, false);
            b.active = false;
            continue;
        }

        // 子弹互撞抵消
        bool hitBullet = false;
        for (uint8_t j = (uint8_t)(i + 1); j < MAX_BULLETS; j++) {
            if (!s_bullets[j].active || s_bullets[j].fromPlayer == b.fromPlayer) continue;
            if (rectsOverlap(b.x, b.y, 4, 4, s_bullets[j].x, s_bullets[j].y, 4, 4)) {
                s_bullets[j].active = false;
                b.active = false;
                hitBullet = true;
                break;
            }
        }
        if (hitBullet) continue;

        // 玩家炮弹击中敌坦
        if (b.fromPlayer) {
            for (uint8_t e = 0; e < MAX_ENEMIES; e++) {
                if (!s_enemies[e].alive) continue;
                if (rectsOverlap(b.x, b.y, 4, 4, s_enemies[e].x, s_enemies[e].y, TILE_SZ, TILE_SZ)) {
                    b.active = false;
                    if (s_enemies[e].hp > 1) {
                        s_enemies[e].hp--;
                        spawnExplosion(b.x + 2, b.y + 2, false);
                    } else {
                        s_enemies[e].alive = false;
                        spawnExplosion(s_enemies[e].x + 8, s_enemies[e].y + 8, true);
                        uint16_t pts = (s_enemies[e].kind == EK_HEAVY) ? 300 : ((s_enemies[e].kind == EK_FAST) ? 200 : 100);
                        s_score = (uint16_t)(s_score + pts);
                        if (s_score > s_hiScore) s_hiScore = s_score;
                        if (s_enemiesLeft > 0) s_enemiesLeft--;
                        s_hudDirty = true;
                    }
                    break;
                }
            }
        } else {
            // 敌方炮弹击中玩家
            if (s_player.alive && ((int32_t)(nowMs - s_player.shieldUntilMs) >= 0)) {
                if (rectsOverlap(b.x, b.y, 4, 4, s_player.x, s_player.y, TILE_SZ, TILE_SZ)) {
                    b.active = false;
                    spawnExplosion(s_player.x + 8, s_player.y + 8, true);
                    if (s_lives > 1) {
                        s_lives--;
                        redrawTilesUnderRect(s_player.x, s_player.y, TILE_SZ, TILE_SZ);
                        respawnPlayer(nowMs);
                    } else {
                        s_lives = 0;
                        s_player.alive = false;
                        s_state = GS_GAMEOVER;
                        s_stateChangeMs = nowMs;
                        drawOverlayBanner("GAME OVER", "NO LIVES LEFT", "PRESS PLAY TO RETRY", COL_CORAL);
                    }
                    s_hudDirty = true;
                }
            }
        }
    }
}

static void renderFrame(uint32_t nowMs) {
    // 1. 擦除上一帧的移动/消失实体（空地走局部填黑快路径，避免整块重绘 16x16 砖墙）
    if (s_player.wasAlive && (!s_player.alive || s_player.x != s_player.prevX || s_player.y != s_player.prevY)) {
        eraseRectFast(s_player.prevX, s_player.prevY, TILE_SZ, TILE_SZ);
    }
    for (uint8_t i = 0; i < MAX_ENEMIES; i++) {
        Tank& e = s_enemies[i];
        if (e.wasAlive && (!e.alive || e.x != e.prevX || e.y != e.prevY)) {
            eraseRectFast(e.prevX, e.prevY, TILE_SZ, TILE_SZ);
        }
    }
    for (uint8_t i = 0; i < MAX_BULLETS; i++) {
        Bullet& b = s_bullets[i];
        if (b.wasActive) {
            eraseRectFast(b.prevX, b.prevY, 4, 4);
        }
    }

    // 2. 更新并擦除旧爆炸帧
    for (uint8_t i = 0; i < MAX_EXPLOSIONS; i++) {
        Explosion& ex = s_explosions[i];
        if (!ex.active) continue;
        int16_t maxR = ex.big ? 16 : 9;
        eraseRectFast((int16_t)(ex.x - maxR), (int16_t)(ex.y - maxR), (int16_t)(maxR * 2), (int16_t)(maxR * 2));
        ex.frame++;
        if (ex.frame >= 6) {
            ex.active = false;
        }
    }

    // 3. 绘制所有存活坦克、子弹、草丛遮罩与爆炸
    drawTankSprite(s_player, true, nowMs);
    if (s_player.alive) redrawBushesOverRect(s_player.x, s_player.y, TILE_SZ, TILE_SZ);
    s_player.prevX    = s_player.x;
    s_player.prevY    = s_player.y;
    s_player.wasAlive = s_player.alive;

    for (uint8_t i = 0; i < MAX_ENEMIES; i++) {
        Tank& e = s_enemies[i];
        drawTankSprite(e, false, nowMs);
        if (e.alive) redrawBushesOverRect(e.x, e.y, TILE_SZ, TILE_SZ);
        e.prevX    = e.x;
        e.prevY    = e.y;
        e.wasAlive = e.alive;
    }

    for (uint8_t i = 0; i < MAX_BULLETS; i++) {
        Bullet& b = s_bullets[i];
        drawBulletSprite(b);
        b.prevX     = b.x;
        b.prevY     = b.y;
        b.wasActive = b.active;
    }

    for (uint8_t i = 0; i < MAX_EXPLOSIONS; i++) {
        drawExplosionSprite(s_explosions[i]);
    }

    if (s_hudDirty) {
        drawHudDynamic();
        s_hudDirty = false;
    }
}

} // namespace

void tankBattleInit() {
    s_state   = GS_TITLE;
    s_stage   = 1;
    s_score   = 0;
    s_hiScore = 0;
    s_lives   = 3;
    s_hudDirty = true;
}

void tankBattleEnter(uint32_t nowMs) {
    s_rng ^= (nowMs * 2654435761UL) | 1UL;
    s_state = GS_TITLE;
    s_score = 0;
    s_lives = 3;
    loadStage(1, nowMs);
    s_lastTickMs = nowMs;
}

void tankBattleDrawStatic() {
    drawFullField();
    drawHudStatic();
    drawHudDynamic();
    s_hudDirty = false;

    if (s_state == GS_TITLE) {
        drawTankSprite(s_player, true, 0);
        drawOverlayBanner("TANK BATTLE", "PRESS [PLAY] TO START", "DIR:MOVE  BACK:FIRE", COLOR_YELLOW);
    } else if (s_state == GS_PAUSED) {
        drawOverlayBanner("PAUSED", "PRESS [PLAY] RESUME", "K1:RESET  WK_UP:PAGE", COLOR_CYAN);
    } else if (s_state == GS_STAGE_CLEAR) {
        drawOverlayBanner("STAGE CLEAR!", "WELL DONE COMMANDER", "PRESS [PLAY] NEXT", COL_MINT);
    } else if (s_state == GS_GAMEOVER) {
        drawOverlayBanner("GAME OVER", "PRESS [PLAY] RETRY", "K1:RESET  WK_UP:PAGE", COL_CORAL);
    }
}

bool tankBattleHandlesNavKeys() {
    return s_state == GS_PLAYING;
}

bool tankBattleTick(uint32_t nowMs) {
    if (s_state != GS_PLAYING) return false;
    if ((uint32_t)(nowMs - s_lastTickMs) < TICK_MS) return false;
    s_lastTickMs = nowMs;

    trySpawnEnemy(nowMs);
    stepPlayer(nowMs);
    stepEnemies(nowMs);
    stepBullets(nowMs);

    if (s_state != GS_PLAYING) {
        if (s_hudDirty) {
            drawHudDynamic();
            s_hudDirty = false;
        }
        return true;
    }

    renderFrame(nowMs);

    // 过关判定
    if (s_enemiesLeft == 0) {
        s_state = GS_STAGE_CLEAR;
        s_stateChangeMs = nowMs;
        char sub[28];
        snprintf(sub, sizeof(sub), "SCORE %u  HI %u", (unsigned)s_score, (unsigned)s_hiScore);
        drawOverlayBanner("STAGE CLEAR!", sub, "PRESS [PLAY] NEXT", COL_MINT);
    }
    return true;
}

void tankBattleOnIr(const ir_nec::IrEvent& ev, uint32_t nowMs) {
    // 方向键支持首帧与连发帧，遥控器左旋 90° 横握映射：
    //   RIGHT -> 上, LEFT -> 下, UP -> 左, DOWN -> 右
    if (s_state == GS_PLAYING) {
        switch (ev.key) {
            case ir_nec::KEY_RIGHT:
                s_inputDir      = DIR_UP;
                s_moveHoldUntil = nowMs + MOVE_HOLD_MS;
                return;
            case ir_nec::KEY_LEFT:
                s_inputDir      = DIR_DOWN;
                s_moveHoldUntil = nowMs + MOVE_HOLD_MS;
                return;
            case ir_nec::KEY_UP:
                s_inputDir      = DIR_LEFT;
                s_moveHoldUntil = nowMs + MOVE_HOLD_MS;
                return;
            case ir_nec::KEY_DOWN:
                s_inputDir      = DIR_RIGHT;
                s_moveHoldUntil = nowMs + MOVE_HOLD_MS;
                return;
            case ir_nec::KEY_BACK:
            case ir_nec::KEY_DELETE:
            case ir_nec::KEY_8:
                if (s_player.alive && ((uint32_t)(nowMs - s_lastFireMs) >= PLAYER_FIRE_CD_MS)) {
                    s_lastFireMs = nowMs;
                    fireBullet(s_player, true);
                }
                return;
            default:
                break;
        }
    }

    // PLAY 键仅响应首帧（防长按快速来回切换暂停）
    if (ev.isRepeat) return;

    if (ev.key == ir_nec::KEY_PLAY) {
        tankBattleOnBoardKey0(nowMs);
    }
}

void tankBattleOnBoardKey0(uint32_t nowMs) {
    if (s_state == GS_TITLE || s_state == GS_GAMEOVER) {
        startNewGame(nowMs);
    } else if (s_state == GS_PLAYING) {
        s_state = GS_PAUSED;
        s_moveHoldUntil = 0;
        drawOverlayBanner("PAUSED", "PRESS [PLAY] RESUME", "K1:RESET  WK_UP:PAGE", COLOR_CYAN);
    } else if (s_state == GS_PAUSED) {
        s_state = GS_PLAYING;
        s_lastTickMs = nowMs;
        drawFullField();
        s_player.wasAlive = false;
        for (uint8_t i = 0; i < MAX_ENEMIES; i++) s_enemies[i].wasAlive = false;
        for (uint8_t i = 0; i < MAX_BULLETS; i++) s_bullets[i].wasActive = false;
        renderFrame(nowMs);
    } else if (s_state == GS_STAGE_CLEAR) {
        s_state = GS_PLAYING;
        loadStage((uint8_t)(s_stage + 1U), nowMs);
        drawFullField();
        drawHudDynamic();
        s_hudDirty = false;
    }
}

bool tankBattleOnTouch(int16_t x, int16_t y, uint32_t nowMs) {
    // 点击右下角 RESTART 区域重新开始
    if (x >= (int16_t)HUD_X && y >= 192) {
        startNewGame(nowMs);
        return true;
    }
    // 非进行态点击战场区域开始/继续/下一关
    if (x < (int16_t)HUD_X && s_state != GS_PLAYING) {
        tankBattleOnBoardKey0(nowMs);
        return true;
    }
    return false;
}
