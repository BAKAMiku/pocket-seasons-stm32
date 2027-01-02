#pragma once

#include <Arduino.h>
#include <stdint.h>

#include "env_core.h"

/**
 * Plantower PMS5003 RX-only hardware driver for MiniSTM32 V3.5 (STM32F103RCT6).
 *
 * Pin contract (SSOT v2.1 §2.2):
 *   - PA3 (USART2_RX): RX-only 9600 8N1 (SD card slot MUST be empty & SD disabled)
 *   - PA2 (W25Q64_CS): Explicitly held HIGH as GPIO output; USART2 TX & SPI1 disabled
 *   - PA4 (PM_SET)   : HIGH = active (fan running), LOW = sleep (fan stopped)
 */
class Pms5003Driver {
public:
    static constexpr uint32_t BAUD_RATE = 9600UL;

    Pms5003Driver();

    // Bind to shared EnvCore, configure PA2/PA3/PA4 + USART2 RX-only, and start 30s warmup.
    void init(env_core::EnvCore& core, uint32_t nowMs);

    // Drain UART RX ring buffer non-blockingly and update shared EnvCore.
    // Returns true when PM state, reading, warmup countdown, or error count changed.
    bool poll(uint32_t nowMs);

    // Control PMS5003 SET pin (PA4): sleeping=true -> LOW (fan off), sleeping=false -> HIGH (30s warmup).
    void setSleeping(bool sleeping, uint32_t nowMs);
    bool isSleeping() const { return sleeping_; }

    // Feed a single byte directly (useful for host replay tests without hardware UART).
    void feedByte(uint8_t byte, uint32_t nowMs);

private:
    void initHardware();
    void writeSetPin(bool high);
    bool popRxByte(uint8_t& outByte);

    env_core::EnvCore*            core_;
    env_core::Pms5003StreamParser parser_;
    bool                          sleeping_;
    uint8_t                       lastUiState_;
    uint8_t                       lastWarmupSec_;
    uint16_t                      lastUiPm25_;
    uint16_t                      lastUiPm10_;
    uint32_t                      lastUiSampleMs_;
    uint32_t                      lastUiErrCount_;
    uint32_t                      lastUiFrameCount_;
};
