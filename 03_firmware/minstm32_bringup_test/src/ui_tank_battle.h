#pragma once

#include <stdint.h>

#include "ir_nec_core.h"

void tankBattleInit();
void tankBattleEnter(uint32_t nowMs);
void tankBattleDrawStatic();
bool tankBattleTick(uint32_t nowMs);
bool tankBattleHandlesNavKeys();

// 处理红外遥控事件：
//   PLAY  -> 开始 / 暂停 / 重新开始
//   RIGHT/LEFT/UP/DOWN -> 遥控器左旋 90° 横握映射为上/下/左/右（支持连发平滑移动）
//   BACK / 8 (及 DELETE 兼容) -> 开炮
void tankBattleOnIr(const ir_nec::IrEvent& ev, uint32_t nowMs);

// 处理板载 KEY0：开始 / 暂停 / 继续 / 下一关
void tankBattleOnBoardKey0(uint32_t nowMs);

// 处理屏幕点击：点击右下角 RESTART 重开，或非进行态点击战场开始/继续
bool tankBattleOnTouch(int16_t x, int16_t y, uint32_t nowMs);
