#pragma once

#include <stdint.h>

struct RtcDateTime {
    bool     valid;
    uint16_t year;    // 2000..2099
    uint8_t  month;   // 1..12
    uint8_t  day;     // 1..31
    uint8_t  weekday; // 0=MON .. 6=SUN
    uint8_t  hour;    // 0..23
    uint8_t  minute;  // 0..59
    uint8_t  second;  // 0..59
};

enum RtcSource : uint8_t {
    RTC_SRC_NONE = 0,
    RTC_SRC_LSE  = 1, // 外部 32.768 kHz 晶振（CR1220 掉电保持）
    RTC_SRC_LSI  = 2  // 内部 40 kHz RC 兜底（仅上电期间走时）
};

struct RtcDiag {
    uint8_t  source;   // RtcSource
    uint8_t  ready;
    uint8_t  synced;
    uint8_t  dtValid;
    uint16_t dr1;
    uint16_t dr2;
    uint32_t bdcr;
    uint32_t counter;
    uint16_t year;
    uint8_t  month;
    uint8_t  day;
    uint8_t  weekday;
    uint8_t  hour;
    uint8_t  minute;
    uint8_t  second;
};

// 初始化 STM32F103 硬件 RTC 与备份域（若 CR1220 已保持有效时间则不复位）
void rtcClockInit();

// 当前 RTC 时钟源与时间有效性状态
RtcSource rtcClockSource();
bool      rtcClockIsSynced();
uint32_t  rtcClockGetCounter();

// 读取当前本地日期与时间
bool rtcClockGet(RtcDateTime& outDt);

// 读取底层寄存器诊断快照（用于串口核验 LSE/LSI、备份寄存器与计数器）
void rtcClockGetDiag(RtcDiag& outDiag);

// 按 PC 完整日期时间同步硬件 RTC（仅在未同步或误差 >= 2 秒时写入）
void rtcClockSync(uint16_t year, uint8_t month, uint8_t day,
                  uint8_t hour, uint8_t minute, uint8_t second);
