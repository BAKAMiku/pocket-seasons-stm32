#include "ir_receiver.h"

#include <Arduino.h>
#include <HardwareTimer.h>

namespace {

constexpr uint8_t  IR_TIM_CH      = 2;  // PA1 = TIM5_CH2
constexpr uint8_t  EVENT_RING_CAP = 8;  // 2 的幂
constexpr uint8_t  PULSE_LOG_CAP  = 96; // 调试抓包环形缓冲（192B RAM）

static HardwareTimer*     s_timer         = nullptr;
static ir_nec::NecDecoder s_decoder;

static volatile uint32_t  s_lastTimeUs    = 0;
static volatile bool      s_hasLastCap    = false;
static volatile uint32_t  s_ovfCount      = 0;
static volatile uint8_t   s_idleOvfs      = 0;

static volatile uint16_t  s_pulseLog[PULSE_LOG_CAP];
static volatile uint8_t   s_pulseHead     = 0;
static volatile uint8_t   s_pulseCount    = 0;

static ir_nec::IrEvent    s_ring[EVENT_RING_CAP];
static volatile uint8_t   s_ringHead      = 0;
static volatile uint8_t   s_ringTail      = 0;

static void onIrCapture() {
    uint16_t cap = (uint16_t)TIM5->CCR2;
    // CC2P == 1 表示刚刚触发的是下降沿（前一段脉冲为 HIGH）；CC2P == 0 为上升沿（前一段脉冲为 LOW）
    bool wasFalling = ((TIM5->CCER & TIM_CCER_CC2P) != 0U);
    // 翻转下一次捕获极性（STM32F1 不支持硬件双沿输入捕获，必须在 ISR 内翻转 CC2P）
    TIM5->CCER ^= TIM_CCER_CC2P;

    // 合成 32 位 1us 时间戳，彻底消除 16 位定时器在 65.535ms 处的跨溢出截断（NEC 单帧长约 67.5ms）
    uint32_t ovf = s_ovfCount;
    if (((TIM5->SR & TIM_SR_UIF) != 0U) && (cap < 0x8000U)) {
        ovf++;
    }
    uint32_t nowUs = (ovf << 16) | cap;
    s_idleOvfs = 0;

    if (!s_hasLastCap) {
        s_decoder.onIdleGap();
        s_lastTimeUs = nowUs;
        s_hasLastCap = true;
        return;
    }

    uint32_t dt32 = (uint32_t)(nowUs - s_lastTimeUs);
    s_lastTimeUs  = nowUs;

    if (dt32 > 60000UL) {
        // 超过 60ms 的长静默间隔：通知状态机复位，并把本次沿当作新帧起点
        s_decoder.onIdleGap();
        return;
    }

    uint16_t dtUs = (uint16_t)dt32;

    // 刚刚结束的电平：上升沿结束 LOW 脉冲，下降沿结束 HIGH 脉冲
    bool pulseWasLow = !wasFalling;
    // 记录原始脉冲用于 Python 抓包分析（bit15=isLow, bits14..0=durationUs）
    uint16_t packed = (dtUs > 32767U) ? 32767U : dtUs;
    if (pulseWasLow) packed |= 0x8000U;
    s_pulseLog[s_pulseHead] = packed;
    s_pulseHead = (uint8_t)((s_pulseHead + 1U) % PULSE_LOG_CAP);
    if (s_pulseCount < PULSE_LOG_CAP) s_pulseCount++;

    ir_nec::IrEvent ev;
    if (s_decoder.feedPulse(pulseWasLow, dtUs, millis(), ev)) {
        uint8_t nextHead = (uint8_t)((s_ringHead + 1U) & (EVENT_RING_CAP - 1U));
        if (nextHead != s_ringTail) {
            s_ring[s_ringHead] = ev;
            s_ringHead = nextHead;
        }
    }
}

static void onIrOverflow() {
    s_ovfCount++;
    if (s_idleOvfs < 4) {
        s_idleOvfs++;
    }
    if (s_idleOvfs >= 2) {
        // 连续静默 > 130ms，复位状态机并确保重新等待下降沿（防干扰导致极性失步）
        s_decoder.onIdleGap();
        s_hasLastCap = false;
        if ((GPIOA->IDR & GPIO_PIN_1) != 0U) {
            TIM5->CCER |= TIM_CCER_CC2P; // 设为下降沿捕获
        }
    }
}

} // namespace

void irReceiverInit() {
    s_decoder.reset();
    s_hasLastCap = false;
    s_lastTimeUs = 0;
    s_ovfCount   = 0;
    s_idleOvfs   = 0;
    s_ringHead   = 0;
    s_ringTail   = 0;

    // PA1 已有板载 R13 (4.7k) 上拉至 3.3V，设为浮空输入并交由 TIM5_CH2 复用捕获
    pinMode(PA1, INPUT);

    if (!s_timer) {
        s_timer = new HardwareTimer(TIM5);
    }

    s_timer->pause();
    uint32_t clkHz = s_timer->getTimerClkFreq();
    uint32_t psc   = (clkHz >= 1000000UL) ? (clkHz / 1000000UL) : 1UL;
    s_timer->setPrescaleFactor(psc);          // 1 MHz -> 1 tick = 1 us
    s_timer->setOverflow(0xFFFFU, TICK_FORMAT); // 65.535 ms 溢出
    s_timer->setMode(IR_TIM_CH, TIMER_INPUT_CAPTURE_FALLING, PA1);

    // 开启硬件数字滤波 (IC2F = 0x06 -> fDTS/4, N=6，滤除高频尖峰且不影响 560us 脉冲)
    TIM5->CCMR1 = (TIM5->CCMR1 & ~TIM_CCMR1_IC2F_Msk) | (0x06UL << TIM_CCMR1_IC2F_Pos);

    s_timer->attachInterrupt(IR_TIM_CH, onIrCapture);
    s_timer->attachInterrupt(onIrOverflow);
    s_timer->refresh();
    s_timer->resume();
}

bool irReceiverPop(ir_nec::IrEvent& outEvent) {
    if (s_ringHead == s_ringTail) {
        return false;
    }
    noInterrupts();
    if (s_ringHead == s_ringTail) {
        interrupts();
        return false;
    }
    outEvent = s_ring[s_ringTail];
    s_ringTail = (uint8_t)((s_ringTail + 1U) & (EVENT_RING_CAP - 1U));
    interrupts();
    return true;
}

ir_nec::IrStats irReceiverStats() {
    noInterrupts();
    ir_nec::IrStats st = s_decoder.stats();
    interrupts();
    return st;
}

bool irReceiverPinLevel() {
    return (GPIOA->IDR & GPIO_PIN_1) != 0U;
}

void irReceiverResetStats() {
    noInterrupts();
    s_decoder.resetStats();
    s_pulseHead  = 0;
    s_pulseCount = 0;
    interrupts();
}

uint8_t irReceiverCopyPulses(uint16_t* outBuf, uint8_t maxCount) {
    if (!outBuf || maxCount == 0) return 0;
    noInterrupts();
    uint8_t cnt = (s_pulseCount < maxCount) ? s_pulseCount : maxCount;
    uint8_t start = (uint8_t)((s_pulseHead + PULSE_LOG_CAP - cnt) % PULSE_LOG_CAP);
    for (uint8_t i = 0; i < cnt; i++) {
        outBuf[i] = s_pulseLog[(start + i) % PULSE_LOG_CAP];
    }
    interrupts();
    return cnt;
}
