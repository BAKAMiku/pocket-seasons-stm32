#include "scd40_driver.h"

namespace {
constexpr uint16_t CMD_START_PERIODIC      = 0x21B1u; // 5 s normal periodic mode
constexpr uint16_t CMD_STOP_PERIODIC       = 0x3F86u; // requires >= 500 ms wait
constexpr uint16_t CMD_GET_DATA_READY      = 0xE4B8u; // requires >= 1 ms wait
constexpr uint16_t CMD_READ_MEASUREMENT    = 0xEC05u; // requires >= 1 ms wait

constexpr uint32_t BOOT_WAIT_MS            = 1000UL;
constexpr uint32_t STOP_WAIT_MS            = 550UL;
constexpr uint32_t CMD_READ_WAIT_MS        = 2UL;
constexpr uint32_t READY_POLL_INTERVAL_MS  = 1000UL;
constexpr uint32_t FAULT_RETRY_MS          = 5000UL;
constexpr uint32_t NO_SAMPLE_GRACE_MS      = 5000UL; // Recover at timeoutMs() + 5 s (20 s for 5 s period)
} // namespace

Scd40Driver::Scd40Driver()
    : i2c_(PIN_P5_SDA, PIN_P5_SCL, 6),
      core_(),
      state_(ST_BOOT_WAIT),
      stateTsMs_(0),
      nextPollMs_(0),
      measStartMs_(0),
      hasValidSinceStart_(false),
      lastUiState_(0xFF),
      lastUiSampleMs_(0),
      lastUiErrCount_(0),
      lastUiTrendCount_(0) {}

void Scd40Driver::init(uint32_t nowMs) {
    i2c_.begin();
    core_.init(nowMs, env_core::DEFAULT_PERIOD_MS, env_core::DEFAULT_ALLOWED_MISS);
    state_              = ST_BOOT_WAIT;
    stateTsMs_          = nowMs;
    nextPollMs_         = nowMs + BOOT_WAIT_MS;
    measStartMs_        = nowMs;
    hasValidSinceStart_ = false;
    lastUiState_        = 0xFF;
    lastUiSampleMs_     = 0;
    lastUiErrCount_     = 0;
    lastUiTrendCount_   = 0;
}

void Scd40Driver::setSleeping(bool sleeping, uint32_t nowMs) {
    core_.setScd40Sleeping(sleeping, nowMs);
    if (!sleeping) {
        measStartMs_        = nowMs;
        hasValidSinceStart_ = false;
        if (state_ == ST_IDLE_POLL || state_ == ST_WAIT_READY_READ || state_ == ST_WAIT_MEAS_READ) {
            state_      = ST_IDLE_POLL;
            nextPollMs_ = nowMs + READY_POLL_INTERVAL_MS;
        }
    }
}

bool Scd40Driver::shouldRecoverNoSample(uint32_t nowMs) const {
    const env_core::EnvSnapshot& s = core_.snapshot();
    if (s.co2.state == env_core::ENV_SLEEPING) {
        return false;
    }
    uint32_t recoverLimitMs = core_.timeoutMs() + NO_SAMPLE_GRACE_MS;
    if (!hasValidSinceStart_) {
        return (uint32_t)(nowMs - measStartMs_) >= recoverLimitMs;
    }
    return (uint32_t)(nowMs - s.co2.lastValidMs) >= recoverLimitMs;
}

bool Scd40Driver::sendCmd(uint16_t cmd) {
    uint8_t buf[2] = {
        (uint8_t)((cmd >> 8) & 0xFFu),
        (uint8_t)(cmd & 0xFFu),
    };
    return i2c_.writeBytes(ADDR_SCD40, buf, sizeof(buf));
}

void Scd40Driver::enterFaultBackoff(uint32_t nowMs) {
    state_     = ST_FAULT_BACKOFF;
    stateTsMs_ = nowMs;
}

