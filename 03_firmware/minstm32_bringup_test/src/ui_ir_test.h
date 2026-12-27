#pragma once

#include <stdint.h>

#include "ir_nec_core.h"

void irTestInit();
void irTestClear();
void irTestRecordEvent(const ir_nec::IrEvent& ev);
void irTestToggleCaptureMode();
bool irTestIsCaptureMode();
bool irTestGetLastEvent(ir_nec::IrEvent& outEvent);

void irTestDrawStatic(bool pcOnline);
void irTestUpdate(const ir_nec::IrStats& stats, bool pinHigh, bool pcOnline, uint32_t nowMs);
