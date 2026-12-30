#pragma once

#include <stdint.h>

struct WeatherInfo {
    bool     valid;
    bool     dateValid;
    uint16_t year;
    uint8_t  month;
    uint8_t  day;
    uint8_t  weekday;      // 0=MON .. 6=SUN
    uint8_t  weatherCode;  // 0=SUNNY, 1=PARTLY, 2=CLOUDY, 3=RAIN, 4=STORM, 5=SNOW, 6=FOG
    int8_t   tempC;
    int8_t   feelsC;
    int8_t   tempMinC;
    int8_t   tempMaxC;
    uint8_t  humidity;
    uint8_t  windKmh;
    char     city[17];
    char     cond[17];
};

void clockWeatherInit();
void clockWeatherCycleSeason();
void clockWeatherDrawStatic(bool online);
void clockWeatherUpdate(const WeatherInfo& w, bool online, uint8_t hour, uint8_t minute, uint8_t second, uint32_t nowMs,
                        bool rtcValid = false, uint16_t rtcYear = 0, uint8_t rtcMonth = 0, uint8_t rtcDay = 0, uint8_t rtcWeekday = 0);
