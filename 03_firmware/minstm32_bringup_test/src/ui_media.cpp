/**
 * 正点原子 MiniSTM32 (320x240 ILI9341) — 页面 2：Windows 音量与多媒体详情 UI
 * 复用页面 1 四周暗色赛博卡片框架（同款顶栏、卡片边框、左侧装饰条与底部提示栏）
 */

#include "ui_media.h"
#include "lcd_driver.h"

#include <stdio.h>
#include <string.h>

// 与页面 1 完全一致的调色板
constexpr uint16_t COL_BG        = 0x0863;
constexpr uint16_t COL_HEADER    = 0x10C5;
constexpr uint16_t COL_CARD      = 0x10E6;
constexpr uint16_t COL_BORDER    = 0x29A9;
constexpr uint16_t COL_TRACK     = 0x1927;
constexpr uint16_t COL_MUTED     = 0x8C71;
constexpr uint16_t COL_MINT      = 0x07EC;
constexpr uint16_t COL_SKY       = 0x3DFF;
constexpr uint16_t COL_AMBER     = 0xFD20;
constexpr uint16_t COL_DANGER    = 0xF800;

static bool s_lastOnline = false;

static void drawStatusBadge(bool online) {
    if (online) {
        lcdFillRect(248, 5, 64, 14, 0x0320);
        lcdDrawRect(248, 5, 64, 14, COLOR_GREEN);
        lcdDrawText(256, 8, "* LIVE", COLOR_GREEN, 0x0320, 1, 7);
    } else {
        lcdFillRect(248, 5, 64, 14, 0x4100);
        lcdDrawRect(248, 5, 64, 14, COL_AMBER);
        lcdDrawText(256, 8, "* WAIT", COL_AMBER, 0x4100, 1, 7);
    }
    s_lastOnline = online;
}

static void drawVolBar(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint8_t pct, uint16_t fillCol) {
    if (pct > 100) pct = 100;
    uint16_t fw = (uint16_t)(((uint32_t)w * pct) / 100);
    if (fw > 0) lcdFillRect(x, y, fw, h, fillCol);
    if (fw < w) lcdFillRect(x + fw, y, w - fw, h, COL_TRACK);
}

void mediaUiInit() {
    s_lastOnline = false;
}

void mediaUiDrawStatic(bool online) {
    // 1. 复用四周框架：全屏底色 + 顶栏 + 顶栏青色分割线
    lcdFillRect(0, 0, LCD_W, LCD_H, COL_BG);
    lcdFillRect(0, 0, LCD_W, 24, COL_HEADER);
    lcdDrawHLine(0, 24, LCD_W, COLOR_CYAN);
    lcdDrawText(8, 8, "MEDIA & VOLUME", COLOR_WHITE, COL_HEADER, 1, 14);
    lcdDrawText(152, 8, "--:--:--", COL_MUTED, COL_HEADER, 1, 8);
    drawStatusBadge(online);

    // 2. 上方通栏卡片：SYSTEM VOLUME (x=8, y=30, w=304, h=82)
    lcdFillRect(8, 30, 304, 82, COL_CARD);
    lcdDrawRect(8, 30, 304, 82, COL_BORDER);
    lcdFillRect(8, 30, 3, 18, COLOR_CYAN);
    lcdDrawText(16, 36, "SYSTEM VOLUME", COLOR_CYAN, COL_CARD, 1, 14);
    lcdDrawText(246, 36, "[ACTIVE]", COL_MINT, COL_CARD, 1, 9);

    lcdDrawText(16, 55, " --%", COLOR_WHITE, COL_CARD, 3, 4);
    lcdFillRect(102, 58, 198, 16, COL_TRACK);
    lcdDrawRect(101, 57, 200, 18, COL_BORDER);
    lcdDrawText(102, 80, "0%", COL_MUTED, COL_CARD, 1, 3);
    lcdDrawText(190, 80, "50%", COL_MUTED, COL_CARD, 1, 4);
    lcdDrawText(276, 80, "100%", COL_MUTED, COL_CARD, 1, 4);
    lcdDrawText(16, 96, "K0: VOL-   K1: VOL+", COL_MUTED, COL_CARD, 1, 24);

    // 3. 下方通栏卡片：NOW PLAYING 多媒体详细信息 (x=8, y=120, w=304, h=102)
    lcdFillRect(8, 120, 304, 102, COL_CARD);
    lcdDrawRect(8, 120, 304, 102, COL_BORDER);
    lcdFillRect(8, 120, 3, 18, COL_SKY);
    lcdDrawText(16, 126, "NOW PLAYING", COL_SKY, COL_CARD, 1, 12);
    lcdDrawText(240, 126, "[ IDLE  ]", COL_MUTED, COL_CARD, 1, 10);

    lcdDrawText(16, 144, "No Active Media", COLOR_WHITE, COL_CARD, 2, 24);
    lcdDrawHLine(16, 165, 288, COL_BORDER);
    lcdDrawText(16, 172, "ARTIST: --", COL_SKY, COL_CARD, 1, 48);
    lcdDrawText(16, 188, "ALBUM : --", COLOR_WHITE, COL_CARD, 1, 48);
    lcdDrawText(16, 204, "SOURCE: --", COL_MUTED, COL_CARD, 1, 48);

    // 底部共享 MCU 监控条由 main.cpp 统一绘制 (y=224..239)
}

