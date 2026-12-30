#pragma once

#include <Arduino.h>
#include <stdint.h>

namespace ps_proto {

constexpr uint8_t  SOF0          = 0xAA;
constexpr uint8_t  SOF1          = 0x55;
constexpr uint8_t  PROTO_VER     = 0x01;
constexpr uint16_t MAX_PAYLOAD              = 256;
constexpr uint32_t OFFLINE_MS               = 10000;
constexpr uint32_t PARTIAL_FRAME_TIMEOUT_MS = 500;

// 命令字定义（对齐 SSOT §7.2，扩展 0x05 PC 系统监控遥测）
enum Cmd : uint8_t {
    CMD_HEARTBEAT    = 0x01, // PC -> 设备
    CMD_MEDIA_META   = 0x02, // PC -> 设备
    CMD_SPECTRUM_FFT = 0x03, // PC -> 设备
    CMD_DISPLAY_CTRL = 0x04, // PC -> 设备
    CMD_SYS_STATS    = 0x05, // PC -> 设备（CPU/内存/网络/时钟 24B 紧凑遥测）
    CMD_MEDIA_DETAIL = 0x06, // PC -> 设备（音量/静音/播放态/歌名/歌手/专辑/来源）
    CMD_RAM_TOP5     = 0x07, // PC -> 设备（内存占用 Top5 进程名与 RSS MB）
    CMD_WEATHER      = 0x08, // PC -> 设备（日期/星期/实时天气/温湿度/风速/城市）
    CMD_MARKETS      = 0x09, // PC -> 设备（6 标的日内金融行情：代码/价格/涨跌幅/10点走势）
    CMD_MARKETS_1Y   = 0x0A, // PC -> 设备（6 标的年线金融行情：代码/价格/近1年涨跌幅/10点年线）
    CMD_GET_DIAG      = 0x0B, // PC -> 设备（按需查询当前设备/红外/RTC 诊断快照）
    CMD_ENV_SYNC      = 0x0C, // PC -> 设备（8B 停等离线环境补传控制：BEGIN/PULL/ACK/ABORT）
    CMD_BRIDGE_STATUS = 0x0D, // ESP32-C3 -> STM32（4B 无线桥 Wi-Fi 连接态，不刷新 PC 在线会话）
    CMD_DEV_EVENT     = 0x81, // 设备 -> PC
    CMD_DEV_INFO      = 0x82, // 设备 -> PC
    CMD_ENV_TELEMETRY = 0x83, // 设备 -> PC（12B 环境遥测：PM / CO2 / 温湿度 + 有效位掩码）
    CMD_IR_DIAG       = 0x84, // 设备 -> PC（红外接收状态与原始脉冲诊断）
    CMD_IR_PULSES     = 0x85, // 设备 -> PC（最近捕获的原始脉冲波形抓包，最多 96 点）
    CMD_RTC_DIAG      = 0x86, // 设备 -> PC（板载 LSE/LSI RTC 寄存器与走时诊断快照，24B）
    CMD_ENV_BACKLOG   = 0x87, // 设备 -> PC（停等补传响应帧：12B 头 + N*18B 记录，N <= 11）
    CMD_MCU_STATUS    = 0x88, // 设备 -> PC（16B STM32 单片机运行状态：CPU/RAM/Flash/页面/RTC/缓存/运行时长）
    CMD_WIFI_CONFIG   = 0x89, // STM32 -> ESP32-C3（预留触屏配网：ver/op/ssidLen/passLen + SSID + PASS，C3 本地消费不透传 PC）
};

enum WifiConfigOp : uint8_t {
    WIFI_CFG_SET_CONNECT   = 0, // 写入 NVS 并立即用新 SSID/密码重连
    WIFI_CFG_CLEAR_DEFAULT = 1, // 清除 NVS 恢复编译期默认凭据
    WIFI_CFG_RECONNECT     = 2, // 触发立即重连
};

// 设备上报事件类型（SSOT §7.2）
enum DevEventType : uint8_t {
    EVT_SHORT_PRESS  = 1,
    EVT_LONG_PRESS   = 2,
    EVT_DOUBLE_CLICK = 3,
    EVT_ROTATE_LEFT  = 4,
    EVT_ROTATE_RIGHT = 5,
};

struct Frame {
    uint8_t  ver;
    uint8_t  cmd;
    uint8_t  seq;
    uint16_t len;
    uint8_t  payload[MAX_PAYLOAD];
};

uint16_t crc16CcittFalse(const uint8_t* data, size_t len);

class FrameParser {
public:
    FrameParser() { reset(); rxFrames_ = 0; crcErrors_ = 0; }
    void reset();

