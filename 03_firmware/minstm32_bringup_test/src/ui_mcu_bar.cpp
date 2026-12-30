/**
 * 四周共享底部栏：STM32F103RCT6 简易 CPU / 内存(RAM) / Flash 实时监控图形条 (y=224..239)
 * 使用 9x9 像素图标（芯片 / 内存条 / 闪电）替代 C / R / F 文字标签
 */

#include "ui_mcu_bar.h"
#include "lcd_driver.h"

#include <stdio.h>

extern "C" {
extern char _sdata;
extern char _edata;
extern char _ebss;
extern char _estack;
extern char _etext;
}

constexpr uint32_t STM32_RAM_TOTAL   = 49152UL;  // 48 KB
constexpr uint32_t STM32_FLASH_TOTAL = 262144UL; // 256 KB
constexpr uint32_t STM32_FLASH_BASE  = 0x08000000UL;

constexpr uint16_t COL_BAR_BG    = 0x10C5;
constexpr uint16_t COL_BORDER    = 0x29A9;
constexpr uint16_t COL_TRACK     = 0x1927;
constexpr uint16_t COL_MUTED     = 0x8C71;
constexpr uint16_t COL_MINT      = 0x07EC;
constexpr uint16_t COL_AMBER     = 0xFD20;
constexpr uint16_t COL_DANGER    = 0xF800;

uint8_t mcuMeasureRamPct() {
    uint32_t sp = 0;
    __asm volatile("mov %0, sp" : "=r"(sp));
    uint32_t staticUsed = (uint32_t)((uintptr_t)&_ebss - (uintptr_t)&_sdata);
    uint32_t stackTop   = (uint32_t)(uintptr_t)&_estack;
    uint32_t stackUsed  = (stackTop > sp) ? (stackTop - sp) : 0;
    uint32_t totalUsed  = staticUsed + stackUsed;
    uint32_t pct        = (totalUsed * 100UL) / STM32_RAM_TOTAL;
    return (pct > 100UL) ? 100 : (uint8_t)pct;
}

uint8_t mcuMeasureFlashPct() {
    uint32_t textSize = ((uintptr_t)&_etext > STM32_FLASH_BASE)
                            ? (uint32_t)((uintptr_t)&_etext - STM32_FLASH_BASE)
                            : 0;
    uint32_t dataSize = (uint32_t)((uintptr_t)&_edata - (uintptr_t)&_sdata);
    uint32_t pct      = ((textSize + dataSize) * 100UL) / STM32_FLASH_TOTAL;
    return (pct > 100UL) ? 100 : (uint8_t)pct;
}

// 9x9 像素图标：CPU 芯片（方形内核 + 四周引脚）
static void drawIconCpu(uint16_t x, uint16_t y, uint16_t col) {
    lcdDrawRect(x + 2, y + 2, 5, 5, col);       // 芯片外壳
    lcdFillRect(x + 4, y + 4, 1, 1, col);       // 内核点
    // 上下左右各 2 根引脚
    lcdFillRect(x + 3, y,     1, 2, col);
    lcdFillRect(x + 5, y,     1, 2, col);
    lcdFillRect(x + 3, y + 7, 1, 2, col);
    lcdFillRect(x + 5, y + 7, 1, 2, col);
    lcdFillRect(x,     y + 3, 2, 1, col);
    lcdFillRect(x,     y + 5, 2, 1, col);
    lcdFillRect(x + 7, y + 3, 2, 1, col);
    lcdFillRect(x + 7, y + 5, 2, 1, col);
}

// 9x9 像素图标：RAM 内存条（PCB 板体 + 颗粒 + 金手指）
static void drawIconRam(uint16_t x, uint16_t y, uint16_t col) {
    lcdDrawRect(x, y + 2, 9, 5, col);           // 内存条外框
    lcdFillRect(x + 2, y + 3, 2, 2, col);       // 存储颗粒 1
    lcdFillRect(x + 5, y + 3, 2, 2, col);       // 存储颗粒 2
    // 底部金手指触点
    lcdFillRect(x + 1, y + 7, 1, 2, col);
    lcdFillRect(x + 3, y + 7, 1, 2, col);
    lcdFillRect(x + 5, y + 7, 1, 2, col);
    lcdFillRect(x + 7, y + 7, 1, 2, col);
}

// 9x9 像素图标：Flash 闪电标志 ⚡
static void drawIconFlash(uint16_t x, uint16_t y, uint16_t col) {
    lcdFillRect(x + 5, y,     2, 2, col);
    lcdFillRect(x + 4, y + 1, 2, 2, col);
    lcdFillRect(x + 3, y + 2, 2, 2, col);
    lcdFillRect(x + 2, y + 4, 6, 1, col); // 闪电中段横折
    lcdFillRect(x + 5, y + 5, 2, 2, col);
    lcdFillRect(x + 4, y + 6, 2, 2, col);
    lcdFillRect(x + 3, y + 7, 2, 2, col);
}