void mediaUiUpdate(const MediaDetail& m, bool online) {
    char buf[76];

    // 1. 顶栏状态与时间
    if (online != s_lastOnline) {
        drawStatusBadge(online);
    }
    snprintf(buf, sizeof(buf), "%02u:%02u:%02u", (unsigned)m.hour, (unsigned)m.minute, (unsigned)m.second);
    lcdDrawText(152, 8, buf, online ? COLOR_CYAN : COL_MUTED, COL_HEADER, 1, 8);

    // 2. 音量卡片刷新
    uint8_t vol = (m.volPct > 100) ? 100 : m.volPct;
    uint16_t volCol = m.muted ? COL_MUTED : (vol >= 85 ? COL_AMBER : COLOR_CYAN);

    if (m.muted) {
        lcdDrawText(246, 36, "[MUTED ]", COL_DANGER, COL_CARD, 1, 9);
    } else {
        lcdDrawText(246, 36, "[ACTIVE]", COL_MINT, COL_CARD, 1, 9);
    }

    snprintf(buf, sizeof(buf), "%3u%%", (unsigned)vol);
    lcdDrawText(16, 55, buf, volCol, COL_CARD, 3, 4);
    drawVolBar(102, 58, 198, 16, m.muted ? 0 : vol, volCol);

    // 3. 多媒体详情卡片刷新
    if (m.playState == 1) {
        lcdDrawText(240, 126, "[PLAYING]", COLOR_GREEN, COL_CARD, 1, 10);
    } else if (m.playState == 2) {
        lcdDrawText(240, 126, "[PAUSED ]", COL_AMBER, COL_CARD, 1, 10);
    } else {
        lcdDrawText(240, 126, "[ IDLE  ]", COL_MUTED, COL_CARD, 1, 10);
    }

    const char* titleStr  = (m.title[0]  != '\0') ? m.title  : "No Active Media";
    const char* artistStr = (m.artist[0] != '\0') ? m.artist : "--";
    const char* albumStr  = (m.album[0]  != '\0') ? m.album  : "--";
    const char* sourceStr = (m.source[0] != '\0') ? m.source : "--";

    lcdDrawText(16, 144, titleStr, COLOR_WHITE, COL_CARD, 2, 24);

    snprintf(buf, sizeof(buf), "ARTIST: %s", artistStr);
    lcdDrawText(16, 172, buf, COL_SKY, COL_CARD, 1, 48);

    snprintf(buf, sizeof(buf), "ALBUM : %s", albumStr);
    lcdDrawText(16, 188, buf, COLOR_WHITE, COL_CARD, 1, 48);

    snprintf(buf, sizeof(buf), "SOURCE: %s", sourceStr);
    lcdDrawText(16, 204, buf, COL_MUTED, COL_CARD, 1, 48);
}
