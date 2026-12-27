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

} // namespace ps_proto
