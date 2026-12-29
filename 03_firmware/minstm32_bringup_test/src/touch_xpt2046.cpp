#include "touch_xpt2046.h"
#include "lcd_driver.h"

#include <Arduino.h>

// ===================== 引脚与时序参数 =====================
constexpr uint32_t PIN_T_SCK  = PC0;
constexpr uint32_t PIN_T_PEN  = PC1;
constexpr uint32_t PIN_T_MISO = PC2;
constexpr uint32_t PIN_T_MOSI = PC3;
constexpr uint32_t PIN_T_CS   = PC13;

// XPT2046 12位差分读取命令（PD1:PD0 = 00，读完保持 PENIRQ 使能）
constexpr uint8_t CMD_RD_CH1 = 0xD0;
constexpr uint8_t CMD_RD_CH2 = 0x90;

// 有效 ADC 阈值与抖动容差
constexpr uint16_t ADC_VALID_MIN  = 120;
constexpr uint16_t ADC_VALID_MAX  = 3980;
constexpr int16_t  ADC_JITTER_MAX = 80;

// 防误触与防抖时间常量 (ms)
constexpr uint32_t PRESS_DEBOUNCE_MS   = 45UL;  // 稳定按压确认时间
constexpr uint32_t RELEASE_DEBOUNCE_MS = 60UL;  // 稳定抬手确认时间
constexpr uint32_t CLICK_COOLDOWN_MS   = 350UL; // 两次点击最小冷却间隔
constexpr uint32_t PAGE_GUARD_MS       = 300UL; // 切页后防误触保护期

enum TouchState : uint8_t {
    TS_IDLE = 0,
    TS_PRESS_DEBOUNCE,
    TS_PRESSED,
    TS_RELEASE_DEBOUNCE
};

static TouchState s_state          = TS_IDLE;
static uint32_t   s_stateStartMs   = 0;
static uint32_t   s_lastClickMs    = 0;
static uint32_t   s_guardUntilMs   = 0;
static uint16_t   s_sampleRawX     = 2048;
static uint16_t   s_sampleRawY     = 2048;

static inline void spiDelay() {
    delayMicroseconds(2);
}

static void spiWriteByte(uint8_t data) {
    for (uint8_t i = 0; i < 8; i++) {
        digitalWrite(PIN_T_MOSI, (data & 0x80) ? HIGH : LOW);
        data <<= 1;
        digitalWrite(PIN_T_SCK, LOW);
        spiDelay();
        digitalWrite(PIN_T_SCK, HIGH);
        spiDelay();
    }
}

static uint16_t xptReadRawChannel(uint8_t cmd) {
    uint16_t val = 0;
    digitalWrite(PIN_T_SCK, LOW);
    digitalWrite(PIN_T_MOSI, LOW);
    digitalWrite(PIN_T_CS, LOW);
    spiWriteByte(cmd);
    delayMicroseconds(6); // 等待 ADC 采样转换
    digitalWrite(PIN_T_SCK, LOW);
    spiDelay();
    digitalWrite(PIN_T_SCK, HIGH); // 1 个时钟清除 BUSY
    spiDelay();
    digitalWrite(PIN_T_SCK, LOW);

    for (uint8_t i = 0; i < 12; i++) {
        val <<= 1;
        digitalWrite(PIN_T_SCK, LOW);
        spiDelay();
        digitalWrite(PIN_T_SCK, HIGH);
        if (digitalRead(PIN_T_MISO) == HIGH) {
            val |= 1;
        }
        spiDelay();
    }
    digitalWrite(PIN_T_CS, HIGH);
    return val & 0x0FFF;
}

// 5 次采样去掉最大最小值后取均值（中值抗脉冲干扰）
static uint16_t readFilteredChannel(uint8_t cmd) {
    uint16_t buf[5];
    for (uint8_t i = 0; i < 5; i++) {
        buf[i] = xptReadRawChannel(cmd);
    }
    // 简单插入排序
    for (uint8_t i = 1; i < 5; i++) {
        uint16_t key = buf[i];
        int8_t j = (int8_t)i - 1;
        while (j >= 0 && buf[j] > key) {
            buf[j + 1] = buf[j];
            j--;
        }
        buf[j + 1] = key;
    }
    return (uint16_t)((buf[1] + buf[2] + buf[3]) / 3U);
}

