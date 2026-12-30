/**
 * 桌面四季（Pocket Seasons）USB CDC 二进制紧凑帧协议实现（SSOT §7.2）
 */

#include "protocol_cdc.h"
#include <string.h>

namespace ps_proto {

uint16_t crc16CcittFalse(const uint8_t* data, size_t len) {
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint16_t)data[i] << 8;
        for (uint8_t bit = 0; bit < 8; bit++) {
            if (crc & 0x8000) {
                crc = (uint16_t)((crc << 1) ^ 0x1021);
            } else {
                crc = (uint16_t)(crc << 1);
            }
        }
    }
    return crc;
}

void FrameParser::reset() {
    state_ = WAIT_SOF0;
    hdrIdx_ = 0;
    payIdx_ = 0;
    payLen_ = 0;
    crcLo_ = 0;
    lastByteMs_ = 0;
    hasLastByteMs_ = false;
}

void FrameParser::expirePartial(uint32_t nowMs, uint32_t timeoutMs) {
    if (state_ != WAIT_SOF0 && hasLastByteMs_ &&
        (uint32_t)(nowMs - lastByteMs_) >= timeoutMs) {
        reset();
    }
}

bool FrameParser::feed(uint8_t byte, Frame& outFrame, uint32_t nowMs) {
    expirePartial(nowMs, PARTIAL_FRAME_TIMEOUT_MS);
    bool ok = feed(byte, outFrame);
    if (state_ != WAIT_SOF0) {
        lastByteMs_ = nowMs;
        hasLastByteMs_ = true;
    } else {
        hasLastByteMs_ = false;
    }
    return ok;
}

bool FrameParser::feed(uint8_t byte, Frame& outFrame) {
    switch (state_) {
        case WAIT_SOF0:
            if (byte == SOF0) {
                state_ = WAIT_SOF1;
            }
            return false;

        case WAIT_SOF1:
            if (byte == SOF1) {
                hdrIdx_ = 0;
                state_ = READ_HEADER;
            } else if (byte != SOF0) {
                state_ = WAIT_SOF0;
            }
            return false;

        case READ_HEADER:
            header_[hdrIdx_++] = byte;
            if (hdrIdx_ >= 5) {
                uint8_t ver = header_[0];
                payLen_ = (uint16_t)header_[3] | ((uint16_t)header_[4] << 8);
                if (ver != PROTO_VER || payLen_ > MAX_PAYLOAD) {
                    crcErrors_++;
                    reset();
                    return false;
                }
                payIdx_ = 0;
                state_ = (payLen_ > 0) ? READ_PAYLOAD : READ_CRC_LO;
            }
            return false;

        case READ_PAYLOAD:
            payloadBuf_[payIdx_++] = byte;
            if (payIdx_ >= payLen_) {
                state_ = READ_CRC_LO;
            }
            return false;

        case READ_CRC_LO:
            crcLo_ = byte;
            state_ = READ_CRC_HI;
            return false;

        case READ_CRC_HI: {
            uint16_t rxCrc = (uint16_t)crcLo_ | ((uint16_t)byte << 8);
            // 校验范围：VER..PAYLOAD 末尾
            uint16_t calc = 0xFFFF;
            for (uint8_t i = 0; i < 5; i++) {
                calc ^= (uint16_t)header_[i] << 8;
                for (uint8_t b = 0; b < 8; b++) {
                    calc = (calc & 0x8000) ? (uint16_t)((calc << 1) ^ 0x1021) : (uint16_t)(calc << 1);
                }
            }
            for (uint16_t i = 0; i < payLen_; i++) {
                calc ^= (uint16_t)payloadBuf_[i] << 8;
                for (uint8_t b = 0; b < 8; b++) {
                    calc = (calc & 0x8000) ? (uint16_t)((calc << 1) ^ 0x1021) : (uint16_t)(calc << 1);
                }
            }

            if (calc != rxCrc) {
                crcErrors_++;
                reset();
                return false;
            }

            outFrame.ver = header_[0];
            outFrame.cmd = header_[1];
            outFrame.seq = header_[2];
            outFrame.len = payLen_;
            if (payLen_ > 0) {
                memcpy(outFrame.payload, payloadBuf_, payLen_);
            }
            rxFrames_++;
            reset();
            return true;
        }
    }

    reset();
    return false;
}

