#include "soft_i2c.h"

namespace {
constexpr uint16_t CLOCK_STRETCH_TIMEOUT_US = 2000;
}

SoftI2c::SoftI2c(uint32_t sdaPin, uint32_t sclPin, uint16_t halfPeriodUs)
    : sdaPin_(sdaPin), sclPin_(sclPin), halfUs_(halfPeriodUs < 5 ? 5 : halfPeriodUs) {}

void SoftI2c::begin() {
    pinMode(sdaPin_, OUTPUT_OPEN_DRAIN);
    pinMode(sclPin_, OUTPUT_OPEN_DRAIN);
    digitalWrite(sdaPin_, HIGH);
    digitalWrite(sclPin_, HIGH);
    delayMicroseconds(halfUs_ * 2);
}

void SoftI2c::sdaHigh() {
    digitalWrite(sdaPin_, HIGH);
}

void SoftI2c::sdaLow() {
    digitalWrite(sdaPin_, LOW);
}

void SoftI2c::sclLow() {
    digitalWrite(sclPin_, LOW);
}

bool SoftI2c::sclHighWait() {
    digitalWrite(sclPin_, HIGH);
    uint32_t startUs = micros();
    while (digitalRead(sclPin_) == LOW) {
        if ((uint32_t)(micros() - startUs) >= CLOCK_STRETCH_TIMEOUT_US) {
            return false;
        }
    }
    return true;
}

void SoftI2c::recover() {
    sdaHigh();
    delayMicroseconds(halfUs_);
    for (uint8_t i = 0; i < 9; i++) {
        if (digitalRead(sdaPin_) == HIGH) {
            break;
        }
        sclLow();
        delayMicroseconds(halfUs_);
        (void)sclHighWait();
        delayMicroseconds(halfUs_);
    }
    stopCond();
}

bool SoftI2c::startCond() {
    sdaHigh();
    if (!sclHighWait()) return false;
    delayMicroseconds(halfUs_);
    sdaLow();
    delayMicroseconds(halfUs_);
    sclLow();
    delayMicroseconds(halfUs_);
    return true;
}

void SoftI2c::stopCond() {
    sdaLow();
    delayMicroseconds(halfUs_);
    (void)sclHighWait();
    delayMicroseconds(halfUs_);
    sdaHigh();
    delayMicroseconds(halfUs_);
}

bool SoftI2c::writeByte(uint8_t b) {
    for (uint8_t mask = 0x80u; mask != 0u; mask >>= 1) {
        if (b & mask) sdaHigh();
        else          sdaLow();
        delayMicroseconds(halfUs_);
        if (!sclHighWait()) return false;
        delayMicroseconds(halfUs_);
        sclLow();
    }
    // Release SDA and read ACK (LOW = ACK)
    sdaHigh();
    delayMicroseconds(halfUs_);
    if (!sclHighWait()) return false;
    delayMicroseconds(halfUs_);
    bool ack = (digitalRead(sdaPin_) == LOW);
    sclLow();
    delayMicroseconds(halfUs_);
    return ack;
}

bool SoftI2c::readByte(uint8_t& outByte, bool sendAck) {
    uint8_t val = 0;
    sdaHigh();
    for (uint8_t i = 0; i < 8; i++) {
        val <<= 1;
        delayMicroseconds(halfUs_);
        if (!sclHighWait()) return false;
        delayMicroseconds(halfUs_);
        if (digitalRead(sdaPin_) == HIGH) {
            val |= 1u;
        }
        sclLow();
    }
    if (sendAck) sdaLow();
    else         sdaHigh();
    delayMicroseconds(halfUs_);
    if (!sclHighWait()) return false;
    delayMicroseconds(halfUs_);
    sclLow();
    sdaHigh();
    delayMicroseconds(halfUs_);
    outByte = val;
    return true;
}

bool SoftI2c::probeReadOnly(uint8_t addr7) {
    if (!startCond()) {
        stopCond();
        return false;
    }
    bool ack = writeByte((uint8_t)((addr7 << 1) | 0x01u));
    if (ack) {
        uint8_t dummy = 0;
        (void)readByte(dummy, false); // NACK to end read cleanly
    }
    stopCond();
    return ack;
}

bool SoftI2c::probeWritePing(uint8_t addr7) {
    if (!startCond()) {
        stopCond();
        return false;
    }
    bool ack = writeByte((uint8_t)(addr7 << 1));
    stopCond();
    return ack;
}

bool SoftI2c::writeBytes(uint8_t addr7, const uint8_t* data, size_t len) {
    if (!startCond()) {
        stopCond();
        return false;
    }
    if (!writeByte((uint8_t)(addr7 << 1))) {
        stopCond();
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        if (!writeByte(data[i])) {
            stopCond();
            return false;
        }
    }
    stopCond();
    return true;
}

bool SoftI2c::readBytes(uint8_t addr7, uint8_t* buf, size_t len) {
    if (!buf || len == 0) return false;
    if (!startCond()) {
        stopCond();
        return false;
    }
    if (!writeByte((uint8_t)((addr7 << 1) | 0x01u))) {
        stopCond();
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        bool sendAck = (i + 1 < len);
        if (!readByte(buf[i], sendAck)) {
            stopCond();
            return false;
        }
    }
    stopCond();
    return true;
}
