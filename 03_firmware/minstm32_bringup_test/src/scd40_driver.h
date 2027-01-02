#pragma once

#include <Arduino.h>
#include <stdint.h>

#include "env_core.h"
#include "soft_i2c.h"

// Non-blocking SCD40 driver over MiniSTM32 V3.5 P5 software I2C (PC11=SDA, PC12=SCL)
class Scd40Driver {
public:
    static constexpr uint8_t  ADDR_EEPROM_24C02 = 0x50;
    static constexpr uint8_t  ADDR_SCD40        = 0x62;
    static constexpr uint32_t PIN_P5_SDA        = PC11;
    static constexpr uint32_t PIN_P5_SCL        = PC12;

    Scd40Driver();

    void init(uint32_t nowMs);

    // Call every loop() iteration; strictly non-blocking (millis()-driven).
    // Returns true when snapshot/state changed and UI should refresh.
    bool poll(uint32_t nowMs);

    // Notify driver of planned sleep mode (skips polling and timeout recovery while sleeping).
    void setSleeping(bool sleeping, uint32_t nowMs);

    const env_core::EnvSnapshot& snapshot() const { return core_.snapshot(); }
    const env_core::EnvCore& core() const { return core_; }
    env_core::EnvCore& core() { return core_; }

private:
    enum DriverState : uint8_t {
        ST_BOOT_WAIT = 0,
        ST_BUS_PROBE,
        ST_SEND_STOP,
        ST_STOP_WAIT,
        ST_START_MEAS,
        ST_IDLE_POLL,
        ST_WAIT_READY_READ,
        ST_WAIT_MEAS_READ,
        ST_FAULT_BACKOFF,
    };

    bool sendCmd(uint16_t cmd);
    void enterFaultBackoff(uint32_t nowMs);
    bool shouldRecoverNoSample(uint32_t nowMs) const;

    SoftI2c           i2c_;
    env_core::EnvCore core_;
    DriverState       state_;
    uint32_t          stateTsMs_;
    uint32_t          nextPollMs_;
    uint32_t          measStartMs_;
    bool              hasValidSinceStart_;
    uint8_t           lastUiState_;
    uint32_t          lastUiSampleMs_;
    uint32_t          lastUiErrCount_;
    uint8_t           lastUiTrendCount_;
};
