#pragma once

#include <Arduino.h>
#include <stdint.h>

// RGB565 常用颜色
constexpr uint16_t COLOR_BLACK    = 0x0000;
constexpr uint16_t COLOR_WHITE    = 0xFFFF;
constexpr uint16_t COLOR_RED      = 0xF800;
constexpr uint16_t COLOR_GREEN    = 0x07E0;
constexpr uint16_t COLOR_BLUE     = 0x001F;
constexpr uint16_t COLOR_ORANGE   = 0xFD20;
constexpr uint16_t COLOR_CYAN     = 0x07FF;
constexpr uint16_t COLOR_YELLOW   = 0xFFE0;
constexpr uint16_t COLOR_GRAY     = 0x8410;
constexpr uint16_t COLOR_BG_DARK  = 0x10A2; // 深炭灰背景
constexpr uint16_t COLOR_TOP_BAR  = 0x18E3; // 顶部状态栏底色
constexpr uint16_t COLOR_BAR_BG   = 0x2965; // 频谱槽底色
constexpr uint16_t COLOR_PEAK     = 0xFFFF; // 频谱峰值帽颜色

constexpr uint16_t LCD_W = 320;
constexpr uint16_t LCD_H = 240;

// 初始化 2.8" 16位并口 LCD（自动关闭 JTAG 并识别 ILI9341 / ST7789 / ILI9325）
uint16_t lcdInit();
uint16_t lcdGetId();
void lcdSetBacklight(bool on);
void lcdSetBacklightPercent(uint8_t pct);
uint8_t lcdGetBacklightPercent();
bool lcdIsBacklightOn();

// 基础绘图与内置 5x7 ASCII 字体渲染
void lcdFillRect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t color);
void lcdBlitRect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, const uint16_t* pixels);
void lcdDrawHLine(uint16_t x, uint16_t y, uint16_t w, uint16_t color);
void lcdDrawVLine(uint16_t x, uint16_t y, uint16_t h, uint16_t color);
void lcdDrawRect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t color);
void lcdDrawChar(uint16_t x, uint16_t y, char c, uint16_t fg, uint16_t bg, uint8_t scale = 1);
void lcdDrawText(uint16_t x, uint16_t y, const char* text, uint16_t fg, uint16_t bg, uint8_t scale = 1, uint16_t maxCols = 0);
