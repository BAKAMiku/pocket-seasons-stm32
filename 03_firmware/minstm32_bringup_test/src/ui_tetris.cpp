/**
 * 正点原子 MiniSTM32 (320x240 ILI9341) — P8: 俄罗斯方块 (Tetris)
 *
 * 布局（y=0..223，底部 16px 保留共享 MCU 状态栏）：
 *   - 左侧 HUD [0..101, 0..223]   : 标题、SCORE、BEST、LINES、LEVEL 进度条、状态徽章
 *   - 中央棋盘 [103..218, 0..223] : 10x20 标准棋盘（每格 11x11 px，总 110x220 px）
 *   - 右侧 HUD [220..319, 0..223] : NEXT 方块预览、遥控器键位提示、触控 PLAY / NEW 按钮
 *
 * 渲染优化：
 *   - 维护 20x10 的已渲染快照 s_renderedGrid，仅重绘发生变化的局部脏单元格，
 *     无变化帧直接跳过刷新，待机/下落期间 CPU 占用极低且零闪烁。
 */

#include "ui_tetris.h"
#include "lcd_driver.h"
#include "tetris_core.h"

#include <stdio.h>
#include <string.h>

namespace {

constexpr uint16_t FIELD_X      = 106;
constexpr uint16_t FIELD_Y      = 2;
constexpr uint16_t CELL_SZ      = 11;
constexpr uint16_t FIELD_W_PX   = tetris::BOARD_W * CELL_SZ; // 110
constexpr uint16_t FIELD_H_PX   = tetris::BOARD_H * CELL_SZ; // 220

constexpr uint16_t PANEL_BG     = 0x10C5;
constexpr uint16_t CARD_BG      = 0x1927;
constexpr uint16_t CARD_BORDER  = 0x31E9;
constexpr uint16_t WELL_BG      = 0x0841;
constexpr uint16_t WELL_DOT     = 0x18E3;
constexpr uint16_t FRAME_OUT    = 0x4A69;
constexpr uint16_t FRAME_IN     = 0x05BF;
constexpr uint16_t COL_MUTED    = 0x8C71;
constexpr uint16_t COL_MINT     = 0x07EC;
constexpr uint16_t COL_CORAL    = 0xF986;

// 7 种方块配色：{ 主体色, 高光亮边, 阴影暗边, 幽灵框色 }
struct PieceColors {
    uint16_t body;
    uint16_t hi;
    uint16_t dark;
    uint16_t ghost;
};

constexpr PieceColors PIECE_PALETTE[tetris::PIECE_COUNT] = {
    { 0x07FF, 0xAFFF, 0x0453, 0x0333 }, // I: 青色
    { 0xFFE0, 0xFFF2, 0x94A0, 0x4A40 }, // O: 金黄
    { 0xD01F, 0xF4DF, 0x7012, 0x480A }, // T: 紫红
    { 0x07E4, 0x9FF3, 0x0442, 0x0321 }, // S: 翠绿
    { 0xF986, 0xFCD2, 0x9882, 0x5041 }, // Z: 珊瑚红
    { 0x2C7F, 0x8E7F, 0x1232, 0x0931 }, // J: 钴蓝
    { 0xFD20, 0xFEB0, 0x9300, 0x5180 }, // L: 橙色
};

constexpr uint32_t IR_HORIZ_REPEAT_MS = 105UL;
constexpr uint32_t IR_SOFT_REPEAT_MS  = 80UL;

static tetris::TetrisGame    s_game;
static ir_nec::RepeatThrottle s_horizThrottle;
static ir_nec::RepeatThrottle s_downThrottle;

static uint8_t s_renderedGrid[tetris::BOARD_H][tetris::BOARD_W];
static bool    s_overlayVisible = false;
static bool    s_hudDirty       = true;

static uint32_t          s_lastScore   = 0xFFFFFFFFUL;
static uint32_t          s_lastBest    = 0xFFFFFFFFUL;
static uint16_t          s_lastLines   = 0xFFFFU;
static uint8_t           s_lastLevel   = 0xFFU;
static tetris::PieceKind s_lastNext    = tetris::KIND_I;
static bool              s_hasLastNext = false;
static tetris::GameState s_lastState   = tetris::GS_TITLE;
static bool              s_hasLastSt   = false;

static void drawBlock11(uint16_t px, uint16_t py, uint16_t sz, uint8_t kind) {
    if (kind >= tetris::PIECE_COUNT) kind = 0;
    const PieceColors& c = PIECE_PALETTE[kind];

    lcdFillRect(px, py, sz, sz, c.body);
    lcdDrawHLine(px, py, sz, c.hi);
    lcdDrawVLine(px, py, sz, c.hi);
    lcdDrawHLine(px, (uint16_t)(py + sz - 1), sz, c.dark);
    lcdDrawVLine((uint16_t)(px + sz - 1), py, sz, c.dark);
    if (sz >= 8) {
        lcdFillRect((uint16_t)(px + 2), (uint16_t)(py + 2), 2, 2, c.hi);
    }
}

static void drawBoardCell(uint8_t row, uint8_t col, uint8_t cellVal) {
    uint16_t px = (uint16_t)(FIELD_X + (uint16_t)col * CELL_SZ);
    uint16_t py = (uint16_t)(FIELD_Y + (uint16_t)row * CELL_SZ);

    if (cellVal == tetris::CELL_EMPTY) {
        lcdFillRect(px, py, CELL_SZ, CELL_SZ, WELL_BG);
        lcdFillRect((uint16_t)(px + 5), (uint16_t)(py + 5), 1, 1, WELL_DOT);
    } else if (cellVal >= 1U && cellVal <= tetris::PIECE_COUNT) {
        drawBlock11(px, py, CELL_SZ, (uint8_t)(cellVal - 1U));
    } else if (cellVal >= tetris::CELL_GHOST_BASE &&
               cellVal < (tetris::CELL_GHOST_BASE + tetris::PIECE_COUNT)) {
        uint8_t k = (uint8_t)(cellVal - tetris::CELL_GHOST_BASE);
        lcdFillRect(px, py, CELL_SZ, CELL_SZ, WELL_BG);
        lcdDrawRect((uint16_t)(px + 1), (uint16_t)(py + 1), CELL_SZ - 2, CELL_SZ - 2, PIECE_PALETTE[k].ghost);
    } else if (cellVal == tetris::CELL_FLASH) {
        lcdFillRect(px, py, CELL_SZ, CELL_SZ, COLOR_WHITE);
        lcdFillRect((uint16_t)(px + 2), (uint16_t)(py + 2), CELL_SZ - 4, CELL_SZ - 4, COLOR_CYAN);
    }
}

static void syncDirtyBoardCells() {
    uint8_t nextGrid[tetris::BOARD_H][tetris::BOARD_W];
    s_game.buildDisplayGrid(nextGrid);

    for (uint8_t r = 0; r < tetris::BOARD_H; r++) {
        for (uint8_t c = 0; c < tetris::BOARD_W; c++) {
            if (nextGrid[r][c] != s_renderedGrid[r][c]) {
                drawBoardCell(r, c, nextGrid[r][c]);
                s_renderedGrid[r][c] = nextGrid[r][c];
            }
        }
    }
}

static void drawNextPreview(tetris::PieceKind kind) {
    // 预览框内部 [232..307, 20..69] (76 x 50)
    lcdFillRect(232, 20, 76, 50, WELL_BG);

    int8_t dx[4], dy[4];
    tetris::getPieceCells(kind, 0, dx, dy);

    int8_t minX = 4, maxX = -1, minY = 4, maxY = -1;
    for (uint8_t i = 0; i < 4; i++) {
        if (dx[i] < minX) minX = dx[i];
        if (dx[i] > maxX) maxX = dx[i];
        if (dy[i] < minY) minY = dy[i];
        if (dy[i] > maxY) maxY = dy[i];
    }

    constexpr uint16_t PRE_SZ = 11;
    uint16_t pw = (uint16_t)((maxX - minX + 1) * (int8_t)PRE_SZ);
    uint16_t ph = (uint16_t)((maxY - minY + 1) * (int8_t)PRE_SZ);
    uint16_t ox = (uint16_t)(232 + (76 - pw) / 2);
    uint16_t oy = (uint16_t)(20 + (50 - ph) / 2);

    uint8_t k = static_cast<uint8_t>(kind);
    for (uint8_t i = 0; i < 4; i++) {
        uint16_t bx = (uint16_t)(ox + (uint16_t)(dx[i] - minX) * PRE_SZ);
        uint16_t by = (uint16_t)(oy + (uint16_t)(dy[i] - minY) * PRE_SZ);
        drawBlock11(bx, by, PRE_SZ, k);
    }
}

static void drawLeftPanelStatic() {
    lcdFillRect(0, 0, 102, 224, PANEL_BG);

    // 标题卡
    lcdFillRect(5, 4, 92, 34, CARD_BG);
    lcdDrawRect(5, 4, 92, 34, CARD_BORDER);
    lcdDrawText(15, 8, "TETRIS", COLOR_CYAN, CARD_BG, 2, 6);
    lcdDrawText(24, 26, "P8 ARCADE", COLOR_YELLOW, CARD_BG, 1, 9);

    // 统计卡
    lcdFillRect(5, 42, 92, 149, CARD_BG);
    lcdDrawRect(5, 42, 92, 149, CARD_BORDER);

    lcdDrawText(11, 46, "SCORE", COL_MUTED, CARD_BG, 1, 6);
    lcdDrawHLine(10, 76, 82, CARD_BORDER);

    lcdDrawText(11, 80, "BEST", COL_MUTED, CARD_BG, 1, 6);
    lcdDrawHLine(10, 103, 82, CARD_BORDER);

    lcdDrawText(11, 107, "LINES", COL_MUTED, CARD_BG, 1, 6);
    lcdDrawHLine(10, 136, 82, CARD_BORDER);

    lcdDrawText(11, 140, "LEVEL", COL_MUTED, CARD_BG, 1, 6);
    lcdDrawRect(11, 169, 80, 7, CARD_BORDER);
}

static void drawRightPanelStatic() {
    lcdFillRect(220, 0, 100, 224, PANEL_BG);

    // NEXT 预览卡
    lcdFillRect(224, 4, 92, 72, CARD_BG);
    lcdDrawRect(224, 4, 92, 72, CARD_BORDER);
    lcdDrawText(258, 8, "NEXT", COL_MUTED, CARD_BG, 1, 4);
    lcdDrawRect(231, 19, 78, 52, CARD_BORDER);
    lcdFillRect(232, 20, 76, 50, WELL_BG);

    // 按键指南卡
    lcdFillRect(224, 80, 92, 108, CARD_BG);
    lcdDrawRect(224, 80, 92, 108, CARD_BORDER);
    lcdDrawText(246, 84, "CONTROLS", COLOR_CYAN, CARD_BG, 1, 0);
    lcdDrawHLine(229, 94, 82, CARD_BORDER);
    lcdDrawText(229, 98,  "PLAY: GO/P",  COL_MINT,     CARD_BG, 1, 0);
    lcdDrawText(229, 110, "U/D:  MOVE",  COLOR_WHITE,  CARD_BG, 1, 0);
    lcdDrawText(229, 122, "RGT:  ROT",   COLOR_WHITE,  CARD_BG, 1, 0);
    lcdDrawText(229, 134, "LFT:  SOFT",  COLOR_WHITE,  CARD_BG, 1, 0);
    lcdDrawText(229, 146, "BCK/8:DROP",  COLOR_YELLOW, CARD_BG, 1, 0);
    lcdDrawText(229, 158, "DEL:  RST",   COL_CORAL,    CARD_BG, 1, 0);
    lcdDrawText(229, 172, "K0:P  K1:R",  COL_MUTED,    CARD_BG, 1, 0);

    // 底部双触控按钮: PLAY/PAUSE & NEW
    lcdFillRect(272, 194, 44, 24, CARD_BG);
    lcdDrawRect(272, 194, 44, 24, COL_CORAL);
    lcdDrawText(285, 202, "NEW", COL_CORAL, CARD_BG, 1, 0);
}

static void drawPlayfieldFrame() {
    lcdDrawRect(103, 0, 116, 224, FRAME_OUT);
    lcdDrawRect(104, 1, 114, 222, FRAME_IN);
    // 1px 内侧黑边
    lcdDrawVLine(105, 2, 220, COLOR_BLACK);
    lcdDrawVLine(216, 2, 220, COLOR_BLACK);
    lcdFillRect(102, 0, 1, 224, COLOR_BLACK);
    lcdFillRect(219, 0, 1, 224, COLOR_BLACK);
}

static void updateHudDynamic() {
    char buf[16];
    uint32_t sc = s_game.score();
    uint32_t hi = s_game.highScore();
    uint16_t ln = s_game.lines();
    uint8_t  lv = s_game.level();
    tetris::PieceKind nk = s_game.nextKind();
    tetris::GameState st = s_game.state();

    if (sc != s_lastScore) {
        s_lastScore = sc;
        uint32_t disp = (sc > 999999UL) ? 999999UL : sc;
        snprintf(buf, sizeof(buf), "%06lu", (unsigned long)disp);
        lcdDrawText(15, 57, buf, COLOR_WHITE, CARD_BG, 2, 6);
    }

    if (hi != s_lastBest) {
        s_lastBest = hi;
        uint32_t disp = (hi > 999999UL) ? 999999UL : hi;
        snprintf(buf, sizeof(buf), "%06lu", (unsigned long)disp);
        lcdDrawText(33, 91, buf, COLOR_YELLOW, CARD_BG, 1, 6);
    }

    if (ln != s_lastLines) {
        s_lastLines = ln;
        snprintf(buf, sizeof(buf), "%4u", (unsigned)ln);
        lcdDrawText(27, 118, buf, COL_MINT, CARD_BG, 2, 4);

        // 通往下一等级的 10 行进度条
        uint8_t prog = (uint8_t)(ln % 10U);
        uint16_t fw = (uint16_t)((prog * 78U) / 10U);
        if (fw > 0) lcdFillRect(12, 170, fw, 5, COLOR_CYAN);
        if (fw < 78U) lcdFillRect((uint16_t)(12 + fw), 170, (uint16_t)(78U - fw), 5, WELL_BG);
    }

    if (lv != s_lastLevel) {
        s_lastLevel = lv;
        snprintf(buf, sizeof(buf), "%02u", (unsigned)lv);
        lcdDrawText(39, 150, buf, COLOR_ORANGE, CARD_BG, 2, 2);

        uint32_t iv = tetris::levelDropIntervalMs(lv);
        snprintf(buf, sizeof(buf), "SPD %3lums", (unsigned long)iv);
        lcdDrawText(15, 180, buf, COL_MUTED, CARD_BG, 1, 10);
    }

    if (!s_hasLastNext || nk != s_lastNext) {
        s_lastNext    = nk;
        s_hasLastNext = true;
        drawNextPreview(nk);
    }

    if (!s_hasLastSt || st != s_lastState) {
        s_lastState = st;
        s_hasLastSt = true;

        const char* label = "READY";
        uint16_t col = COLOR_YELLOW;
        const char* btn = "GO";
        if (st == tetris::GS_PLAYING) {
            label = "PLAYING";
            col   = COL_MINT;
            btn   = "PAUSE";
        } else if (st == tetris::GS_PAUSED) {
            label = "PAUSED";
            col   = COLOR_CYAN;
            btn   = "CONT";
        } else if (st == tetris::GS_GAMEOVER) {
            label = "GAME OVER";
            col   = COL_CORAL;
            btn   = "RETRY";
        }

        // 左侧状态徽章（背景已整块填充，maxCols=0 避免空格越界擦除边框）
        lcdFillRect(5, 195, 92, 23, CARD_BG);
        lcdDrawRect(5, 195, 92, 23, col);
        uint16_t tw = (uint16_t)(strlen(label) * 6U);
        uint16_t tx = (uint16_t)(5U + (92U - tw) / 2U);
        lcdDrawText(tx, 203, label, col, CARD_BG, 1, 0);

        // 右下角 PLAY/PAUSE 触控按钮（背景已整块填充，maxCols=0 避免擦除右侧 NEW 按钮边框）
        lcdFillRect(224, 194, 44, 24, CARD_BG);
        lcdDrawRect(224, 194, 44, 24, col);
        uint16_t bw = (uint16_t)(strlen(btn) * 6U);
        uint16_t bx = (uint16_t)(224U + (44U - bw) / 2U);
        lcdDrawText(bx, 202, btn, col, CARD_BG, 1, 0);
    }
}

static void drawOverlayBanner(const char* title, const char* sub1, const char* sub2, uint16_t accent) {
    constexpr uint16_t OX = 80;
    constexpr uint16_t OY = 72;
    constexpr uint16_t OW = 160;
    constexpr uint16_t OH = 78;
    constexpr uint16_t INNER_X = OX + 4;
    constexpr uint16_t INNER_W = OW - 8; // 152 px (fits up to 25 chars at scale=1)

    lcdFillRect(OX, OY, OW, OH, 0x0842);
    lcdDrawRect(OX, OY, OW, OH, accent);
    lcdDrawRect(OX + 2, OY + 2, OW - 4, OH - 4, CARD_BORDER);

    // 重要：背景已完整填充，必须传 maxCols=0，否则 scale=2 时空格填充会越界到 LCD 右侧形成黑色横条带
    size_t tlen = strlen(title);
    uint8_t scale = (tlen <= 9U) ? 2U : 1U;
    uint16_t tw = (uint16_t)(tlen * 6U * scale);
    uint16_t tx = (tw < INNER_W) ? (uint16_t)(INNER_X + (INNER_W - tw) / 2U) : INNER_X;
    lcdDrawText(tx, OY + 12, title, accent, 0x0842, scale, 0);

    if (sub1 && sub1[0]) {
        uint16_t w1 = (uint16_t)(strlen(sub1) * 6U);
        uint16_t x1 = (w1 < INNER_W) ? (uint16_t)(INNER_X + (INNER_W - w1) / 2U) : INNER_X;
        lcdDrawText(x1, OY + 40, sub1, COLOR_WHITE, 0x0842, 1, 0);
    }
    if (sub2 && sub2[0]) {
        uint16_t w2 = (uint16_t)(strlen(sub2) * 6U);
        uint16_t x2 = (w2 < INNER_W) ? (uint16_t)(INNER_X + (INNER_W - w2) / 2U) : INNER_X;
        lcdDrawText(x2, OY + 56, sub2, COL_MUTED, 0x0842, 1, 0);
    }
    s_overlayVisible = true;
}

static void drawStateOverlayIfNeeded() {
    tetris::GameState st = s_game.state();
    if (st == tetris::GS_TITLE) {
        drawOverlayBanner("TETRIS", "PRESS [PLAY] TO START", "1-7 / WK_UP: PAGES", COLOR_YELLOW);
    } else if (st == tetris::GS_PAUSED) {
        drawOverlayBanner("PAUSED", "PRESS [PLAY] RESUME", "DEL / NEW TO RESTART", COLOR_CYAN);
    } else if (st == tetris::GS_GAMEOVER) {
        char sub[28];
        snprintf(sub, sizeof(sub), "SCORE %lu  LINES %u",
                 (unsigned long)s_game.score(), (unsigned)s_game.lines());
        drawOverlayBanner("GAME OVER", sub, "PRESS [PLAY] RETRY", COL_CORAL);
    } else {
        s_overlayVisible = false;
    }
}

static void invalidateVisualCache() {
    memset(s_renderedGrid, 0xFF, sizeof(s_renderedGrid));
    s_lastScore   = 0xFFFFFFFFUL;
    s_lastBest    = 0xFFFFFFFFUL;
    s_lastLines   = 0xFFFFU;
    s_lastLevel   = 0xFFU;
    s_hasLastNext = false;
    s_hasLastSt   = false;
    s_hudDirty    = true;
}

static void fullRepaint() {
    invalidateVisualCache();
    drawLeftPanelStatic();
    drawPlayfieldFrame();
    drawRightPanelStatic();
    syncDirtyBoardCells();
    updateHudDynamic();
    s_hudDirty = false;
    drawStateOverlayIfNeeded();
}

static void commitAfterAction() {
    if (s_overlayVisible && s_game.state() == tetris::GS_PLAYING) {
        fullRepaint();
        return;
    }
    if (s_game.state() == tetris::GS_PLAYING) {
        syncDirtyBoardCells();
    }
    s_hudDirty = true;
    updateHudDynamic();
    s_hudDirty = false;
    if (s_game.state() != tetris::GS_PLAYING) {
        syncDirtyBoardCells();
        drawStateOverlayIfNeeded();
    }
}

static void startOrTogglePlay(uint32_t nowMs) {
    tetris::GameState st = s_game.state();
    if (st == tetris::GS_TITLE || st == tetris::GS_GAMEOVER) {
        s_horizThrottle.reset();
        s_downThrottle.reset();
        s_game.start(nowMs);
        fullRepaint();
    } else {
        s_game.togglePause(nowMs);
        if (s_game.state() == tetris::GS_PLAYING) {
            fullRepaint();
        } else {
            s_hudDirty = true;
            updateHudDynamic();
            s_hudDirty = false;
            drawStateOverlayIfNeeded();
        }
    }
}

static void restartGame(uint32_t nowMs) {
    s_horizThrottle.reset();
    s_downThrottle.reset();
    s_game.start(nowMs);
    fullRepaint();
}

} // namespace

