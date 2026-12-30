#pragma once

#include <stdint.h>

struct McuStats {
    uint8_t cpuPct;   // 0..100 (实测 loop 活跃耗时占比)
    uint8_t ramPct;   // 0..100 (实测静态 RAM + 实时栈深度 / 48KB)
    uint8_t flashPct; // 0..100 (实测固件体积 / 256KB)
};

// 读取当前 STM32 实时内存与 Flash 占用百分比
uint8_t mcuMeasureRamPct();
uint8_t mcuMeasureFlashPct();

// 绘制底部共享 MCU 监控条（y=224..239）
void mcuBarDrawStatic(uint8_t pageIdx, uint8_t pageCount, bool debugMode = false);
void mcuBarUpdate(const McuStats& s);
