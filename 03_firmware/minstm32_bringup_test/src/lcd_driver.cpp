/**
 * 正点原子 MiniSTM32 2.8" 16位并口 TFT-LCD 高速驱动与 5x7 ASCII 字体引擎
 * 支持自动识别：ILI9341 (0x9341)、ST7789 (0x7789)、ILI9325/9328 (0x9325/0x9328)
 */

#include "lcd_driver.h"

#include <HardwareTimer.h>

// PC6=RD, PC7=WR, PC8=RS, PC9=CS, PC10=BL
#define LCD_RD_SET()  (GPIOC->BSRR = GPIO_PIN_6)
#define LCD_RD_CLR()  (GPIOC->BRR  = GPIO_PIN_6)
#define LCD_WR_SET()  (GPIOC->BSRR = GPIO_PIN_7)
#define LCD_WR_CLR()  (GPIOC->BRR  = GPIO_PIN_7)
#define LCD_RS_SET()  (GPIOC->BSRR = GPIO_PIN_8)
#define LCD_RS_CLR()  (GPIOC->BRR  = GPIO_PIN_8)
#define LCD_CS_SET()  (GPIOC->BSRR = GPIO_PIN_9)
#define LCD_CS_CLR()  (GPIOC->BRR  = GPIO_PIN_9)
#define LCD_BL_ON()   (GPIOC->BSRR = GPIO_PIN_10)
#define LCD_BL_OFF()  (GPIOC->BRR  = GPIO_PIN_10)

static uint16_t s_lcdId = 0x0000;
static bool s_isIli9325 = false;
static uint8_t s_backlightPct = 0;

// PC10 无硬件 TIM 复用通道，使用空闲基本定时器 TIM6 做双沿动态重装软 PWM（250Hz，CPU < 0.1%）
constexpr uint16_t BL_PWM_PERIOD_US    = 4000U; // 250 Hz（4ms 周期，无可见频闪）
constexpr uint16_t BL_PWM_MIN_PULSE_US = 20U;   // 最小安全脉宽 20us（0.5%）

static HardwareTimer*    s_blTimer    = nullptr;
static volatile bool     s_blPwmHigh  = false;
static volatile uint16_t s_blOnTicks  = 200U;
static volatile uint16_t s_blOffTicks = 3800U;

static void onBacklightTimer() {
    if (s_blPwmHigh) {
        LCD_BL_OFF();
        s_blPwmHigh = false;
        TIM6->ARR = (uint16_t)(s_blOffTicks - 1U);
    } else {
        LCD_BL_ON();
        s_blPwmHigh = true;
        TIM6->ARR = (uint16_t)(s_blOnTicks - 1U);
    }
    if (TIM6->CNT >= TIM6->ARR) {
        TIM6->CNT = 0;
    }
}

static inline void lcdDataOutMode() {
    GPIOB->CRL = 0x33333333UL;
    GPIOB->CRH = 0x33333333UL;
}

static inline void lcdDataInMode() {
    GPIOB->CRL = 0x88888888UL;
    GPIOB->CRH = 0x88888888UL;
    GPIOB->ODR = 0xFFFFUL;
}

static inline void lcdWriteReg(uint16_t reg) {
    LCD_RS_CLR();
    LCD_CS_CLR();
    GPIOB->ODR = reg;
    LCD_WR_CLR();
    LCD_WR_SET();
    LCD_CS_SET();
}

static inline void lcdWriteData(uint16_t data) {
    LCD_RS_SET();
    LCD_CS_CLR();
    GPIOB->ODR = data;
    LCD_WR_CLR();
    LCD_WR_SET();
    LCD_CS_SET();
}

static inline void lcdWriteRegVal(uint16_t reg, uint16_t val) {
    lcdWriteReg(reg);
    lcdWriteData(val);
}

static uint16_t lcdReadData() {
    uint16_t val;
    lcdDataInMode();
    LCD_RS_SET();
    LCD_CS_CLR();
    LCD_RD_CLR();
    __NOP(); __NOP(); __NOP(); __NOP();
    val = (uint16_t)(GPIOB->IDR);
    LCD_RD_SET();
    LCD_CS_SET();
    lcdDataOutMode();
    return val;
}

