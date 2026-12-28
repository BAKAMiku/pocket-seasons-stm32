#pragma once

#include <stdint.h>

namespace tetris {

constexpr uint8_t BOARD_W = 10;
constexpr uint8_t BOARD_H = 20;
constexpr uint8_t PIECE_COUNT = 7;

enum PieceKind : uint8_t {
    KIND_I = 0,
    KIND_O = 1,
    KIND_T = 2,
    KIND_S = 3,
    KIND_Z = 4,
    KIND_J = 5,
    KIND_L = 6
};

enum GameState : uint8_t {
    GS_TITLE = 0,
    GS_PLAYING,
    GS_PAUSED,
    GS_GAMEOVER
};

// 显示网格单元编码：
//   0      = 空
//   1..7   = 实体方块 (1 + PieceKind)
//   8..14  = 落点幽灵预览 (8 + PieceKind)
//   15     = 消行闪烁高亮
constexpr uint8_t CELL_EMPTY = 0;
constexpr uint8_t CELL_GHOST_BASE = 8;
constexpr uint8_t CELL_FLASH = 15;

struct ActivePiece {
    int8_t    x;
    int8_t    y;
    PieceKind kind;
    uint8_t   rot; // 0..3
};

// 获取指定方块在旋转状态 rot (0..3) 下的 4 个相对坐标 (dx, dy)
void getPieceCells(PieceKind kind, uint8_t rot, int8_t outDx[4], int8_t outDy[4]);

// 计算当前等级对应的自动下落间隔 (ms)
uint32_t levelDropIntervalMs(uint8_t level);

class TetrisGame {
public:
    static constexpr uint32_t CLEAR_FLASH_MS = 110UL;
    static constexpr uint32_t LOCK_DELAY_MS  = 360UL;
    static constexpr uint8_t  MAX_LOCK_RESETS = 6;

    TetrisGame() { init(0x2468ACE1UL); }

    void init(uint32_t seed);
    void start(uint32_t nowMs);
    void togglePause(uint32_t nowMs);

    // 玩家操作；状态或画面发生变化时返回 true
    bool moveLeft(uint32_t nowMs);
    bool moveRight(uint32_t nowMs);
    bool rotateCW(uint32_t nowMs);
    bool softDrop(uint32_t nowMs);
    bool hardDrop(uint32_t nowMs);

    // 定时推进（自动下落、锁定延迟与消行动画）；画面需重绘时返回 true
    bool tick(uint32_t nowMs);

    // 构造 20x10 合成显示网格（含已锁定块、幽灵落点、当前块、消行闪白）
    void buildDisplayGrid(uint8_t outGrid[BOARD_H][BOARD_W]) const;

    // 查询状态
    GameState state() const { return state_; }
    uint32_t  score() const { return score_; }
    uint32_t  highScore() const { return highScore_; }
    uint16_t  lines() const { return lines_; }
    uint8_t   level() const { return level_; }
    PieceKind nextKind() const { return nextKind_; }
    const ActivePiece& currentPiece() const { return cur_; }
    bool      isClearing() const { return clearing_; }
    int8_t    calcGhostY() const;

    // 供单元测试直接注入棋盘或指定方块序列（正常游戏流程不使用）
    void setCellForTest(uint8_t r, uint8_t c, uint8_t val);
    void forceCurrentPieceForTest(PieceKind kind, int8_t x, int8_t y, uint8_t rot);

private:
    bool canPlace(PieceKind kind, int8_t x, int8_t y, uint8_t rot) const;
    bool tryMove(int8_t dx, int8_t dy, uint32_t nowMs);
    void lockPiece(uint32_t nowMs);
    void finishLineClear(uint32_t nowMs);
    void spawnNextPiece(uint32_t nowMs);
    void refillBag();
    PieceKind popBag();
    uint32_t nextRand();
    void updateLockTimerOnGround(uint32_t nowMs, bool movedOrRotated);

    uint8_t   board_[BOARD_H][BOARD_W];
    GameState state_;
    ActivePiece cur_;
    PieceKind nextKind_;
    PieceKind bag_[PIECE_COUNT];
    uint8_t   bagIdx_;

    uint32_t  rng_;
    uint32_t  score_;
    uint32_t  highScore_;
    uint16_t  lines_;
    uint8_t   level_;

    uint32_t  lastDropMs_;
    uint32_t  lockDeadlineMs_;
    bool      lockPending_;
    uint8_t   lockResets_;

    bool      clearing_;
    uint32_t  clearUntilMs_;
    uint32_t  clearRowMask_;
};

} // namespace tetris