    // 若当前停留在半帧状态且距离上一字节已超时，则丢弃残帧恢复 WAIT_SOF0
    void expirePartial(uint32_t nowMs, uint32_t timeoutMs = PARTIAL_FRAME_TIMEOUT_MS);

    // 喂入单字节；当解析到完整且 CRC 校验通过的帧时返回 true，并将结果写入 outFrame
    bool feed(uint8_t byte, Frame& outFrame);
    bool feed(uint8_t byte, Frame& outFrame, uint32_t nowMs);

    bool     hasPartial() const { return state_ != WAIT_SOF0; }
    uint32_t rxFrames()   const { return rxFrames_; }
    uint32_t crcErrors()  const { return crcErrors_; }

private:
    enum State : uint8_t {
        WAIT_SOF0,
        WAIT_SOF1,
        READ_HEADER,
        READ_PAYLOAD,
        READ_CRC_LO,
        READ_CRC_HI
    };

    State    state_;
    uint8_t  header_[5]; // VER, CMD, SEQ, LEN_LO, LEN_HI
    uint8_t  hdrIdx_;
    uint16_t payIdx_;
    uint16_t payLen_;
    uint8_t  crcLo_;
    uint32_t lastByteMs_;
    bool     hasLastByteMs_;
    uint8_t  payloadBuf_[MAX_PAYLOAD];
    uint32_t rxFrames_;
    uint32_t crcErrors_;
};

enum class PortId : uint8_t {
    PORT_NONE = 0,
    PORT_USB  = 1,
    PORT_UART = 2,
};

enum class FrameAction : uint8_t {
    IGNORE         = 0,
    DIAG_ONLY      = 1,
    ACCEPT_SESSION = 2,
};

struct SessionDecision {
    FrameAction action;
    bool        becameOnline;
    bool        sendDevInfo;
};

// 校验命令方向（仅 PC -> 设备）与载荷长度完整性
bool isValidPcCommandFrame(const Frame& f);

// 平台无关会话状态机：管理活动端口归属、在线超时清理、诊断隔离与单次 DEV_INFO 回复
class SessionState {
public:
    SessionState() : online_(false), activePort_(PortId::PORT_NONE), lastCommMs_(0) {}

    void reset() {
        online_     = false;
        activePort_ = PortId::PORT_NONE;
        lastCommMs_ = 0;
    }

    SessionDecision onFrame(PortId srcPort, const Frame& f, uint32_t nowMs);
    bool checkTimeout(uint32_t nowMs, uint32_t offlineMs = OFFLINE_MS);

    bool     online()     const { return online_; }
    PortId   activePort() const { return activePort_; }
    uint32_t lastCommMs() const { return lastCommMs_; }

private:
    bool     online_;
    PortId   activePort_;
    uint32_t lastCommMs_;
};

// CMD_ENV_TELEMETRY (0x83) 固定 12B 负载版本与有效位掩码（对齐 SSOT §4.2）
constexpr uint8_t ENV_TELEMETRY_VER       = 1;
constexpr uint8_t ENV_STATUS_PM_VALID     = 0x01;
constexpr uint8_t ENV_STATUS_CO2_VALID    = 0x02;
constexpr uint8_t ENV_STATUS_TRH_VALID    = 0x04;
constexpr uint8_t ENV_STATUS_DEMO         = 0x08;

// 向任意 Arduino Stream（Serial USB CDC 或 Serial1 USART1）发送协议帧
void sendFrame(Stream& port, uint8_t cmd, uint8_t seq, const uint8_t* payload, uint16_t len);
void sendDevEvent(Stream& port, uint8_t& seq, DevEventType evt, uint8_t mode);
void sendDevInfo(Stream& port, uint8_t& seq, uint8_t major, uint8_t minor, uint8_t patch, uint16_t width, uint16_t height);
void sendEnvTelemetry(Stream& port,
                      uint8_t& seq,
                      uint8_t statusMask,
                      uint16_t pm25,
                      uint16_t pm10,
                      uint16_t co2Ppm,
                      int16_t tempX10,
                      uint16_t humiX10);
void sendMcuStatus(Stream& port,
                   uint8_t& seq,
                   uint8_t cpuPct,
                   uint8_t ramPct,
                   uint8_t flashPct,
                   uint8_t page,
                   uint8_t rtcFlags,
                   uint16_t hotCount,
                   uint16_t coldCount,
                   uint32_t uptimeSec);
// 预留：向 ESP32-C3 发送触屏输入的 Wi-Fi SSID 与密码（通过 Serial1 发送，C3 存入 NVS 并重连）
bool sendWifiConfig(Stream& port,
                    uint8_t& seq,
                    WifiConfigOp op,
                    const char* ssid = nullptr,
                    const char* password = nullptr);

} // namespace ps_proto