static uint16_t lcdReadID() {
    // 1. 尝试 ILI9341 (0xD3)
    lcdWriteReg(0xD3);
    (void)lcdReadData();
    (void)lcdReadData();
    uint16_t hi = lcdReadData() & 0xFF;
    uint16_t lo = lcdReadData() & 0xFF;
    uint16_t id = (hi << 8) | lo;
    if (id == 0x9341) return id;

    // 2. 尝试 ST7789 (0x04)
    lcdWriteReg(0x04);
    (void)lcdReadData();
    uint16_t id1 = lcdReadData() & 0xFF;
    uint16_t id2 = lcdReadData() & 0xFF;
    uint16_t id3 = lcdReadData() & 0xFF;
    if (id1 == 0x85 && id2 == 0x85) return 0x7789;
    if ((id2 << 8 | id3) == 0x8552) return 0x7789;

    // 3. 尝试老款正点原子 ILI9325 / ILI9328 (Reg 0x0000)
    lcdWriteReg(0x0000);
    uint16_t id9325 = lcdReadData();
    if (id9325 == 0x9325 || id9325 == 0x9328 || id9325 == 0x9320) {
        return id9325;
    }

    return (id2 << 8) | id3;
}

static void lcdInitIli9325() {
    lcdWriteRegVal(0x00E5, 0x78F0);
    lcdWriteRegVal(0x0001, 0x0100);
    lcdWriteRegVal(0x0002, 0x0700);
    // 横屏 320x240: AM=1, ID[1:0]=11, BGR=1
    lcdWriteRegVal(0x0003, 0x1038);
    lcdWriteRegVal(0x0004, 0x0000);
    lcdWriteRegVal(0x0008, 0x0207);
    lcdWriteRegVal(0x0009, 0x0000);
    lcdWriteRegVal(0x000A, 0x0000);
    lcdWriteRegVal(0x000C, 0x0000);
    lcdWriteRegVal(0x000D, 0x0000);
    lcdWriteRegVal(0x000F, 0x0000);
    lcdWriteRegVal(0x0010, 0x0000);
    lcdWriteRegVal(0x0011, 0x0007);
    lcdWriteRegVal(0x0012, 0x0000);
    lcdWriteRegVal(0x0013, 0x0000);
    delay(50);
    lcdWriteRegVal(0x0010, 0x1690);
    lcdWriteRegVal(0x0011, 0x0227);
    delay(50);
    lcdWriteRegVal(0x0012, 0x009D);
    delay(50);
    lcdWriteRegVal(0x0013, 0x1900);
    lcdWriteRegVal(0x0029, 0x0025);
    lcdWriteRegVal(0x002B, 0x000D);
    delay(50);
    lcdWriteRegVal(0x0060, 0xA700);
    lcdWriteRegVal(0x0061, 0x0001);
    lcdWriteRegVal(0x006A, 0x0000);
    lcdWriteRegVal(0x0090, 0x0010);
    lcdWriteRegVal(0x0092, 0x0600);
    lcdWriteRegVal(0x0007, 0x0133); // Display ON
}

static void lcdSetWindow(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1) {
    if (s_isIli9325) {
        // ILI9325 物理纵轴对应横屏 X，物理横轴对应横屏 Y
        lcdWriteRegVal(0x0050, y0);
        lcdWriteRegVal(0x0051, y1);
        lcdWriteRegVal(0x0052, x0);
        lcdWriteRegVal(0x0053, x1);
        lcdWriteRegVal(0x0020, y0);
        lcdWriteRegVal(0x0021, x0);
        lcdWriteReg(0x0022);
        return;
    }

    lcdWriteReg(0x2A);
    lcdWriteData(x0 >> 8); lcdWriteData(x0 & 0xFF);
    lcdWriteData(x1 >> 8); lcdWriteData(x1 & 0xFF);

    lcdWriteReg(0x2B);
    lcdWriteData(y0 >> 8); lcdWriteData(y0 & 0xFF);
    lcdWriteData(y1 >> 8); lcdWriteData(y1 & 0xFF);

    lcdWriteReg(0x2C);
}

