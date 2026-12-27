#pragma once

#include <stdint.h>

constexpr uint8_t MARKET_COUNT = 6;
constexpr uint8_t SPARK_LEN    = 10;

struct MarketQuote {
    char    symbol[7];          // e.g. "A50", "QQQ", "DJI", "BTC", "ETH", "USDCNY"
    char    priceStr[11];       // 格式化价格字符串
    int16_t chgPctX100;         // 涨跌幅 * 100 (e.g. +125 = +1.25%)
    bool    valid;
    uint8_t spark[SPARK_LEN];   // 0..100 迷你分时走势点
};

struct MarketBoard {
    uint8_t     count;
    MarketQuote items[MARKET_COUNT];
};

enum MarketRange : uint8_t {
    MARKET_RANGE_DAY = 0, // 日内分时
    MARKET_RANGE_1Y  = 1  // 近一年年线
};

void marketsInit();
void marketsToggleRange();
MarketRange marketsGetRange();
void marketsDrawStatic(bool online);
void marketsUpdate(const MarketBoard& mbDay, const MarketBoard& mb1y, bool online, uint8_t hour, uint8_t minute, uint8_t second);