void sendFrame(Stream& port, uint8_t cmd, uint8_t seq, const uint8_t* payload, uint16_t len) {
    if (len > MAX_PAYLOAD) len = MAX_PAYLOAD;

    uint8_t hdr[7];
    hdr[0] = SOF0;
    hdr[1] = SOF1;
    hdr[2] = PROTO_VER;
    hdr[3] = cmd;
    hdr[4] = seq;
    hdr[5] = (uint8_t)(len & 0xFF);
    hdr[6] = (uint8_t)((len >> 8) & 0xFF);

    uint16_t crc = 0xFFFF;
    for (uint8_t i = 2; i < 7; i++) {
        crc ^= (uint16_t)hdr[i] << 8;
        for (uint8_t b = 0; b < 8; b++) {
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
        }
    }
    for (uint16_t i = 0; i < len; i++) {
        crc ^= (uint16_t)payload[i] << 8;
        for (uint8_t b = 0; b < 8; b++) {
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
        }
    }

    uint8_t tail[2] = { (uint8_t)(crc & 0xFF), (uint8_t)((crc >> 8) & 0xFF) };

    port.write(hdr, sizeof(hdr));
    if (len > 0 && payload != nullptr) {
        port.write(payload, len);
    }
    port.write(tail, sizeof(tail));
}

void sendDevEvent(Stream& port, uint8_t& seq, DevEventType evt, uint8_t mode) {
    uint8_t payload[2] = { static_cast<uint8_t>(evt), mode };
    sendFrame(port, CMD_DEV_EVENT, seq++, payload, sizeof(payload));
}

void sendDevInfo(Stream& port, uint8_t& seq, uint8_t major, uint8_t minor, uint8_t patch, uint16_t width, uint16_t height) {
    uint8_t payload[8] = {
        major,
        minor,
        patch,
        PROTO_VER,
        (uint8_t)(width & 0xFF),
        (uint8_t)((width >> 8) & 0xFF),
        (uint8_t)(height & 0xFF),
        (uint8_t)((height >> 8) & 0xFF),
    };
    sendFrame(port, CMD_DEV_INFO, seq++, payload, sizeof(payload));
}

void sendEnvTelemetry(Stream& port,
                      uint8_t& seq,
                      uint8_t statusMask,
                      uint16_t pm25,
                      uint16_t pm10,
                      uint16_t co2Ppm,
                      int16_t tempX10,
                      uint16_t humiX10) {
    const uint8_t status = static_cast<uint8_t>(statusMask & 0x0Fu);
    const uint16_t outPm25 = (status & ENV_STATUS_PM_VALID) ? pm25 : 0u;
    const uint16_t outPm10 = (status & ENV_STATUS_PM_VALID) ? pm10 : 0u;
    const uint16_t outCo2  = (status & ENV_STATUS_CO2_VALID) ? co2Ppm : 0u;
    const uint16_t outTemp = (status & ENV_STATUS_TRH_VALID) ? static_cast<uint16_t>(tempX10) : 0u;
    const uint16_t outHumi = (status & ENV_STATUS_TRH_VALID) ? humiX10 : 0u;

    uint8_t payload[12] = {
        ENV_TELEMETRY_VER,
        status,
        static_cast<uint8_t>(outPm25 & 0xFFu),
        static_cast<uint8_t>((outPm25 >> 8) & 0xFFu),
        static_cast<uint8_t>(outPm10 & 0xFFu),
        static_cast<uint8_t>((outPm10 >> 8) & 0xFFu),
        static_cast<uint8_t>(outCo2 & 0xFFu),
        static_cast<uint8_t>((outCo2 >> 8) & 0xFFu),
        static_cast<uint8_t>(outTemp & 0xFFu),
        static_cast<uint8_t>((outTemp >> 8) & 0xFFu),
        static_cast<uint8_t>(outHumi & 0xFFu),
        static_cast<uint8_t>((outHumi >> 8) & 0xFFu),
    };
    sendFrame(port, CMD_ENV_TELEMETRY, seq++, payload, sizeof(payload));
}

void sendMcuStatus(Stream& port,
                   uint8_t& seq,
                   uint8_t cpuPct,
                   uint8_t ramPct,
                   uint8_t flashPct,
                   uint8_t page,
                   uint8_t rtcFlags,
                   uint16_t hotCount,
                   uint16_t coldCount,
                   uint32_t uptimeSec) {
    uint8_t payload[16] = {
        1u, // ver
        cpuPct,
        ramPct,
        flashPct,
        page,
        rtcFlags,
        static_cast<uint8_t>(hotCount & 0xFFu),
        static_cast<uint8_t>((hotCount >> 8) & 0xFFu),
        static_cast<uint8_t>(coldCount & 0xFFu),
        static_cast<uint8_t>((coldCount >> 8) & 0xFFu),
        static_cast<uint8_t>(uptimeSec & 0xFFu),
        static_cast<uint8_t>((uptimeSec >> 8) & 0xFFu),
        static_cast<uint8_t>((uptimeSec >> 16) & 0xFFu),
        static_cast<uint8_t>((uptimeSec >> 24) & 0xFFu),
        0u,
        0u,
    };
    sendFrame(port, CMD_MCU_STATUS, seq++, payload, sizeof(payload));
}