uint16_t lcdInit() {
    __HAL_RCC_AFIO_CLK_ENABLE();
    __HAL_RCC_GPIOB_CLK_ENABLE();
    __HAL_RCC_GPIOC_CLK_ENABLE();

    // 关键：禁用 JTAG，保留 SWD (PA13/PA14)，释放 PB3/PB4/PA15
    __HAL_AFIO_REMAP_SWJ_NOJTAG();

    pinMode(PC6, OUTPUT);
    pinMode(PC7, OUTPUT);
    pinMode(PC8, OUTPUT);
    pinMode(PC9, OUTPUT);
    pinMode(PC10, OUTPUT);

    LCD_RD_SET();
    LCD_WR_SET();
    LCD_RS_SET();
    LCD_CS_SET();
    LCD_BL_OFF();
    lcdDataOutMode();
    delay(50);

    s_lcdId = lcdReadID();
    s_isIli9325 = (s_lcdId == 0x9325 || s_lcdId == 0x9328 || s_lcdId == 0x9320);

    if (s_isIli9325) {
        lcdInitIli9325();
    } else {
        lcdWriteReg(0x01); // Soft Reset
        delay(120);
        lcdWriteReg(0x11); // Sleep Out
        delay(120);
        lcdWriteReg(0x3A); // RGB565
        lcdWriteData(0x55);
        lcdWriteReg(0x36); // 横屏 320x240
        lcdWriteData(s_lcdId == 0x7789 ? 0x60 : 0x28);
        lcdWriteReg(0x29); // Display ON
        delay(20);
    }

    lcdSetBacklightPercent(100U);
    return s_lcdId;
}

uint16_t lcdGetId() {
    return s_lcdId;
}

void lcdSetBacklightPercent(uint8_t pct) {
    if (pct > 100U) {
        pct = 100U;
    }
    s_backlightPct = pct;

    if (pct == 0U) {
        if (s_blTimer) {
            s_blTimer->pause();
        }
        s_blPwmHigh = false;
        LCD_BL_OFF();
        return;
    }

    if (pct >= 100U) {
        if (s_blTimer) {
            s_blTimer->pause();
        }
        s_blPwmHigh = true;
        LCD_BL_ON();
        return;
    }

    uint16_t onTicks = (uint16_t)(((uint32_t)BL_PWM_PERIOD_US * (uint32_t)pct) / 100UL);
    if (onTicks < BL_PWM_MIN_PULSE_US) {
        onTicks = BL_PWM_MIN_PULSE_US;
    }
    if (onTicks > (uint16_t)(BL_PWM_PERIOD_US - BL_PWM_MIN_PULSE_US)) {
        onTicks = (uint16_t)(BL_PWM_PERIOD_US - BL_PWM_MIN_PULSE_US);
    }
    uint16_t offTicks = (uint16_t)(BL_PWM_PERIOD_US - onTicks);

    if (!s_blTimer) {
        s_blTimer = new HardwareTimer(TIM6);
        s_blTimer->pause();
        uint32_t clkHz = s_blTimer->getTimerClkFreq();
        uint32_t psc   = (clkHz >= 1000000UL) ? (clkHz / 1000000UL) : 1UL;
        s_blTimer->setPrescaleFactor(psc); // 1 MHz -> 1 tick = 1 us
        s_blTimer->setInterruptPriority(14, 0); // 低优先级，不干扰 TIM5 红外与串口
        s_blTimer->attachInterrupt(onBacklightTimer);
        TIM6->CR1 &= ~TIM_CR1_ARPE; // 立即生效 ARR，便于双沿动态重装
    }

    s_blTimer->pause();
    s_blOnTicks  = onTicks;
    s_blOffTicks = offTicks;
    s_blPwmHigh  = true;
    LCD_BL_ON();
    TIM6->ARR = (uint16_t)(onTicks - 1U);
    TIM6->CNT = 0;
    TIM6->SR  = 0;
    s_blTimer->resume();
}

