#include "pms5003_driver.h"

#if defined(STM32F1xx)
namespace {

constexpr uint16_t RX_RING_SIZE = 128U; // Must be power of 2
constexpr uint16_t RX_RING_MASK = RX_RING_SIZE - 1U;

uint8_t  g_usart2RxBuf[RX_RING_SIZE];
uint16_t g_usart2RxTail = 0;

inline uint16_t usart2DmaHead() {
    uint16_t rem = static_cast<uint16_t>(DMA1_Channel6->CNDTR & 0xFFFFU);
    return static_cast<uint16_t>((RX_RING_SIZE - rem) & RX_RING_MASK);
}

inline void usart2RingClear() {
    g_usart2RxTail = usart2DmaHead();
}

} // namespace
#endif

Pms5003Driver::Pms5003Driver()
    : core_(nullptr),
      parser_(),
      sleeping_(false),
      lastUiState_(0xFF),
      lastWarmupSec_(0xFF),
      lastUiPm25_(0xFFFF),
      lastUiPm10_(0xFFFF),
      lastUiSampleMs_(0),
      lastUiErrCount_(0),
      lastUiFrameCount_(0) {}

void Pms5003Driver::initHardware() {
#if defined(STM32F1xx)
    __HAL_RCC_GPIOA_CLK_ENABLE();
    __HAL_RCC_USART2_CLK_ENABLE();
    __HAL_RCC_DMA1_CLK_ENABLE();

    // 1. Lock PA2 (W25Q64 CS) HIGH as plain push-pull GPIO output BEFORE touching USART2.
    //    USART2 TX is NEVER enabled so PA2 is never driven as alternate function.
    HAL_GPIO_WritePin(GPIOA, GPIO_PIN_2, GPIO_PIN_SET);
    GPIO_InitTypeDef gpio = {};
    gpio.Pin   = GPIO_PIN_2;
    gpio.Mode  = GPIO_MODE_OUTPUT_PP;
    gpio.Speed = GPIO_SPEED_FREQ_LOW;
    HAL_GPIO_Init(GPIOA, &gpio);

    // 2. Configure PA4 (PMS5003 SET) as push-pull output, default HIGH (active / fan on).
    HAL_GPIO_WritePin(GPIOA, GPIO_PIN_4, GPIO_PIN_SET);
    gpio.Pin   = GPIO_PIN_4;
    gpio.Mode  = GPIO_MODE_OUTPUT_PP;
    gpio.Speed = GPIO_SPEED_FREQ_LOW;
    HAL_GPIO_Init(GPIOA, &gpio);

    // 3. Configure PA3 (USART2_RX) as input with pull-up (prevents floating noise if unplugged).
    gpio.Pin  = GPIO_PIN_3;
    gpio.Mode = GPIO_MODE_INPUT;
    gpio.Pull = GPIO_PULLUP;
    HAL_GPIO_Init(GPIOA, &gpio);

    // 4. Configure DMA1 Channel 6 (USART2_RX) in circular mode -> zero-ISR, zero-loss capture.
    DMA1_Channel6->CCR   = 0;
    DMA1_Channel6->CPAR  = reinterpret_cast<uint32_t>(&USART2->DR);
    DMA1_Channel6->CMAR  = reinterpret_cast<uint32_t>(g_usart2RxBuf);
    DMA1_Channel6->CNDTR = RX_RING_SIZE;
    DMA1_Channel6->CCR   = DMA_CCR_MINC | DMA_CCR_CIRC | DMA_CCR_EN;
    g_usart2RxTail       = 0;

    // 5. Configure USART2 strictly in RX-only 9600 8N1 mode with DMA RX (TE = 0!).
    USART2->CR1 = 0;
    USART2->CR2 = 0;
    USART2->CR3 = USART_CR3_DMAR;
    uint32_t pclk1 = HAL_RCC_GetPCLK1Freq();
    USART2->BRR = (pclk1 + (BAUD_RATE / 2UL)) / BAUD_RATE;

    // Flush any stale SR/DR state
    (void)USART2->SR;
    (void)USART2->DR;

    // Enable Receiver + USART only (NO TE!)
    USART2->CR1 = USART_CR1_UE | USART_CR1_RE;
#endif
}

