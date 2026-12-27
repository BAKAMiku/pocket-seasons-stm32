#pragma once

#include <stdint.h>

#include "ir_nec_core.h"

// 正点原子 MiniSTM32 V3.5 板载红外接收头驱动
// 硬件连接：U3 (HS0038) -> P2 (RMT) 跳帽短接至 P3 (PA1 / TIM5_CH2)
// 采用 TIM5_CH2 硬件输入捕获（1us 精度，极性翻转双沿捕获），零轮询开销、不占 EXTI1

void irReceiverInit();

// 非阻塞弹出一条已解码的 NEC 按键事件；无事件返回 false
bool irReceiverPop(ir_nec::IrEvent& outEvent);

// 获取解码器统计信息（供第 7 页红外测试页展示边沿计数、帧数与误码）
ir_nec::IrStats irReceiverStats();

// 读取 PA1 当前引脚实时电平（空闲应为 HIGH=true，收到载波时拉低）
bool irReceiverPinLevel();

// 清零统计计数（测试页 KEY1 清屏时调用）
void irReceiverResetStats();

// 拷贝最近捕获到的原始脉冲序列（最多 maxCount 个，按时间正序）
// 每个 uint16_t：bit15 = isLow (1=低电平, 0=高电平)，bits14..0 = 脉宽 us（上限 32767）
uint8_t irReceiverCopyPulses(uint16_t* outBuf, uint8_t maxCount);
