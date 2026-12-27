#pragma once

#include <stdint.h>

#include "env_core.h"

void envUiInit();
void envUiCycleTrendChannel();
void envUiToggleDiagMode();

void envUiDrawStatic(bool pcOnline);
void envUiUpdate(const env_core::EnvCore& core,
                 bool pcOnline,
                 uint8_t hour,
                 uint8_t minute,
                 uint8_t second,
                 uint32_t nowMs);