uint8_t lcdGetBacklightPercent() {
    return s_backlightPct;
}

void lcdSetBacklight(bool on) {
    lcdSetBacklightPercent(on ? 100U : 0U);
}

bool lcdIsBacklightOn() {
    return s_backlightPct > 0U;
}

void lcdFillRect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t color) {
    if (x >= LCD_W || y >= LCD_H || w == 0 || h == 0) return;
    if (x + w > LCD_W) w = LCD_W - x;
    if (y + h > LCD_H) h = LCD_H - y;

    lcdSetWindow(x, y, x + w - 1, y + h - 1);
    uint32_t total = (uint32_t)w * (uint32_t)h;

    LCD_RS_SET();
    LCD_CS_CLR();
    GPIOB->ODR = color;
    while (total--) {
        LCD_WR_CLR();
        LCD_WR_SET();
    }
    LCD_CS_SET();
}

void lcdBlitRect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, const uint16_t* pixels) {
    if (!pixels || x >= LCD_W || y >= LCD_H || w == 0 || h == 0) return;
    if (x + w > LCD_W) w = LCD_W - x;
    if (y + h > LCD_H) h = LCD_H - y;

    lcdSetWindow(x, y, x + w - 1, y + h - 1);
    uint32_t total = (uint32_t)w * (uint32_t)h;

    LCD_RS_SET();
    LCD_CS_CLR();
    const uint16_t* p = pixels;
    while (total--) {
        GPIOB->ODR = *p++;
        LCD_WR_CLR();
        LCD_WR_SET();
    }
    LCD_CS_SET();
}

void lcdDrawHLine(uint16_t x, uint16_t y, uint16_t w, uint16_t color) {
    lcdFillRect(x, y, w, 1, color);
}

void lcdDrawVLine(uint16_t x, uint16_t y, uint16_t h, uint16_t color) {
    lcdFillRect(x, y, 1, h, color);
}

void lcdDrawRect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t color) {
    if (w == 0 || h == 0) return;
    lcdDrawHLine(x, y, w, color);
    lcdDrawHLine(x, y + h - 1, w, color);
    lcdDrawVLine(x, y, h, color);
    lcdDrawVLine(x + w - 1, y, h, color);
}

