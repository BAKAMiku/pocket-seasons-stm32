#pragma once

#include <stdint.h>

namespace ir_nec {

// 正点原子 (ALIENTEK) 配套 NEC 红外遥控器逻辑按键枚举
enum IrKey : uint8_t {
    KEY_NONE = 0,
    KEY_POWER,
    KEY_UP,
    KEY_ALIENTEK,
    KEY_LEFT,
    KEY_PLAY,
    KEY_RIGHT,
    KEY_VOL_DOWN,
    KEY_DOWN,
    KEY_VOL_UP,
    KEY_1,
    KEY_2,
    KEY_3,
    KEY_4,
    KEY_5,
    KEY_6,
    KEY_7,
    KEY_8,
    KEY_9,
    KEY_0,
    KEY_DELETE,
    KEY_BACK,
    KEY_UNKNOWN
};

struct IrEvent {
    uint16_t addr;         // 标准 NEC: (addr_inv << 8) | addr; 扩展 NEC: 16-bit 地址
    uint8_t  cmd;          // 标准 NEC LSB-first 命令码
    uint8_t  atkCode;      // 正点原子例程 MSB-first 兼容码 (bitReverse8(cmd))
    IrKey    key;          // 映射后的逻辑键
    bool     isRepeat;     // true = NEC 9ms+2.25ms 连发帧
    uint16_t repeatCount;  // 本次按住的连发计数 (首帧为 0, 连发 1,2,...)
    uint32_t timestampMs;  // 解码完成时的毫秒时间戳
};

struct IrStats {
    uint32_t edgeCount;     // 捕获到的有效边沿总数（用于硬件诊断）
    uint32_t frameCount;    // 成功解码的新按键帧总数
    uint32_t repeatCount;   // 成功解码的连发帧总数
    uint32_t errorCount;    // 校验失败或脉宽异常帧计数
    uint16_t lastLeaderLow; // 最近一次检测到的引导码低电平脉宽 (us)
    uint16_t lastLeaderHi;  // 最近一次检测到的引导码高电平脉宽 (us)
};

// 8 位按位翻转（标准 NEC LSB-first <-> 正点原子 MSB-first 互转）
uint8_t bitReverse8(uint8_t v);

// 将标准 NEC LSB-first 命令码映射为正点原子遥控器逻辑键
IrKey mapAlientekCmd(uint8_t necCmd);

// 逻辑键的可打印 ASCII 名称（用于 LCD 与串口显示）
const char* keyName(IrKey key);

// 平台无关 NEC 协议状态机（可直接在 PC 端回放测试，亦可在 STM32 ISR 中调用）
class NecDecoder {
public:
    static constexpr uint32_t REPEAT_TIMEOUT_MS = 180UL;

    NecDecoder() { reset(); }

    void reset();
    void resetStats();

    // 帧间静默超时通知（例如定时器溢出 > 65ms 时调用）
    void onIdleGap();

    // 喂入一段电平脉冲 (isLow=true 表示刚结束的是低电平载波脉冲，durationUs 为脉宽微秒)
    // 解码出完整新帧或合法连发帧时返回 true，并填充 outEvent
    bool feedPulse(bool isLow, uint16_t durationUs, uint32_t nowMs, IrEvent& outEvent);

    const IrStats& stats() const { return stats_; }

private:
    enum State : uint8_t {
        ST_IDLE = 0,
        ST_LEADER_HIGH,
        ST_DATA_LOW,
        ST_DATA_HIGH,
        ST_REPEAT_STOP_LOW,
        ST_STOP_LOW
    };

    State    state_;
    uint32_t rawBits_;
    uint8_t  bitIdx_;
    bool     hasLastFrame_;
    uint16_t lastAddr_;
    uint8_t  lastCmd_;
    uint16_t curRepeatCount_;
    uint32_t lastFrameMs_;
    IrStats  stats_;
};

// 轻量连发节流辅助：判断某个事件是否应触发业务动作
// allowRepeat=false 时仅首帧放行；allowRepeat=true 时首帧放行，连发帧按 intervalMs 节流
class RepeatThrottle {
public:
    RepeatThrottle() : lastEmitMs_(0), hasLast_(false) {}
    void reset() { lastEmitMs_ = 0; hasLast_ = false; }

    bool shouldTrigger(const IrEvent& ev, bool allowRepeat, uint32_t intervalMs) {
        if (!ev.isRepeat) {
            lastEmitMs_ = ev.timestampMs;
            hasLast_ = true;
            return true;
        }
        if (!allowRepeat || !hasLast_) {
            return false;
        }
        if ((uint32_t)(ev.timestampMs - lastEmitMs_) >= intervalMs) {
            lastEmitMs_ = ev.timestampMs;
            return true;
        }
        return false;
    }

private:
    uint32_t lastEmitMs_;
    bool     hasLast_;
};

} // namespace ir_nec