bool Scd40Driver::poll(uint32_t nowMs) {
    core_.tick(nowMs);

#if defined(ENV_DEMO_MODE) && (ENV_DEMO_MODE != 0)
    // Explicit DEMO build only (disabled by default in real firmware)
    if ((uint32_t)(nowMs - nextPollMs_) >= env_core::DEFAULT_PERIOD_MS) {
        nextPollMs_ = nowMs;
        static uint16_t step = 0;
        uint16_t co2 = (uint16_t)(580 + ((step * 37) % 360));
        uint16_t rawT = (uint16_t)(((245 + (int)(step % 20) - 10 + 450) * 65535L) / 1750L);
        uint16_t rawRh = (uint16_t)(((480 + (int)(step % 30) - 15) * 65535L) / 1000L);
        step++;

        uint8_t raw[9];
        raw[0] = (uint8_t)(co2 >> 8);
        raw[1] = (uint8_t)(co2 & 0xFF);
        raw[2] = env_core::scd40Crc8(&raw[0], 2);
        raw[3] = (uint8_t)(rawT >> 8);
        raw[4] = (uint8_t)(rawT & 0xFF);
        raw[5] = env_core::scd40Crc8(&raw[3], 2);
        raw[6] = (uint8_t)(rawRh >> 8);
        raw[7] = (uint8_t)(rawRh & 0xFF);
        raw[8] = env_core::scd40Crc8(&raw[6], 2);
        core_.setBusProbeResult(true, true);
        (void)core_.ingestScd40Raw(raw, nowMs);
    }
#else
    if (core_.snapshot().co2.state != env_core::ENV_SLEEPING) {
    switch (state_) {
        case ST_BOOT_WAIT:
            if ((uint32_t)(nowMs - stateTsMs_) >= BOOT_WAIT_MS) {
                state_ = ST_BUS_PROBE;
            }
            break;

        case ST_BUS_PROBE: {
            i2c_.recover();
            bool eepromAck = i2c_.probeReadOnly(ADDR_EEPROM_24C02);
            bool scd40Ack  = i2c_.probeWritePing(ADDR_SCD40);
            core_.setBusProbeResult(eepromAck, scd40Ack);
            if (scd40Ack) {
                state_ = ST_SEND_STOP;
            } else {
                core_.reportScd40BusError(nowMs);
                enterFaultBackoff(nowMs);
            }
            break;
        }

        case ST_SEND_STOP:
            // Stop periodic measurement first in case only STM32 reset while SCD40 stayed powered
            (void)sendCmd(CMD_STOP_PERIODIC);
            state_     = ST_STOP_WAIT;
            stateTsMs_ = nowMs;
            break;

        case ST_STOP_WAIT:
            if ((uint32_t)(nowMs - stateTsMs_) >= STOP_WAIT_MS) {
                state_ = ST_START_MEAS;
            }
            break;

        case ST_START_MEAS:
            if (sendCmd(CMD_START_PERIODIC)) {
                state_              = ST_IDLE_POLL;
                stateTsMs_          = nowMs;
                measStartMs_        = nowMs;
                hasValidSinceStart_ = false;
                nextPollMs_         = nowMs + READY_POLL_INTERVAL_MS;
            } else {
                core_.reportScd40BusError(nowMs);
                enterFaultBackoff(nowMs);
            }
            break;

        case ST_IDLE_POLL:
            if (shouldRecoverNoSample(nowMs)) {
                enterFaultBackoff(nowMs);
                break;
            }
            if ((int32_t)(nowMs - nextPollMs_) >= 0) {
                if (sendCmd(CMD_GET_DATA_READY)) {
                    state_     = ST_WAIT_READY_READ;
                    stateTsMs_ = nowMs;
                } else {
                    core_.reportScd40BusError(nowMs);
                    if (core_.snapshot().co2.state == env_core::ENV_FAULT) {
                        enterFaultBackoff(nowMs);
                    } else {
                        nextPollMs_ = nowMs + READY_POLL_INTERVAL_MS;
                    }
                }
            }
            break;

        case ST_WAIT_READY_READ:
            if ((uint32_t)(nowMs - stateTsMs_) >= CMD_READ_WAIT_MS) {
                uint8_t readyRaw[3] = { 0, 0, 0 };
                bool ready = false;
                if (!i2c_.readBytes(ADDR_SCD40, readyRaw, sizeof(readyRaw))) {
                    core_.reportScd40BusError(nowMs);
                    if (core_.snapshot().co2.state == env_core::ENV_FAULT) {
                        enterFaultBackoff(nowMs);
                    } else {
                        state_      = ST_IDLE_POLL;
                        nextPollMs_ = nowMs + READY_POLL_INTERVAL_MS;
                    }
                } else if (!env_core::scd40ParseDataReady(readyRaw, ready)) {
                    core_.reportScd40BusError(nowMs);
                    if (core_.snapshot().co2.state == env_core::ENV_FAULT) {
                        enterFaultBackoff(nowMs);
                    } else {
                        state_      = ST_IDLE_POLL;
                        nextPollMs_ = nowMs + READY_POLL_INTERVAL_MS;
                    }
                } else if (ready) {
                    if (sendCmd(CMD_READ_MEASUREMENT)) {
                        state_     = ST_WAIT_MEAS_READ;
                        stateTsMs_ = nowMs;
                    } else {
                        core_.reportScd40BusError(nowMs);
                        if (core_.snapshot().co2.state == env_core::ENV_FAULT) {
                            enterFaultBackoff(nowMs);
                        } else {
                            state_      = ST_IDLE_POLL;
                            nextPollMs_ = nowMs + READY_POLL_INTERVAL_MS;
                        }
                    }
                } else {
                    if (shouldRecoverNoSample(nowMs)) {
                        enterFaultBackoff(nowMs);
                    } else {
                        state_      = ST_IDLE_POLL;
                        nextPollMs_ = nowMs + READY_POLL_INTERVAL_MS;
                    }
                }
            }
            break;

        case ST_WAIT_MEAS_READ:
            if ((uint32_t)(nowMs - stateTsMs_) >= CMD_READ_WAIT_MS) {
                uint8_t measRaw[9] = { 0 };
                if (!i2c_.readBytes(ADDR_SCD40, measRaw, sizeof(measRaw))) {
                    core_.reportScd40BusError(nowMs);
                } else if (core_.ingestScd40Raw(measRaw, nowMs)) {
                    hasValidSinceStart_ = true;
                }

                if (core_.snapshot().co2.state == env_core::ENV_FAULT ||
                    shouldRecoverNoSample(nowMs)) {
                    enterFaultBackoff(nowMs);
                } else {
                    state_      = ST_IDLE_POLL;
                    nextPollMs_ = nowMs + READY_POLL_INTERVAL_MS;
                }
            }
            break;

        case ST_FAULT_BACKOFF:
            if ((uint32_t)(nowMs - stateTsMs_) >= FAULT_RETRY_MS) {
                core_.reportScd40Recover();
                state_ = ST_BUS_PROBE;
            }
            break;
    }
    }
#endif

    const env_core::EnvSnapshot& s = core_.snapshot();
    uint8_t trendTag = (uint8_t)(s.trend1hHead ^ (uint8_t)(s.trend8hHead << 4) ^ core_.getTrend1hCount());
    bool changed = (lastUiState_ != (uint8_t)s.co2.state) ||
                   (lastUiSampleMs_ != s.co2.sampleMs) ||
                   (lastUiErrCount_ != s.co2.errCount) ||
                   (lastUiTrendCount_ != trendTag);
    if (changed) {
        lastUiState_      = (uint8_t)s.co2.state;
        lastUiSampleMs_   = s.co2.sampleMs;
        lastUiErrCount_   = s.co2.errCount;
        lastUiTrendCount_ = trendTag;
    }
    return changed;
}
