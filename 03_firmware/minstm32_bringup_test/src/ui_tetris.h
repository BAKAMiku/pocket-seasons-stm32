#pragma once

#include <stdint.h>

#include "ir_nec_core.h"

void tetrisInit();
void tetrisDrawStatic();
bool tetrisTick(uint32_t nowMs);

// 当前是否处于已开局状态（PLAYING / PAUSED）；
// 未开局或已结束时，IR 左右键仍用于全局翻页，体验与 P7 一致。
bool tetrisHandlesNavKeys();

// 处理红外遥控事件（遥控器左旋 90° 横握，与 P7 坦克大战一致）：
//   PLAY             -> 开始 / 暂停 / 继续 / 结束后重开
//   UP / DOWN        -> 左右移动（支持长按连发平滑移动）
//   RIGHT            -> 顺时针旋转
//   LEFT             -> 软降（加速下落，支持长按连发）
//   BACK / 8 / 0 / ALIENTEK -> 硬降（直接落底锁定）
//   DELETE           -> 立即重开
void tetrisOnIr(const ir_nec::IrEvent& ev, uint32_t nowMs);

// 板载物理按键：KEY0 开始/暂停/继续，KEY1 重开
void tetrisOnBoardKey0(uint32_t nowMs);
void tetrisOnBoardKey1(uint32_t nowMs);

// 离开 P8 页面时自动暂停进行中的对局
void tetrisOnLeavePage();

// 触屏点击：点击棋盘开始/继续，点击右下角 PLAY/NEW 按钮控制
void tetrisOnTouch(int16_t x, int16_t y, uint32_t nowMs);
