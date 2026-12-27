#pragma once

#include <Arduino.h>
#include <stddef.h>
#include <stdint.h>

// Open-drain software I2C (<= 100 kHz) for MiniSTM32 V3.5 P5 (PC11=SDA, PC12=SCL)
// Shared with onboard AT24C02 (0x50): never disables global interrupts, supports
// clock-stretching timeout and 9-clock bus recovery.
class SoftI2c {
public:
    SoftI2c(uint32_t sdaPin, uint32_t sclPin, uint16_t halfPeriodUs = 6);

    void begin();
    void recover();

    // Guaranteed read-only probe (sends addr+READ, NACKs 1 byte, STOP).
    // Safe for AT24C02 EEPROM (0x50) — never issues a write bit.
    bool probeReadOnly(uint8_t addr7);

    // Standard zero-byte write ping (START + addr+WRITE + STOP).
    bool probeWritePing(uint8_t addr7);

    bool writeBytes(uint8_t addr7, const uint8_t* data, size_t len);
    bool readBytes(uint8_t addr7, uint8_t* buf, size_t len);

private:
    bool sclHighWait();
    void sdaHigh();
    void sdaLow();
    void sclLow();
    bool startCond();
    void stopCond();
    bool writeByte(uint8_t b);
    bool readByte(uint8_t& outByte, bool sendAck);

    uint32_t sdaPin_;
    uint32_t sclPin_;
    uint16_t halfUs_;
};
