#include "ir_receiver.h"

#include <Arduino.h>
#include <HardwareTimer.h>

namespace {

constexpr uint8_t  IR_TIM_CH      = 2;  // PA1 = TIM5_CH2
constexpr uint8_t  EVENT_RING_CAP = 8;  // 2 的幂

static HardwareTimer*     s_timer         = nullptr;
static ir_nec::NecDecoder s_decoder;

static volatile uint16_t  s_lastCap       = 0;
static volatile bool      s_hasLastCap    = false;
static volatile uint8_t   s_overflows     = 0;

static ir_nec::IrEvent    s_ring[EVENT_RING_CAP];
static volatile uint8_t   s_ringHead      = 0;
static volatile uint8_t   s_ringTail      = 0;

static void onIrCapture() {
    uint16_t cap = (uint16_t)TIM5->CCR2;
    // CC2P == 1 表示刚刚触发的是下降沿（前一段脉冲为 HIGH）；CC2P == 0 为上升沿（前一段脉冲为 LOW）
    bool wasFalling = ((TIM5->CCER & TIM_CCER_CC2P) != 0U);
    // 翻转下一次捕获极性（STM32F1 不支持硬件双沿输入捕获，必须在 ISR 内翻转 CC2P）
    TIM5->CCER ^= TIM_CCER_CC2P;

    uint8_t ovf = s_overflows;
    s_overflows = 0;

    if (!s_hasLastCap || ovf > 0) {
        // 长时间静默后的首个边沿：记录起点，通知状态机复位
        s_decoder.onIdleGap();
        s_lastCap    = cap;
        s_hasLastCap = true;
        return;
    }

    uint16_t dtUs = (uint16_t)(cap - s_lastCap);
    s_lastCap = cap;

    // 刚刚结束的电平：上升沿结束 LOW 脉冲，下降沿结束 HIGH 脉冲
    bool pulseWasLow = !wasFalling;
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
    if (s_overflows < 4) {
        s_overflows++;
    }
    if (s_overflows >= 2) {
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
    s_overflows  = 0;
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
    interrupts();
}
