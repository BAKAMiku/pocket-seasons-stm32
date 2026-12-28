#include "tetris_core.h"

#include <string.h>

namespace tetris {

namespace {

// 7 种方块 x 4 个旋转态 x 4 格 (dx, dy)
constexpr int8_t PIECE_SHAPES[PIECE_COUNT][4][4][2] = {
    // KIND_I
    {
        { {0, 1}, {1, 1}, {2, 1}, {3, 1} },
        { {2, 0}, {2, 1}, {2, 2}, {2, 3} },
        { {0, 2}, {1, 2}, {2, 2}, {3, 2} },
        { {1, 0}, {1, 1}, {1, 2}, {1, 3} },
    },
    // KIND_O
    {
        { {1, 0}, {2, 0}, {1, 1}, {2, 1} },
        { {1, 0}, {2, 0}, {1, 1}, {2, 1} },
        { {1, 0}, {2, 0}, {1, 1}, {2, 1} },
        { {1, 0}, {2, 0}, {1, 1}, {2, 1} },
    },
    // KIND_T
    {
        { {1, 0}, {0, 1}, {1, 1}, {2, 1} },
        { {1, 0}, {1, 1}, {2, 1}, {1, 2} },
        { {0, 1}, {1, 1}, {2, 1}, {1, 2} },
        { {1, 0}, {0, 1}, {1, 1}, {1, 2} },
    },
    // KIND_S
    {
        { {1, 0}, {2, 0}, {0, 1}, {1, 1} },
        { {1, 0}, {1, 1}, {2, 1}, {2, 2} },
        { {1, 1}, {2, 1}, {0, 2}, {1, 2} },
        { {0, 0}, {0, 1}, {1, 1}, {1, 2} },
    },
    // KIND_Z
    {
        { {0, 0}, {1, 0}, {1, 1}, {2, 1} },
        { {2, 0}, {1, 1}, {2, 1}, {1, 2} },
        { {0, 1}, {1, 1}, {1, 2}, {2, 2} },
        { {1, 0}, {0, 1}, {1, 1}, {0, 2} },
    },
    // KIND_J
    {
        { {0, 0}, {0, 1}, {1, 1}, {2, 1} },
        { {1, 0}, {2, 0}, {1, 1}, {1, 2} },
        { {0, 1}, {1, 1}, {2, 1}, {2, 2} },
        { {1, 0}, {1, 1}, {0, 2}, {1, 2} },
    },
    // KIND_L
    {
        { {2, 0}, {0, 1}, {1, 1}, {2, 1} },
        { {1, 0}, {1, 1}, {1, 2}, {2, 2} },
        { {0, 1}, {1, 1}, {2, 1}, {0, 2} },
        { {0, 0}, {1, 0}, {1, 1}, {1, 2} },
    }
};

constexpr uint16_t LINE_SCORE_TABLE[5] = { 0, 100, 300, 500, 800 };

} // namespace

void getPieceCells(PieceKind kind, uint8_t rot, int8_t outDx[4], int8_t outDy[4]) {
    uint8_t k = static_cast<uint8_t>(kind);
    if (k >= PIECE_COUNT) k = 0;
    uint8_t r = (uint8_t)(rot & 3U);
    for (uint8_t i = 0; i < 4; i++) {
        outDx[i] = PIECE_SHAPES[k][r][i][0];
        outDy[i] = PIECE_SHAPES[k][r][i][1];
    }
}

uint32_t levelDropIntervalMs(uint8_t level) {
    static const uint16_t TABLE[10] = {
        750, 650, 560, 480, 410, 350, 290, 240, 195, 160
    };
    if (level <= 1) return TABLE[0];
    if (level <= 10) return TABLE[level - 1];
    uint32_t extra = (uint32_t)(level - 10U) * 12UL;
    return (extra < 60UL) ? (160UL - extra) : 100UL;
}

void TetrisGame::init(uint32_t seed) {
    rng_       = (seed != 0) ? seed : 0x2468ACE1UL;
    state_     = GS_TITLE;
    score_     = 0;
    highScore_ = 0;
    lines_     = 0;
    level_     = 1;
    bagIdx_    = PIECE_COUNT;
    clearing_  = false;
    clearUntilMs_ = 0;
    clearRowMask_ = 0;
    lockPending_  = false;
    lockResets_   = 0;
    memset(board_, 0, sizeof(board_));
    refillBag();
    nextKind_ = popBag();
    cur_.kind = KIND_T;
    cur_.x    = 3;
    cur_.y    = 0;
    cur_.rot  = 0;
}

void TetrisGame::start(uint32_t nowMs) {
    memset(board_, 0, sizeof(board_));
    score_        = 0;
    lines_        = 0;
    level_        = 1;
    clearing_     = false;
    clearRowMask_ = 0;
    lockPending_  = false;
    lockResets_   = 0;
    bagIdx_       = PIECE_COUNT;
    refillBag();
    nextKind_     = popBag();
    state_        = GS_PLAYING;
    spawnNextPiece(nowMs);
}

void TetrisGame::togglePause(uint32_t nowMs) {
    if (state_ == GS_PLAYING) {
        state_ = GS_PAUSED;
    } else if (state_ == GS_PAUSED) {
        state_      = GS_PLAYING;
        lastDropMs_ = nowMs;
        if (lockPending_) {
            lockDeadlineMs_ = nowMs + LOCK_DELAY_MS;
        }
        if (clearing_) {
            clearUntilMs_ = nowMs + CLEAR_FLASH_MS;
        }
    }
}

uint32_t TetrisGame::nextRand() {
    rng_ ^= rng_ << 13;
    rng_ ^= rng_ >> 17;
    rng_ ^= rng_ << 5;
    return rng_;
}

void TetrisGame::refillBag() {
    for (uint8_t i = 0; i < PIECE_COUNT; i++) {
        bag_[i] = static_cast<PieceKind>(i);
    }
    for (uint8_t i = PIECE_COUNT - 1U; i > 0; i--) {
        uint8_t j = (uint8_t)(nextRand() % (uint32_t)(i + 1U));
        PieceKind tmp = bag_[i];
        bag_[i] = bag_[j];
        bag_[j] = tmp;
    }
    bagIdx_ = 0;
}

PieceKind TetrisGame::popBag() {
    if (bagIdx_ >= PIECE_COUNT) {
        refillBag();
    }
    return bag_[bagIdx_++];
}

bool TetrisGame::canPlace(PieceKind kind, int8_t x, int8_t y, uint8_t rot) const {
    int8_t dx[4], dy[4];
    getPieceCells(kind, rot, dx, dy);
    for (uint8_t i = 0; i < 4; i++) {
        int8_t gx = (int8_t)(x + dx[i]);
        int8_t gy = (int8_t)(y + dy[i]);
        if (gx < 0 || gx >= (int8_t)BOARD_W || gy < 0 || gy >= (int8_t)BOARD_H) {
            return false;
        }
        if (board_[gy][gx] != CELL_EMPTY) {
            return false;
        }
    }
    return true;
}

void TetrisGame::updateLockTimerOnGround(uint32_t nowMs, bool movedOrRotated) {
    bool onGround = !canPlace(cur_.kind, cur_.x, (int8_t)(cur_.y + 1), cur_.rot);
    if (!onGround) {
        lockPending_ = false;
        return;
    }
    if (!lockPending_) {
        lockPending_    = true;
        lockDeadlineMs_ = nowMs + LOCK_DELAY_MS;
    } else if (movedOrRotated && lockResets_ < MAX_LOCK_RESETS) {
        lockResets_++;
        lockDeadlineMs_ = nowMs + LOCK_DELAY_MS;
    }
}

bool TetrisGame::tryMove(int8_t dx, int8_t dy, uint32_t nowMs) {
    if (state_ != GS_PLAYING || clearing_) return false;
    int8_t nx = (int8_t)(cur_.x + dx);
    int8_t ny = (int8_t)(cur_.y + dy);
    if (!canPlace(cur_.kind, nx, ny, cur_.rot)) {
        return false;
    }
    cur_.x = nx;
    cur_.y = ny;
    if (dy > 0) {
        lastDropMs_ = nowMs;
    }
    updateLockTimerOnGround(nowMs, (dx != 0));
    return true;
}

bool TetrisGame::moveLeft(uint32_t nowMs) {
    return tryMove(-1, 0, nowMs);
}

bool TetrisGame::moveRight(uint32_t nowMs) {
    return tryMove(+1, 0, nowMs);
}

bool TetrisGame::rotateCW(uint32_t nowMs) {
    if (state_ != GS_PLAYING || clearing_) return false;
    if (cur_.kind == KIND_O) return false;

    uint8_t nextRot = (uint8_t)((cur_.rot + 1U) & 3U);
    static const int8_t KICKS[7][2] = {
        {  0,  0 },
        { -1,  0 },
        { +1,  0 },
        {  0, -1 },
        { -2,  0 },
        { +2,  0 },
        {  0, +1 }
    };

    for (uint8_t i = 0; i < 7; i++) {
        int8_t nx = (int8_t)(cur_.x + KICKS[i][0]);
        int8_t ny = (int8_t)(cur_.y + KICKS[i][1]);
        if (canPlace(cur_.kind, nx, ny, nextRot)) {
            cur_.x   = nx;
            cur_.y   = ny;
            cur_.rot = nextRot;
            updateLockTimerOnGround(nowMs, true);
            return true;
        }
    }
    return false;
}

bool TetrisGame::softDrop(uint32_t nowMs) {
    if (state_ != GS_PLAYING || clearing_) return false;
    if (tryMove(0, +1, nowMs)) {
        score_ += 1UL;
        if (score_ > highScore_) highScore_ = score_;
        return true;
    }
    // 已触底时再按一次下键直接提前锁定，提高手感响应
    lockPiece(nowMs);
    return true;
}

bool TetrisGame::hardDrop(uint32_t nowMs) {
    if (state_ != GS_PLAYING || clearing_) return false;
    int8_t gy = calcGhostY();
    if (gy > cur_.y) {
        score_ += (uint32_t)(gy - cur_.y) * 2UL;
        if (score_ > highScore_) highScore_ = score_;
        cur_.y = gy;
    }
    lockPiece(nowMs);
    return true;
}

int8_t TetrisGame::calcGhostY() const {
    int8_t gy = cur_.y;
    while (canPlace(cur_.kind, cur_.x, (int8_t)(gy + 1), cur_.rot)) {
        gy++;
    }
    return gy;
}

void TetrisGame::lockPiece(uint32_t nowMs) {
    int8_t dx[4], dy[4];
    getPieceCells(cur_.kind, cur_.rot, dx, dy);
    uint8_t cellVal = (uint8_t)(1U + static_cast<uint8_t>(cur_.kind));

    for (uint8_t i = 0; i < 4; i++) {
        int8_t gx = (int8_t)(cur_.x + dx[i]);
        int8_t gy = (int8_t)(cur_.y + dy[i]);
        if (gx >= 0 && gx < (int8_t)BOARD_W && gy >= 0 && gy < (int8_t)BOARD_H) {
            board_[gy][gx] = cellVal;
        }
    }

    lockPending_ = false;
    lockResets_  = 0;

    // 检查满行
    uint32_t mask = 0;
    for (uint8_t r = 0; r < BOARD_H; r++) {
        bool full = true;
        for (uint8_t c = 0; c < BOARD_W; c++) {
            if (board_[r][c] == CELL_EMPTY) {
                full = false;
                break;
            }
        }
        if (full) {
            mask |= (1UL << r);
        }
    }

    if (mask != 0) {
        clearing_     = true;
        clearRowMask_ = mask;
        clearUntilMs_ = nowMs + CLEAR_FLASH_MS;
        return;
    }

    spawnNextPiece(nowMs);
}

void TetrisGame::finishLineClear(uint32_t nowMs) {
    uint8_t cleared = 0;
    int8_t writeRow = (int8_t)(BOARD_H - 1);

    for (int8_t r = (int8_t)(BOARD_H - 1); r >= 0; r--) {
        if ((clearRowMask_ & (1UL << (uint8_t)r)) != 0) {
            cleared++;
        } else {
            if (writeRow != r) {
                memcpy(board_[writeRow], board_[r], BOARD_W);
            }
            writeRow--;
        }
    }
    while (writeRow >= 0) {
        memset(board_[writeRow], 0, BOARD_W);
        writeRow--;
    }

    if (cleared > 4) cleared = 4;
    lines_ = (uint16_t)(lines_ + cleared);
    score_ += (uint32_t)LINE_SCORE_TABLE[cleared] * (uint32_t)level_;
    if (score_ > highScore_) highScore_ = score_;

    uint8_t newLevel = (uint8_t)(1U + (lines_ / 10U));
    if (newLevel > 99U) newLevel = 99U;
    level_ = newLevel;

    clearing_     = false;
    clearRowMask_ = 0;
    spawnNextPiece(nowMs);
}

void TetrisGame::spawnNextPiece(uint32_t nowMs) {
    PieceKind k = nextKind_;
    nextKind_   = popBag();

    cur_.kind = k;
    cur_.rot  = 0;
    cur_.x    = 3;
    cur_.y    = (k == KIND_I) ? -1 : 0;

    lastDropMs_  = nowMs;
    lockPending_ = false;
    lockResets_  = 0;

    if (!canPlace(cur_.kind, cur_.x, cur_.y, cur_.rot)) {
        state_ = GS_GAMEOVER;
        return;
    }
    updateLockTimerOnGround(nowMs, false);
}

bool TetrisGame::tick(uint32_t nowMs) {
    if (state_ != GS_PLAYING) return false;

    if (clearing_) {
        if ((int32_t)(nowMs - clearUntilMs_) >= 0) {
            finishLineClear(nowMs);
            return true;
        }
        return false;
    }

    bool changed = false;
    uint32_t dropIv = levelDropIntervalMs(level_);
    if ((int32_t)(nowMs - lastDropMs_) >= (int32_t)dropIv) {
        lastDropMs_ = nowMs;
        if (canPlace(cur_.kind, cur_.x, (int8_t)(cur_.y + 1), cur_.rot)) {
            cur_.y++;
            changed = true;
            updateLockTimerOnGround(nowMs, false);
        } else if (!lockPending_) {
            lockPending_    = true;
            lockDeadlineMs_ = nowMs + LOCK_DELAY_MS;
        }
    }

    if (lockPending_ && ((int32_t)(nowMs - lockDeadlineMs_) >= 0)) {
        if (!canPlace(cur_.kind, cur_.x, (int8_t)(cur_.y + 1), cur_.rot)) {
            lockPiece(nowMs);
            changed = true;
        } else {
            lockPending_ = false;
        }
    }

    return changed;
}

void TetrisGame::buildDisplayGrid(uint8_t outGrid[BOARD_H][BOARD_W]) const {
    memcpy(outGrid, board_, BOARD_H * BOARD_W);

    if (clearing_) {
        for (uint8_t r = 0; r < BOARD_H; r++) {
            if ((clearRowMask_ & (1UL << r)) != 0) {
                memset(outGrid[r], CELL_FLASH, BOARD_W);
            }
        }
        return;
    }

    if (state_ == GS_PLAYING || state_ == GS_PAUSED) {
        int8_t dx[4], dy[4];
        getPieceCells(cur_.kind, cur_.rot, dx, dy);

        int8_t ghostY = calcGhostY();
        uint8_t ghostVal = (uint8_t)(CELL_GHOST_BASE + static_cast<uint8_t>(cur_.kind));
        for (uint8_t i = 0; i < 4; i++) {
            int8_t gx = (int8_t)(cur_.x + dx[i]);
            int8_t gy = (int8_t)(ghostY + dy[i]);
            if (gx >= 0 && gx < (int8_t)BOARD_W && gy >= 0 && gy < (int8_t)BOARD_H) {
                if (outGrid[gy][gx] == CELL_EMPTY) {
                    outGrid[gy][gx] = ghostVal;
                }
            }
        }

        uint8_t curVal = (uint8_t)(1U + static_cast<uint8_t>(cur_.kind));
        for (uint8_t i = 0; i < 4; i++) {
            int8_t gx = (int8_t)(cur_.x + dx[i]);
            int8_t gy = (int8_t)(cur_.y + dy[i]);
            if (gx >= 0 && gx < (int8_t)BOARD_W && gy >= 0 && gy < (int8_t)BOARD_H) {
                outGrid[gy][gx] = curVal;
            }
        }
    }
}

void TetrisGame::setCellForTest(uint8_t r, uint8_t c, uint8_t val) {
    if (r < BOARD_H && c < BOARD_W) {
        board_[r][c] = val;
    }
}

void TetrisGame::forceCurrentPieceForTest(PieceKind kind, int8_t x, int8_t y, uint8_t rot) {
    cur_.kind = kind;
    cur_.x    = x;
    cur_.y    = y;
    cur_.rot  = (uint8_t)(rot & 3U);
    lockPending_ = false;
    lockResets_  = 0;
}

} // namespace tetris