static void drawMiniGauge(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint8_t pct, uint16_t fillCol) {
    if (pct > 100) pct = 100;
    uint16_t fw = (uint16_t)(((uint32_t)w * pct) / 100);
    if (fw > 0) lcdFillRect(x, y, fw, h, fillCol);
    if (fw < w) lcdFillRect(x + fw, y, w - fw, h, COL_TRACK);
}

static uint16_t gaugeCol(uint8_t pct, uint16_t normalCol) {
    if (pct >= 88) return COL_DANGER;
    if (pct >= 70) return COL_AMBER;
    return normalCol;
}

void mcuBarDrawStatic(uint8_t pageIdx, uint8_t pageCount, bool debugMode) {
    lcdFillRect(0, 224, LCD_W, 16, COL_BAR_BG);
    lcdDrawHLine(0, 224, LCD_W, COL_BORDER);

    // 1. CPU 图标 + 紧凑进度条 (x=2..56)
    drawIconCpu(2, 228, COLOR_CYAN);
    lcdDrawRect(12, 228, 20, 9, COL_BORDER);
    lcdFillRect(13, 229, 18, 7, COL_TRACK);
    lcdDrawText(34, 229, "--%", COL_MUTED, COL_BAR_BG, 1, 4);

    // 2. RAM 图标 + 紧凑进度条 (x=58..112)
    drawIconRam(58, 228, COL_MINT);
    lcdDrawRect(68, 228, 20, 9, COL_BORDER);
    lcdFillRect(69, 229, 18, 7, COL_TRACK);
    lcdDrawText(90, 229, "--%", COL_MUTED, COL_BAR_BG, 1, 4);

    // 3. Flash 图标 + 紧凑进度条 (x=114..168)
    drawIconFlash(114, 228, COL_AMBER);
    lcdDrawRect(124, 228, 20, 9, COL_BORDER);
    lcdFillRect(125, 229, 18, 7, COL_TRACK);
    lcdDrawText(146, 229, "--%", COL_MUTED, COL_BAR_BG, 1, 4);

    // 竖向分隔线 + 键位指导区 (x=175..285) + 右下角分页标识 (x=291..318)
    lcdDrawVLine(171, 226, 13, COL_BORDER);

    const char* keyHint = "WK:NEXT IR:1-8";
    uint16_t hintCol = COLOR_WHITE;
    if (debugMode) {
        hintCol = COL_AMBER;
        switch (pageIdx) {
            case 5: keyHint = "DBG:I2C K1:5S EX"; break;
            case 6: keyHint = "DBG:IR K0/1 5S:X"; break;
            default: keyHint = "DBG MODE K1:5S:X"; break;
        }
    } else {
        switch (pageIdx) {
            case 0: keyHint = "K0/TAP:FED WK:PG"; break;
            case 1: keyHint = "WK:PG IR:1-8/DEL"; break;
            case 2: keyHint = "K0/1:VOL WK:NEXT"; break;
            case 3: keyHint = "TAP/OK:THM WK:PG"; break;
            case 4: keyHint = "TAP/OK:1Y  WK:PG"; break;
            case 5: keyHint = "K0:CH TAP:8H WK "; break;
            case 6: keyHint = "PLAY:GO K0/1 WK "; break;
            case 7: keyHint = "PLAY:GO/P K1:RST"; break;
            default: break;
        }
    }
    lcdDrawText(175, 229, keyHint, hintCol, COL_BAR_BG, 1, 18);

    lcdDrawVLine(287, 226, 13, COL_BORDER);
    char pbuf[8];
    snprintf(pbuf, sizeof(pbuf), "%c%u/%u", debugMode ? 'D' : 'P', (unsigned)(pageIdx + 1), (unsigned)pageCount);
    lcdDrawText(292, 229, pbuf, debugMode ? COL_AMBER : COLOR_CYAN, COL_BAR_BG, 1, 4);
}

void mcuBarUpdate(const McuStats& s) {
    char buf[8];

    uint16_t cCol = gaugeCol(s.cpuPct, COLOR_CYAN);
    drawMiniGauge(13, 229, 18, 7, s.cpuPct, cCol);
    snprintf(buf, sizeof(buf), "%2u%%", (unsigned)s.cpuPct);
    lcdDrawText(34, 229, buf, cCol, COL_BAR_BG, 1, 4);

    uint16_t rCol = gaugeCol(s.ramPct, COL_MINT);
    drawMiniGauge(69, 229, 18, 7, s.ramPct, rCol);
    snprintf(buf, sizeof(buf), "%2u%%", (unsigned)s.ramPct);
    lcdDrawText(90, 229, buf, rCol, COL_BAR_BG, 1, 4);

    uint16_t fCol = gaugeCol(s.flashPct, COL_AMBER);
    drawMiniGauge(125, 229, 18, 7, s.flashPct, fCol);
    snprintf(buf, sizeof(buf), "%2u%%", (unsigned)s.flashPct);
    lcdDrawText(146, 229, buf, fCol, COL_BAR_BG, 1, 4);
}
