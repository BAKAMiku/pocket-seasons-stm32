#include "../src/tetris_core.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

using namespace tetris;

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

static void testInitialAndStartState() {
    TetrisGame g;
    g.init(12345UL);
    EXPECT_EQ(g.state(), GS_TITLE);
    EXPECT_EQ(g.score(), 0);
    EXPECT_EQ(g.lines(), 0);
    EXPECT_EQ(g.level(), 1);

    g.start(1000UL);
    EXPECT_EQ(g.state(), GS_PLAYING);
    EXPECT_EQ(g.score(), 0);
    EXPECT_EQ(g.level(), 1);

    uint8_t grid[BOARD_H][BOARD_W];
    g.buildDisplayGrid(grid);

    int activeCount = 0;
    int ghostCount = 0;
    for (uint8_t r = 0; r < BOARD_H; r++) {
        for (uint8_t c = 0; c < BOARD_W; c++) {
            if (grid[r][c] >= 1 && grid[r][c] <= PIECE_COUNT) activeCount++;
            else if (grid[r][c] >= CELL_GHOST_BASE && grid[r][c] < CELL_GHOST_BASE + PIECE_COUNT) ghostCount++;
        }
    }
    EXPECT_EQ(activeCount, 4);
    EXPECT_EQ(ghostCount, 4);
}

static void testMovementWallKickAndBounds() {
    TetrisGame g;
    g.init(777UL);
    g.start(1000UL);

    // 强制注入竖直 I 块贴左墙，验证左移阻挡与旋转踢墙
    g.forceCurrentPieceForTest(KIND_I, -2, 5, 1); // rot=1 的单元格在 dx=2 -> x=0
    EXPECT_TRUE(!g.moveLeft(1010UL));
    EXPECT_EQ(g.currentPiece().x, -2);

    // 贴左墙顺时针旋转：rot 2 需要 dx=0..3，会通过踢墙向右推到 x=0
    EXPECT_TRUE(g.rotateCW(1020UL));
    EXPECT_EQ(g.currentPiece().rot, 2);
    EXPECT_EQ(g.currentPiece().x, 0);

    // 验证右边边界不能越界
    g.forceCurrentPieceForTest(KIND_O, 7, 5, 0); // O 占据 dx=1,2 -> x=8,9
    EXPECT_TRUE(!g.moveRight(1030UL));
    EXPECT_EQ(g.currentPiece().x, 7);
}

static void testLineClearScoringAndLevelUp() {
    TetrisGame g;
    g.init(999UL);
    g.start(1000UL);

    // 填满底部 4 行除了 col=0..3 留给横置 I 块（直接硬降形成 Tetris 4 消）
    for (uint8_t r = 16; r < 20; r++) {
        for (uint8_t c = 0; c < BOARD_W; c++) {
            if (r == 19 && c < 4) {
                g.setCellForTest(r, c, 0);
            } else if (r == 19) {
                g.setCellForTest(r, c, 1);
            }
        }
    }
    // 测单行消行 + 硬降计分
    g.forceCurrentPieceForTest(KIND_I, 0, 0, 0); // dx=0..3, dy=1 -> gy=1, ghostY=18 -> drop 18 rows = 36 pts
    EXPECT_TRUE(g.hardDrop(1100UL));
    EXPECT_TRUE(g.isClearing());

    // 消行闪白阶段结束前应保持 clearing 状态
    EXPECT_TRUE(!g.tick(1150UL));
    EXPECT_TRUE(g.isClearing());

    // 超过 CLEAR_FLASH_MS (110ms) 后完成塌缩并加分：36 + 100*1 = 136
    EXPECT_TRUE(g.tick(1220UL));
    EXPECT_TRUE(!g.isClearing());
    EXPECT_EQ(g.lines(), 1);
    EXPECT_EQ(g.score(), 136);
    EXPECT_EQ(g.level(), 1);

    // 再测试 4 行连消 + 升至 Level 2（累计 10 行）
    for (uint8_t r = 16; r < 20; r++) {
        for (uint8_t c = 0; c < BOARD_W; c++) {
            g.setCellForTest(r, c, (c == 2) ? 0 : 2);
        }
    }
    g.forceCurrentPieceForTest(KIND_I, 0, 0, 1); // rot=1 在 dx=2, dy=0..3 -> 竖直 I 填满 col=2 的 16..19 行
    EXPECT_TRUE(g.hardDrop(2000UL));
    EXPECT_TRUE(g.tick(2150UL));
    EXPECT_EQ(g.lines(), 5);
    // 136 + 16*2 + 800*1 = 968
    EXPECT_EQ(g.score(), 968);

    // 再铺 5 行分别测试升级到 Lv2 与速度加快
    for (uint8_t k = 0; k < 5; k++) {
        for (uint8_t c = 0; c < BOARD_W; c++) {
            g.setCellForTest(19, c, (c < 4) ? 0 : 3);
        }
        g.forceCurrentPieceForTest(KIND_I, 0, 17, 0);
        EXPECT_TRUE(g.hardDrop((uint32_t)(3000 + k * 200)));
        EXPECT_TRUE(g.tick((uint32_t)(3150 + k * 200)));
    }
    EXPECT_EQ(g.lines(), 10);
    EXPECT_EQ(g.level(), 2);
    EXPECT_TRUE(levelDropIntervalMs(2) < levelDropIntervalMs(1));
    EXPECT_TRUE(levelDropIntervalMs(15) >= 100);
}

static void testPauseResumeAndGameOver() {
    TetrisGame g;
    g.init(42UL);
    g.start(1000UL);

    g.togglePause(1200UL);
    EXPECT_EQ(g.state(), GS_PAUSED);
    EXPECT_TRUE(!g.moveLeft(1300UL));
    EXPECT_TRUE(!g.tick(5000UL));

    g.togglePause(5100UL);
    EXPECT_EQ(g.state(), GS_PLAYING);

    // 堵死顶部生成区（留一列空隙防整行消除），硬降后新块无法生成触发 GAME OVER，并保留 highScore
    for (uint8_t r = 0; r < 3; r++) {
        for (uint8_t c = 0; c < BOARD_W - 1; c++) {
            g.setCellForTest(r, c, 4);
        }
    }
    g.forceCurrentPieceForTest(KIND_O, 3, 17, 0);
    EXPECT_TRUE(g.hardDrop(5200UL));
    EXPECT_EQ(g.state(), GS_GAMEOVER);
    EXPECT_TRUE(g.highScore() >= g.score());
    EXPECT_TRUE(g.highScore() > 0);

    // 重开后清空棋盘但保留 highScore
    uint32_t best = g.highScore();
    g.start(6000UL);
    EXPECT_EQ(g.state(), GS_PLAYING);
    EXPECT_EQ(g.score(), 0);
    EXPECT_EQ(g.highScore(), best);
}

int main() {
    testInitialAndStartState();
    testMovementWallKickAndBounds();
    testLineClearScoringAndLevelUp();
    testPauseResumeAndGameOver();

    if (g_failures == 0) {
        printf("PASS: all 4 Tetris core unit tests passed.\n");
        return 0;
    }
    fprintf(stderr, "FAIL: %d assertion(s) failed.\n", g_failures);
    return 1;
}