bool sendWifiConfig(Stream& port,
                    uint8_t& seq,
                    WifiConfigOp op,
                    const char* ssid,
                    const char* password) {
    uint8_t ssidLen = 0;
    uint8_t passLen = 0;
    if (op == WIFI_CFG_SET_CONNECT) {
        if (ssid == nullptr) return false;
        size_t sl = strlen(ssid);
        size_t pl = (password != nullptr) ? strlen(password) : 0;
        if (sl == 0 || sl > 32 || pl > 64) return false;
        ssidLen = static_cast<uint8_t>(sl);
        passLen = static_cast<uint8_t>(pl);
    }

    uint8_t payload[4 + 32 + 64];
    payload[0] = 1u; // ver
    payload[1] = static_cast<uint8_t>(op);
    payload[2] = ssidLen;
    payload[3] = passLen;
    if (ssidLen > 0) memcpy(&payload[4], ssid, ssidLen);
    if (passLen > 0) memcpy(&payload[4 + ssidLen], password, passLen);

    sendFrame(port, CMD_WIFI_CONFIG, seq++, payload, static_cast<uint16_t>(4u + ssidLen + passLen));
    return true;
}

bool isValidPcCommandFrame(const Frame& f) {
    if (f.ver != PROTO_VER || f.len > MAX_PAYLOAD) {
        return false;
    }
    switch (f.cmd) {
        case CMD_HEARTBEAT:
            return (f.len == 0 || f.len == 4);
        case CMD_MEDIA_META:
            return (f.len >= 3);
        case CMD_SPECTRUM_FFT:
            return (f.len == 16);
        case CMD_DISPLAY_CTRL:
            return (f.len >= 1);
        case CMD_SYS_STATS:
            return (f.len == 24);
        case CMD_MEDIA_DETAIL:
            if (f.len < 7) return false;
            return ((uint32_t)7 + f.payload[3] + f.payload[4] + f.payload[5] + f.payload[6] == f.len);
        case CMD_RAM_TOP5: {
            if (f.len < 1) return false;
            uint8_t cnt = f.payload[0];
            if (cnt > 5) return false;
            uint32_t off = 1;
            for (uint8_t i = 0; i < cnt; i++) {
                if (off + 5 > f.len) return false;
                uint8_t nlen = f.payload[off + 4];
                off += 5U + nlen;
                if (off > f.len) return false;
            }
            return (off == f.len);
        }
        case CMD_WEATHER:
            if (f.len < 14) return false;
            return ((uint32_t)14 + f.payload[12] + f.payload[13] <= f.len);
        case CMD_MARKETS:
        case CMD_MARKETS_1Y: {
            if (f.len < 1) return false;
            uint8_t cnt = f.payload[0];
            if (cnt > 6) return false;
            return (f.len == (uint16_t)(1U + (uint16_t)cnt * 29U));
        }
        case CMD_GET_DIAG:
            return (f.len <= 1);
        case CMD_ENV_SYNC:
            return (f.len == 8);
        case CMD_BRIDGE_STATUS:
            return (f.len >= 2);
        default:
            return false;
    }
}

SessionDecision SessionState::onFrame(PortId srcPort, const Frame& f, uint32_t nowMs) {
    SessionDecision dec{ FrameAction::IGNORE, false, false };
    if (srcPort == PortId::PORT_NONE || !isValidPcCommandFrame(f)) {
        return dec;
    }

    // 诊断请求仅原路回复，不建立/接管/延长业务会话
    if (f.cmd == CMD_GET_DIAG) {
        dec.action = FrameAction::DIAG_ONLY;
        return dec;
    }

    // 已有活动端口时，拒绝另一端口抢占当前会话（需等待原会话超时释放）
    if (online_ && activePort_ != PortId::PORT_NONE && activePort_ != srcPort) {
        return dec;
    }

    bool wasOffline = !online_;
    online_         = true;
    activePort_     = srcPort;
    lastCommMs_     = nowMs;

    dec.action       = FrameAction::ACCEPT_SESSION;
    dec.becameOnline = wasOffline;
    dec.sendDevInfo  = wasOffline || (f.cmd == CMD_HEARTBEAT && f.len == 0);
    return dec;
}

bool SessionState::checkTimeout(uint32_t nowMs, uint32_t offlineMs) {
    if (online_ && ((int32_t)(nowMs - lastCommMs_) > (int32_t)offlineMs)) {
        online_     = false;
        activePort_ = PortId::PORT_NONE;
        return true;
    }
    return false;
}

} // namespace ps_proto
