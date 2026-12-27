#include "ir_nec_core.h"

namespace ir_nec {

namespace {

// NEC 时序容差窗口（微秒），兼容 HS0038 3.3V 下的脉宽畸变（约 ±22%）
constexpr uint16_t LEADER_LOW_MIN_US   = 6800;
constexpr uint16_t LEADER_LOW_MAX_US   = 11200;
constexpr uint16_t LEADER_HIGH_MIN_US  = 3400;
constexpr uint16_t LEADER_HIGH_MAX_US  = 5600;
constexpr uint16_t REPEAT_HIGH_MIN_US  = 1600;
constexpr uint16_t REPEAT_HIGH_MAX_US  = 2950;

constexpr uint16_t BIT_LOW_MIN_US      = 300;
constexpr uint16_t BIT_LOW_MAX_US      = 880;
constexpr uint16_t BIT0_HIGH_MIN_US    = 300;
constexpr uint16_t BIT0_HIGH_MAX_US    = 880;
constexpr uint16_t BIT1_HIGH_MIN_US    = 1150;
constexpr uint16_t BIT1_HIGH_MAX_US    = 2250;

constexpr uint16_t GLITCH_MIN_US       = 200;
constexpr uint16_t IDLE_HIGH_MIN_US    = 12000;

static inline bool inRange(uint16_t v, uint16_t lo, uint16_t hi) {
    return (v >= lo) && (v <= hi);
}

} // namespace

uint8_t bitReverse8(uint8_t v) {
    v = (uint8_t)(((v & 0xF0u) >> 4) | ((v & 0x0Fu) << 4));
    v = (uint8_t)(((v & 0xCCu) >> 2) | ((v & 0x33u) << 2));
    v = (uint8_t)(((v & 0xAAu) >> 1) | ((v & 0x55u) << 1));
    return v;
}

IrKey mapAlientekCmd(uint8_t necCmd) {
    switch (necCmd) {
        case 0x45: return KEY_POWER;     // ATK 162 (0xA2)
        case 0x46: return KEY_UP;        // ATK  98 (0x62)
        case 0x47: return KEY_ALIENTEK;  // ATK 226 (0xE2)
        case 0x44: return KEY_LEFT;      // ATK  34 (0x22)
        case 0x40: return KEY_PLAY;      // ATK   2 (0x02)
        case 0x43: return KEY_RIGHT;     // ATK 194 (0xC2)
        case 0x07: return KEY_VOL_DOWN;  // ATK 224 (0xE0)
        case 0x15: return KEY_DOWN;      // ATK 168 (0xA8)
        case 0x09: return KEY_VOL_UP;    // ATK 144 (0x90)
        case 0x16: return KEY_1;         // ATK 104 (0x68)
        case 0x19: return KEY_2;         // ATK 152 (0x98)
        case 0x0D: return KEY_3;         // ATK 176 (0xB0)
        case 0x0C: return KEY_4;         // ATK  48 (0x30)
        case 0x18: return KEY_5;         // ATK  24 (0x18)
        case 0x5E: return KEY_6;         // ATK 122 (0x7A)
        case 0x08: return KEY_7;         // ATK  16 (0x10)
        case 0x1C: return KEY_8;         // ATK  56 (0x38)
        case 0x5A: return KEY_9;         // ATK  90 (0x5A)
        case 0x42: return KEY_0;         // ATK  66 (0x42)
        case 0x52: return KEY_DELETE;    // ATK  74 (0x4A)
        case 0x4A: return KEY_BACK;      // ATK  82 (0x52) 21键变体备用
        default:   return KEY_UNKNOWN;
    }
}

const char* keyName(IrKey key) {
    switch (key) {
        case KEY_NONE:     return "NONE";
        case KEY_POWER:    return "POWER";
        case KEY_UP:       return "UP";
        case KEY_ALIENTEK: return "ALIENTEK";
        case KEY_LEFT:     return "LEFT";
        case KEY_PLAY:     return "PLAY/OK";
        case KEY_RIGHT:    return "RIGHT";
        case KEY_VOL_DOWN: return "VOL-";
        case KEY_DOWN:     return "DOWN";
        case KEY_VOL_UP:   return "VOL+";
        case KEY_1:        return "KEY 1";
        case KEY_2:        return "KEY 2";
        case KEY_3:        return "KEY 3";
        case KEY_4:        return "KEY 4";
        case KEY_5:        return "KEY 5";
        case KEY_6:        return "KEY 6";
        case KEY_7:        return "KEY 7";
        case KEY_8:        return "KEY 8";
        case KEY_9:        return "KEY 9";
        case KEY_0:        return "KEY 0";
        case KEY_DELETE:   return "DELETE";
        case KEY_BACK:     return "BACK";
        default:           return "UNKNOWN";
    }
}

const char* errorName(IrError err) {
    switch (err) {
        case ERR_NONE:   return "NONE";
        case ERR_GLITCH: return "GLITCH";
        case ERR_LEADER: return "LEADER";
        case ERR_PULSE:  return "PULSE";
        case ERR_CHKSUM: return "CHKSUM";
        case ERR_REPEAT: return "REPEAT";
        default:         return "ERR";
    }
}

void NecDecoder::reset() {
    state_          = ST_IDLE;
    rawBits_        = 0;
    bitIdx_         = 0;
    hasLastFrame_   = false;
    lastAddr_       = 0;
    lastCmd_        = 0;
    curRepeatCount_ = 0;
    lastFrameMs_    = 0;
    resetStats();
}

void NecDecoder::resetStats() {
    stats_.edgeCount     = 0;
    stats_.glitchCount   = 0;
    stats_.frameCount    = 0;
    stats_.repeatCount   = 0;
    stats_.errorCount    = 0;
    stats_.lastEdgeMs    = 0;
    stats_.lastFrameMs   = 0;
    stats_.lastErrMs     = 0;
    stats_.lastRawBits   = 0;
    stats_.lastLeaderLow = 0;
    stats_.lastLeaderHi  = 0;
    stats_.lastLowUs     = 0;
    stats_.lastHighUs    = 0;
    stats_.lastBits      = 0;
    stats_.lastError     = ERR_NONE;
}

void NecDecoder::onIdleGap() {
    state_  = ST_IDLE;
    bitIdx_ = 0;
}

bool NecDecoder::feedPulse(bool isLow, uint16_t durationUs, uint32_t nowMs, IrEvent& outEvent) {
    // 滤除极短尖峰毛刺（单独计数，不与真实红外脉冲混淆）
    if (durationUs < GLITCH_MIN_US) {
        stats_.glitchCount++;
        if (state_ != ST_IDLE) {
            stats_.errorCount++;
            stats_.lastError = ERR_GLITCH;
            stats_.lastErrMs = nowMs;
            stats_.lastBits  = bitIdx_;
            stats_.lastRawBits = rawBits_;
            state_ = ST_IDLE;
        }
        return false;
    }

    // 超长高电平视为帧间空闲间隔，复位状态机（不刷新 lastHighUs 以保留有效脉宽读数）
    if (!isLow && durationUs >= IDLE_HIGH_MIN_US) {
        state_ = ST_IDLE;
        bitIdx_ = 0;
        return false;
    }

    stats_.edgeCount++;
    stats_.lastEdgeMs = nowMs;
    if (isLow) {
        stats_.lastLowUs = durationUs;
    } else {
        stats_.lastHighUs = durationUs;
    }

    switch (state_) {
        case ST_IDLE:
            if (isLow && inRange(durationUs, LEADER_LOW_MIN_US, LEADER_LOW_MAX_US)) {
                stats_.lastLeaderLow = durationUs;
                state_ = ST_LEADER_HIGH;
            }
            return false;

        case ST_LEADER_HIGH:
            if (!isLow) {
                stats_.lastLeaderHi = durationUs;
                if (inRange(durationUs, LEADER_HIGH_MIN_US, LEADER_HIGH_MAX_US)) {
                    rawBits_ = 0;
                    bitIdx_  = 0;
                    state_   = ST_DATA_LOW;
                    return false;
                }
                if (inRange(durationUs, REPEAT_HIGH_MIN_US, REPEAT_HIGH_MAX_US)) {
                    state_ = ST_REPEAT_STOP_LOW;
                    return false;
                }
            }
            stats_.errorCount++;
            stats_.lastError = ERR_LEADER;
            stats_.lastErrMs = nowMs;
            stats_.lastBits  = 0;
            state_ = ST_IDLE;
            return false;

        case ST_REPEAT_STOP_LOW:
            state_ = ST_IDLE;
            if (isLow && inRange(durationUs, BIT_LOW_MIN_US, BIT_LOW_MAX_US)) {
                if (hasLastFrame_ && ((uint32_t)(nowMs - lastFrameMs_) <= REPEAT_TIMEOUT_MS)) {
                    lastFrameMs_ = nowMs;
                    curRepeatCount_++;
                    stats_.repeatCount++;
                    stats_.lastFrameMs = nowMs;
                    outEvent.addr        = lastAddr_;
                    outEvent.cmd         = lastCmd_;
                    outEvent.atkCode     = bitReverse8(lastCmd_);
                    outEvent.key         = mapAlientekCmd(lastCmd_);
                    outEvent.isRepeat    = true;
                    outEvent.repeatCount = curRepeatCount_;
                    outEvent.timestampMs = nowMs;
                    return true;
                }
            } else {
                stats_.errorCount++;
                stats_.lastError = ERR_REPEAT;
                stats_.lastErrMs = nowMs;
            }
            return false;

        case ST_DATA_LOW:
            if (isLow && inRange(durationUs, BIT_LOW_MIN_US, BIT_LOW_MAX_US)) {
                state_ = ST_DATA_HIGH;
                return false;
            }
            stats_.errorCount++;
            stats_.lastError   = ERR_PULSE;
            stats_.lastErrMs   = nowMs;
            stats_.lastBits    = bitIdx_;
            stats_.lastRawBits = rawBits_;
            state_ = ST_IDLE;
            return false;

        case ST_DATA_HIGH:
            if (!isLow) {
                if (inRange(durationUs, BIT0_HIGH_MIN_US, BIT0_HIGH_MAX_US)) {
                    // bit 0
                } else if (inRange(durationUs, BIT1_HIGH_MIN_US, BIT1_HIGH_MAX_US)) {
                    rawBits_ |= (1UL << bitIdx_);
                } else {
                    stats_.errorCount++;
                    stats_.lastError   = ERR_PULSE;
                    stats_.lastErrMs   = nowMs;
                    stats_.lastBits    = bitIdx_;
                    stats_.lastRawBits = rawBits_;
                    state_ = ST_IDLE;
                    return false;
                }

                bitIdx_++;
                if (bitIdx_ >= 32) {
                    state_ = ST_STOP_LOW;
                } else {
                    state_ = ST_DATA_LOW;
                }
                return false;
            }
            stats_.errorCount++;
            stats_.lastError   = ERR_PULSE;
            stats_.lastErrMs   = nowMs;
            stats_.lastBits    = bitIdx_;
            stats_.lastRawBits = rawBits_;
            state_ = ST_IDLE;
            return false;

        case ST_STOP_LOW:
            state_ = ST_IDLE;
            if (!isLow || !inRange(durationUs, BIT_LOW_MIN_US, BIT_LOW_MAX_US)) {
                stats_.errorCount++;
                stats_.lastError   = ERR_PULSE;
                stats_.lastErrMs   = nowMs;
                stats_.lastBits    = 32;
                stats_.lastRawBits = rawBits_;
                return false;
            }

            {
                uint8_t addrLo  = (uint8_t)(rawBits_ & 0xFFu);
                uint8_t addrHi  = (uint8_t)((rawBits_ >> 8) & 0xFFu);
                uint8_t cmd     = (uint8_t)((rawBits_ >> 16) & 0xFFu);
                uint8_t cmdInv  = (uint8_t)((rawBits_ >> 24) & 0xFFu);

                stats_.lastRawBits = rawBits_;
                stats_.lastBits    = 32;

                // NEC 必须满足命令反码校验（允许 16-bit 扩展地址遥控器）
                if ((uint8_t)(cmd ^ cmdInv) != 0xFFu) {
                    stats_.errorCount++;
                    stats_.lastError = ERR_CHKSUM;
                    stats_.lastErrMs = nowMs;
                    return false;
                }

                uint16_t fullAddr = (uint16_t)addrLo | ((uint16_t)addrHi << 8);
                hasLastFrame_   = true;
                lastAddr_       = fullAddr;
                lastCmd_        = cmd;
                curRepeatCount_ = 0;
                lastFrameMs_    = nowMs;
                stats_.frameCount++;
                stats_.lastFrameMs = nowMs;
                stats_.lastError   = ERR_NONE;

                outEvent.addr        = fullAddr;
                outEvent.cmd         = cmd;
                outEvent.atkCode     = bitReverse8(cmd);
                outEvent.key         = mapAlientekCmd(cmd);
                outEvent.isRepeat    = false;
                outEvent.repeatCount = 0;
                outEvent.timestampMs = nowMs;
                return true;
            }
    }

    state_ = ST_IDLE;
    return false;
}

} // namespace ir_nec
