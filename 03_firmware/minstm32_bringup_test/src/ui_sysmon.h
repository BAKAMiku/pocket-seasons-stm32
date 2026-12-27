#pragma once

#include <stdint.h>

constexpr uint8_t RAM_TOP_MAX = 5;

struct RamTopApp {
    char     name[13]; // 最多 12 ASCII 字符 + '\0'
    uint32_t memMb;    // RSS 内存占用 (MB)
};

struct SysStats {
    uint8_t   cpuPct;                  // 0..100
    uint8_t   ramPct;                  // 0..100
    uint16_t  cpuMhz;                  // e.g. 3800
    uint32_t  ramUsedMb;               // MB
    uint32_t  ramTotalMb;              // MB
    uint32_t  netRxBps;                // Bytes/s (Download)
    uint32_t  netTxBps;                // Bytes/s (Upload)
    uint8_t   hour;                    // 0..23
    uint8_t   minute;                  // 0..59
    uint8_t   second;                  // 0..59
    uint8_t   flags;                   // reserved
    uint8_t   topAppCount;             // 0..5
    RamTopApp topApps[RAM_TOP_MAX];    // 内存占用 Top5 程序
};

void sysmonInit();
void sysmonRecordCpuSample(uint8_t cpuPct, uint32_t nowMs);
void sysmonDrawStatic(bool online, uint8_t themeIdx);
void sysmonUpdate(const SysStats& s, bool online, uint8_t themeIdx);
void sysmonResetPeaks();
