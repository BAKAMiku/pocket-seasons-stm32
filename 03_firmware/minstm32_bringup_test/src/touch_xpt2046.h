#pragma once

#include <stdint.h>

/**
 * 正点原子 MiniSTM32 (STM32F103RCT6) 2.8" 电阻触摸屏 XPT2046 驱动
 *
 * 引脚映射（ALIENTEK MiniSTM32 硬件直连，与 LCD 并口/按键无冲突）：
 *   - T_SCK  : PC0 (输出)
 *   - T_PEN  : PC1 (上拉输入，按下为 LOW)
 *   - T_MISO : PC2 (上拉输入)
 *   - T_MOSI : PC3 (输出)
 *   - T_CS   : PC13 (输出，低电平有效)
 *
 * 防误触与防抖策略：
 *   1. PEN 中断脚 + XPT2046 12位 ADC 有效性双重校验（过滤静电毛刺/悬空杂波）
 *   2. 5 次采样去极值中值滤波 + 连续两次采样抖动容差校验
 *   3. 45 ms 持续按压防抖确认 + 边沿单次触发（长按不连发）
 *   4. 60 ms 稳定抬手确认后才允许下一次点击
 *   5. 350 ms 点击冷却期 + 300 ms 切页保护期
 */

void touchInit();

// 切页或重置时调用，清空状态机并施加 300 ms 防误触保护期
void touchReset(uint32_t nowMs);

// 非阻塞轮询；仅在确认发生一次有效点击时返回 true，并输出映射后的横屏坐标 (320x240)
bool touchPollClick(uint32_t nowMs, int16_t& outX, int16_t& outY);