void Pms5003Driver::writeSetPin(bool high) {
#if defined(STM32F1xx)
    HAL_GPIO_WritePin(GPIOA, GPIO_PIN_4, high ? GPIO_PIN_SET : GPIO_PIN_RESET);
#else
    (void)high;
#endif
}

bool Pms5003Driver::popRxByte(uint8_t& outByte) {
#if defined(STM32F1xx)
    uint16_t head = usart2DmaHead();
    if (g_usart2RxTail == head) {
        return false;
    }
    outByte = g_usart2RxBuf[g_usart2RxTail];
    g_usart2RxTail = static_cast<uint16_t>((g_usart2RxTail + 1U) & RX_RING_MASK);
    return true;
#else
    (void)outByte;
    return false;
#endif
}

void Pms5003Driver::init(env_core::EnvCore& core, uint32_t nowMs) {
    core_     = &core;
    sleeping_ = false;
    parser_.reset();
    initHardware();
    core_->initPm(nowMs);

    lastUiState_      = 0xFF;
    lastWarmupSec_    = 0xFF;
    lastUiPm25_       = 0xFFFF;
    lastUiPm10_       = 0xFFFF;
    lastUiSampleMs_   = 0;
    lastUiErrCount_   = 0;
    lastUiFrameCount_ = 0;
}

void Pms5003Driver::setSleeping(bool sleeping, uint32_t nowMs) {
    if (!core_) return;
    sleeping_ = sleeping;
    writeSetPin(!sleeping);
    parser_.reset();
#if defined(STM32F1xx)
    usart2RingClear();
#endif
    core_->setPmSleeping(sleeping, nowMs);
}

void Pms5003Driver::feedByte(uint8_t byte, uint32_t nowMs) {
    if (!core_ || sleeping_) return;
    uint8_t frame[env_core::PMS5003_FRAME_LEN];
    env_core::Pms5003StreamParser::FeedResult res = parser_.feedByte(byte, nowMs, frame);
    if (res == env_core::Pms5003StreamParser::FEED_FRAME_OK) {
        (void)core_->ingestPms5003Raw(frame, nowMs);
    } else if (res == env_core::Pms5003StreamParser::FEED_FRAME_ERR) {
        core_->reportPmFrameError(nowMs);
    }
}

bool Pms5003Driver::poll(uint32_t nowMs) {
    if (!core_) return false;

#if defined(STM32F1xx)
    uint32_t sr = USART2->SR;
    if (sr & USART_SR_ORE) {
        (void)USART2->DR;
        core_->reportPmRxOverflow();
    }

    uint8_t b = 0;
    uint16_t budget = RX_RING_SIZE;
    while (budget-- > 0 && popRxByte(b)) {
        if (!sleeping_) {
            feedByte(b, nowMs);
        }
    }
#endif

    const env_core::EnvSnapshot& s = core_->snapshot();
    uint8_t warmSec = core_->pmWarmupRemainSec(nowMs);
    bool changed = (lastUiState_ != static_cast<uint8_t>(s.pm.state)) ||
                   (lastWarmupSec_ != warmSec) ||
                   (lastUiPm25_ != s.pm25Ug) ||
                   (lastUiPm10_ != s.pm10Ug) ||
                   (lastUiSampleMs_ != s.pm.sampleMs) ||
                   (lastUiErrCount_ != s.pm.errCount) ||
                   (lastUiFrameCount_ != s.diag.pmFrameCount);
    if (changed) {
        lastUiState_      = static_cast<uint8_t>(s.pm.state);
        lastWarmupSec_    = warmSec;
        lastUiPm25_       = s.pm25Ug;
        lastUiPm10_       = s.pm10Ug;
        lastUiSampleMs_   = s.pm.sampleMs;
        lastUiErrCount_   = s.pm.errCount;
        lastUiFrameCount_ = s.diag.pmFrameCount;
    }
    return changed;
}