static bool sampleValidTouch(uint16_t& rawX, uint16_t& rawY) {
    if (digitalRead(PIN_T_PEN) != LOW) {
        return false;
    }

    // 连续两次滤波读数，校验抖动容差
    uint16_t x1 = readFilteredChannel(CMD_RD_CH2);
    uint16_t y1 = readFilteredChannel(CMD_RD_CH1);
    uint16_t x2 = readFilteredChannel(CMD_RD_CH2);
    uint16_t y2 = readFilteredChannel(CMD_RD_CH1);

    // 读完后再次确认 PEN 仍处于按压态，避免抬手瞬间的半悬空数据
    if (digitalRead(PIN_T_PEN) != LOW) {
        return false;
    }

    int16_t dx = (int16_t)x1 - (int16_t)x2;
    int16_t dy = (int16_t)y1 - (int16_t)y2;
    if (dx < 0) dx = -dx;
    if (dy < 0) dy = -dy;
    if (dx > ADC_JITTER_MAX || dy > ADC_JITTER_MAX) {
        return false;
    }

    uint16_t mx = (uint16_t)((x1 + x2) >> 1);
    uint16_t my = (uint16_t)((y1 + y2) >> 1);
    if (mx < ADC_VALID_MIN || mx > ADC_VALID_MAX || my < ADC_VALID_MIN || my > ADC_VALID_MAX) {
        return false;
    }

    rawX = mx;
    rawY = my;
    return true;
}

static int16_t mapRangeClamped(uint16_t val, uint16_t inMin, uint16_t inMax, int16_t outMin, int16_t outMax) {
    if (val <= inMin) return outMin;
    if (val >= inMax) return outMax;
    int32_t num = (int32_t)(val - inMin) * (int32_t)(outMax - outMin);
    return (int16_t)(outMin + num / (int32_t)(inMax - inMin));
}

void touchInit() {
    pinMode(PIN_T_SCK, OUTPUT);
    pinMode(PIN_T_MOSI, OUTPUT);
    pinMode(PIN_T_CS, OUTPUT);
    pinMode(PIN_T_PEN, INPUT_PULLUP);
    pinMode(PIN_T_MISO, INPUT_PULLUP);

    digitalWrite(PIN_T_CS, HIGH);
    digitalWrite(PIN_T_SCK, LOW);
    digitalWrite(PIN_T_MOSI, LOW);

    // 触发一次空闲读以使能 XPT2046 PENIRQ 输出
    (void)xptReadRawChannel(CMD_RD_CH1);

    s_state = TS_IDLE;
    s_stateStartMs = 0;
    s_lastClickMs = 0;
    s_guardUntilMs = 0;
}

void touchReset(uint32_t nowMs) {
    s_state = TS_IDLE;
    s_stateStartMs = nowMs;
    s_guardUntilMs = nowMs + PAGE_GUARD_MS;
}

bool touchPollClick(uint32_t nowMs, int16_t& outX, int16_t& outY) {
    // 切页保护期内屏蔽触摸，防止翻页动作误触屏幕
    if ((int32_t)(nowMs - s_guardUntilMs) < 0) {
        return false;
    }

    bool penLow = (digitalRead(PIN_T_PEN) == LOW);

    switch (s_state) {
        case TS_IDLE:
            if (penLow) {
                uint16_t rx = 0, ry = 0;
                if (sampleValidTouch(rx, ry)) {
                    s_sampleRawX = rx;
                    s_sampleRawY = ry;
                    s_state = TS_PRESS_DEBOUNCE;
                    s_stateStartMs = nowMs;
                }
            }
            return false;

        case TS_PRESS_DEBOUNCE:
            if (!penLow) {
                s_state = TS_IDLE;
                return false;
            }
            if (nowMs - s_stateStartMs >= PRESS_DEBOUNCE_MS) {
                uint16_t rx = 0, ry = 0;
                if (!sampleValidTouch(rx, ry)) {
                    s_state = TS_IDLE;
                    return false;
                }
                s_sampleRawX = rx;
                s_sampleRawY = ry;
                s_state = TS_PRESSED;
                s_stateStartMs = nowMs;

                // 冷却期校验：避免快速双击或回弹重复触发
                if (s_lastClickMs == 0 || (nowMs - s_lastClickMs >= CLICK_COOLDOWN_MS)) {
                    s_lastClickMs = nowMs;
                    // 映射到横屏 320x240（ILI9341 0x28 横屏下 X 正向、Y 反向，ALIENTEK 2.8" 典型有效 ADC 范围 220..3880）
                    outX = mapRangeClamped(s_sampleRawX, 220, 3880, 0, LCD_W - 1);
                    outY = mapRangeClamped(s_sampleRawY, 220, 3880, LCD_H - 1, 0);
                    return true;
                }
            }
            return false;

        case TS_PRESSED:
            // 按住不放期间绝不重复触发，等待 PEN 释放
            if (!penLow) {
                s_state = TS_RELEASE_DEBOUNCE;
                s_stateStartMs = nowMs;
            }
            return false;

        case TS_RELEASE_DEBOUNCE:
            if (penLow) {
                // 抬手瞬间回弹，退回 PRESSED 继续等待完全松手
                s_state = TS_PRESSED;
                return false;
            }
            if (nowMs - s_stateStartMs >= RELEASE_DEBOUNCE_MS) {
                s_state = TS_IDLE;
            }
            return false;
    }
    return false;
}