// 标准 5x7 ASCII 点阵字体（0x20 ' ' 到 0x7E '~'，列优先，低位在上）
static const uint8_t FONT5X7[95][5] = {
    {0x00,0x00,0x00,0x00,0x00}, // ' '
    {0x00,0x00,0x5F,0x00,0x00}, // '!'
    {0x00,0x07,0x00,0x07,0x00}, // '"'
    {0x14,0x7F,0x14,0x7F,0x14}, // '#'
    {0x24,0x2A,0x7F,0x2A,0x12}, // '$'
    {0x23,0x13,0x08,0x64,0x62}, // '%'
    {0x36,0x49,0x55,0x22,0x50}, // '&'
    {0x00,0x05,0x03,0x00,0x00}, // '''
    {0x00,0x1C,0x22,0x41,0x00}, // '('
    {0x00,0x41,0x22,0x1C,0x00}, // ')'
    {0x14,0x08,0x3E,0x08,0x14}, // '*'
    {0x08,0x08,0x3E,0x08,0x08}, // '+'
    {0x00,0x50,0x30,0x00,0x00}, // ','
    {0x08,0x08,0x08,0x08,0x08}, // '-'
    {0x00,0x60,0x60,0x00,0x00}, // '.'
    {0x20,0x10,0x08,0x04,0x02}, // '/'
    {0x3E,0x51,0x49,0x45,0x3E}, // '0'
    {0x00,0x42,0x7F,0x40,0x00}, // '1'
    {0x42,0x61,0x51,0x49,0x46}, // '2'
    {0x21,0x41,0x45,0x4B,0x31}, // '3'
    {0x18,0x14,0x12,0x7F,0x10}, // '4'
    {0x27,0x45,0x45,0x45,0x39}, // '5'
    {0x3C,0x4A,0x49,0x49,0x30}, // '6'
    {0x01,0x71,0x09,0x05,0x03}, // '7'
    {0x36,0x49,0x49,0x49,0x36}, // '8'
    {0x06,0x49,0x49,0x29,0x1E}, // '9'
    {0x00,0x36,0x36,0x00,0x00}, // ':'
    {0x00,0x56,0x36,0x00,0x00}, // ';'
    {0x08,0x14,0x22,0x41,0x00}, // '<'
    {0x14,0x14,0x14,0x14,0x14}, // '='
    {0x00,0x41,0x22,0x14,0x08}, // '>'
    {0x02,0x01,0x51,0x09,0x06}, // '?'
    {0x32,0x49,0x79,0x41,0x3E}, // '@'
    {0x7E,0x11,0x11,0x11,0x7E}, // 'A'
    {0x7F,0x49,0x49,0x49,0x36}, // 'B'
    {0x3E,0x41,0x41,0x41,0x22}, // 'C'
    {0x7F,0x41,0x41,0x22,0x1C}, // 'D'
    {0x7F,0x49,0x49,0x49,0x41}, // 'E'
    {0x7F,0x09,0x09,0x09,0x01}, // 'F'
    {0x3E,0x41,0x49,0x49,0x7A}, // 'G'
    {0x7F,0x08,0x08,0x08,0x7F}, // 'H'
    {0x00,0x41,0x7F,0x41,0x00}, // 'I'
    {0x20,0x40,0x41,0x3F,0x01}, // 'J'
    {0x7F,0x08,0x14,0x22,0x41}, // 'K'
    {0x7F,0x40,0x40,0x40,0x40}, // 'L'
    {0x7F,0x02,0x0C,0x02,0x7F}, // 'M'
    {0x7F,0x04,0x08,0x10,0x7F}, // 'N'
    {0x3E,0x41,0x41,0x41,0x3E}, // 'O'
    {0x7F,0x09,0x09,0x09,0x06}, // 'P'
    {0x3E,0x41,0x51,0x21,0x5E}, // 'Q'
    {0x7F,0x09,0x19,0x29,0x46}, // 'R'
    {0x46,0x49,0x49,0x49,0x31}, // 'S'
    {0x01,0x01,0x7F,0x01,0x01}, // 'T'
    {0x3F,0x40,0x40,0x40,0x3F}, // 'U'
    {0x1F,0x20,0x40,0x20,0x1F}, // 'V'
    {0x3F,0x40,0x38,0x40,0x3F}, // 'W'
    {0x63,0x14,0x08,0x14,0x63}, // 'X'
    {0x07,0x08,0x70,0x08,0x07}, // 'Y'
    {0x61,0x51,0x49,0x45,0x43}, // 'Z'
    {0x00,0x7F,0x41,0x41,0x00}, // '['
    {0x02,0x04,0x08,0x10,0x20}, // '\'
    {0x00,0x41,0x41,0x7F,0x00}, // ']'
    {0x04,0x02,0x01,0x02,0x04}, // '^'
    {0x40,0x40,0x40,0x40,0x40}, // '_'
    {0x00,0x01,0x02,0x04,0x00}, // '`'
    {0x20,0x54,0x54,0x54,0x78}, // 'a'
    {0x7F,0x48,0x44,0x44,0x38}, // 'b'
    {0x38,0x44,0x44,0x44,0x20}, // 'c'
    {0x38,0x44,0x44,0x48,0x7F}, // 'd'
    {0x38,0x54,0x54,0x54,0x18}, // 'e'
    {0x08,0x7E,0x09,0x01,0x02}, // 'f'
    {0x0C,0x52,0x52,0x52,0x3E}, // 'g'
    {0x7F,0x08,0x04,0x04,0x78}, // 'h'
    {0x00,0x44,0x7D,0x40,0x00}, // 'i'
    {0x20,0x40,0x44,0x3D,0x00}, // 'j'
    {0x7F,0x10,0x28,0x44,0x00}, // 'k'
    {0x00,0x41,0x7F,0x40,0x00}, // 'l'
    {0x7C,0x04,0x18,0x04,0x78}, // 'm'
    {0x7C,0x08,0x04,0x04,0x78}, // 'n'
    {0x38,0x44,0x44,0x44,0x38}, // 'o'
    {0x7C,0x14,0x14,0x14,0x08}, // 'p'
    {0x08,0x14,0x14,0x18,0x7C}, // 'q'
    {0x7C,0x08,0x04,0x04,0x08}, // 'r'
    {0x48,0x54,0x54,0x54,0x20}, // 's'
    {0x04,0x3F,0x44,0x40,0x20}, // 't'
    {0x3C,0x40,0x40,0x20,0x7C}, // 'u'
    {0x1C,0x20,0x40,0x20,0x1C}, // 'v'
    {0x3C,0x40,0x30,0x40,0x3C}, // 'w'
    {0x44,0x28,0x10,0x28,0x44}, // 'x'
    {0x0C,0x50,0x50,0x50,0x3C}, // 'y'
    {0x44,0x64,0x54,0x4C,0x44}, // 'z'
    {0x00,0x08,0x36,0x41,0x00}, // '{'
    {0x00,0x00,0x7F,0x00,0x00}, // '|'
    {0x00,0x41,0x36,0x08,0x00}, // '}'
    {0x10,0x08,0x08,0x10,0x08}, // '~'
};

