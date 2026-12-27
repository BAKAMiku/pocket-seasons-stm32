#pragma once

#include <stdint.h>

void aquariumInit();
void aquariumDrawStatic(bool online);
void aquariumFeed();
void aquariumFeedAt(int16_t targetX);
void aquariumTick(uint32_t nowMs, bool online, uint8_t hour, uint8_t minute, uint8_t second);
