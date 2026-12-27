#pragma once

#include <stdint.h>

struct MediaDetail {
    uint8_t playState; // 0=IDLE, 1=PLAYING, 2=PAUSED
    uint8_t volPct;    // 0..100
    uint8_t muted;     // 0=active, 1=muted
    uint8_t hour;      // 复用当前时钟
    uint8_t minute;
    uint8_t second;
    char    title[64];
    char    artist[64];
    char    album[64];
    char    source[44];
};

void mediaUiInit();
void mediaUiDrawStatic(bool online);
void mediaUiUpdate(const MediaDetail& m, bool online);