void tetrisInit() {
    s_game.init(0x5A17C391UL);
    s_horizThrottle.reset();
    s_downThrottle.reset();
    s_overlayVisible = false;
    invalidateVisualCache();
}

void tetrisDrawStatic() {
    fullRepaint();
}

bool tetrisTick(uint32_t nowMs) {
    if (s_game.state() != tetris::GS_PLAYING) {
        return false;
    }
    if (!s_game.tick(nowMs)) {
        return false;
    }

    syncDirtyBoardCells();
    updateHudDynamic();
    if (s_game.state() == tetris::GS_GAMEOVER) {
        drawStateOverlayIfNeeded();
    }
    return true;
}

bool tetrisHandlesNavKeys() {
    tetris::GameState st = s_game.state();
    return (st == tetris::GS_PLAYING || st == tetris::GS_PAUSED);
}

void tetrisOnIr(const ir_nec::IrEvent& ev, uint32_t nowMs) {
    // 1. 遥控器逆时针左旋 90° 横握（与 P7 坦克大战一致）：
    //    UP -> 左移, DOWN -> 右移, RIGHT -> 旋转, LEFT -> 软降
    //    左右移动与软降支持长按连发；旋转/硬降/暂停/重开仅响应首帧
    if (s_game.state() == tetris::GS_PLAYING) {
        if (ev.key == ir_nec::KEY_UP) {
            if (s_horizThrottle.shouldTrigger(ev, true, IR_HORIZ_REPEAT_MS)) {
                if (s_game.moveLeft(nowMs)) commitAfterAction();
            }
            return;
        }
        if (ev.key == ir_nec::KEY_DOWN) {
            if (s_horizThrottle.shouldTrigger(ev, true, IR_HORIZ_REPEAT_MS)) {
                if (s_game.moveRight(nowMs)) commitAfterAction();
            }
            return;
        }
        if (ev.key == ir_nec::KEY_LEFT) {
            if (s_downThrottle.shouldTrigger(ev, true, IR_SOFT_REPEAT_MS)) {
                if (s_game.softDrop(nowMs)) commitAfterAction();
            }
            return;
        }
    }

    if (ev.isRepeat) {
        return;
    }

    switch (ev.key) {
        case ir_nec::KEY_PLAY:
            startOrTogglePlay(nowMs);
            break;

        case ir_nec::KEY_RIGHT:
            if (s_game.state() == tetris::GS_PLAYING && s_game.rotateCW(nowMs)) {
                commitAfterAction();
            }
            break;

        case ir_nec::KEY_BACK:
        case ir_nec::KEY_8:
        case ir_nec::KEY_0:
        case ir_nec::KEY_ALIENTEK:
            if (s_game.state() == tetris::GS_PLAYING && s_game.hardDrop(nowMs)) {
                commitAfterAction();
            }
            break;

        case ir_nec::KEY_DELETE:
            restartGame(nowMs);
            break;

        default:
            break;
    }
}

void tetrisOnBoardKey0(uint32_t nowMs) {
    startOrTogglePlay(nowMs);
}

void tetrisOnBoardKey1(uint32_t nowMs) {
    restartGame(nowMs);
}

void tetrisOnLeavePage() {
    if (s_game.state() == tetris::GS_PLAYING) {
        s_game.togglePause(0);
    }
}

void tetrisOnTouch(int16_t x, int16_t y, uint32_t nowMs) {
    // 右下角 NEW 按钮 [272..315, 194..217]
    if (x >= 272 && x <= 316 && y >= 190 && y <= 222) {
        restartGame(nowMs);
        return;
    }
    // 右下角 PLAY/PAUSE 按钮 [224..267, 194..217]
    if (x >= 222 && x <= 269 && y >= 190 && y <= 222) {
        startOrTogglePlay(nowMs);
        return;
    }
    // 点击棋盘区域：在非 PLAYING 状态直接开局/继续/重开
    if (s_game.state() != tetris::GS_PLAYING && x >= 68 && x <= 252 && y >= 40 && y <= 200) {
        startOrTogglePlay(nowMs);
    }
}