void lcdDrawChar(uint16_t x, uint16_t y, char c, uint16_t fg, uint16_t bg, uint8_t scale) {
    if (scale == 0) scale = 1;
    uint16_t cw = 6 * scale;
    uint16_t ch = 8 * scale;
    if (x + cw > LCD_W || y + ch > LCD_H) return;

    uint8_t idx = (c >= 0x20 && c <= 0x7E) ? (uint8_t)(c - 0x20) : (uint8_t)('?' - 0x20);
    const uint8_t* glyph = FONT5X7[idx];

    lcdSetWindow(x, y, x + cw - 1, y + ch - 1);
    LCD_RS_SET();
    LCD_CS_CLR();

    for (uint8_t row = 0; row < 8; row++) {
        for (uint8_t sy = 0; sy < scale; sy++) {
            for (uint8_t col = 0; col < 6; col++) {
                bool bit = (col < 5 && row < 7) ? ((glyph[col] >> row) & 0x01) : false;
                uint16_t px = bit ? fg : bg;
                GPIOB->ODR = px;
                for (uint8_t sx = 0; sx < scale; sx++) {
                    LCD_WR_CLR();
                    LCD_WR_SET();
                }
            }
        }
    }
    LCD_CS_SET();
}

void lcdDrawText(uint16_t x, uint16_t y, const char* text, uint16_t fg, uint16_t bg, uint8_t scale, uint16_t maxCols) {
    if (scale == 0) scale = 1;
    uint16_t step = 6 * scale;
    uint16_t curX = x;
    uint16_t colCount = 0;

    while (text && *text) {
        if (maxCols > 0 && colCount >= maxCols) break;
        if (curX + step > LCD_W) break;
        uint8_t ch = (uint8_t)(*text++);
        // 跳过 UTF-8 多字节续字节，非 ASCII 显示 '?' 避免乱码刷屏
        if (ch >= 0x80) {
            if ((ch & 0xC0) == 0xC0) {
                lcdDrawChar(curX, y, '?', fg, bg, scale);
                curX += step;
                colCount++;
            }
            continue;
        }
        lcdDrawChar(curX, y, (char)ch, fg, bg, scale);
        curX += step;
        colCount++;
    }

    // 用背景色填充剩余列，避免旧文本残留
    while (maxCols > 0 && colCount < maxCols && (curX + step <= LCD_W)) {
        lcdDrawChar(curX, y, ' ', fg, bg, scale);
        curX += step;
        colCount++;
    }
}
