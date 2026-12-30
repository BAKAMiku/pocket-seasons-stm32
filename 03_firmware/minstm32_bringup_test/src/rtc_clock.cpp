/**
 * 正点原子 MiniSTM32 V3.5 (STM32F103RCT6) — 硬件 RTC + CR1220 掉电保持驱动
 *
 * 设计要点：
 *   - 直接使用 STM32F1 32 位连续秒计数器 RTC->CNTH:CNTL（纪元：2000-01-01 00:00:00），
 *     配合备份寄存器 BKP->DR1 魔数判定有效性与是否已校时，避免 STM32F1 HAL 仅在 RAM
 *     保存日期导致断电/复位丢失年月日的固有问题。
 *   - 优先使用板载 Y2 32.768 kHz LSE 晶振（CR1220 VBAT 掉电持续走时）；若 LSE 起振超时
 *     则自动回退内部 LSI，保证上电期间离线时钟仍可运行。
 */

#include "rtc_clock.h"

#include <Arduino.h>

namespace {

constexpr uint16_t BKP_MAGIC_INIT   = 0xA55A; // 备份域已初始化且 RTC 已配置
constexpr uint16_t BKP_MAGIC_SYNCED = 0x5AA5; // 计数器已由 PC 同步为真实日期时间
constexpr uint32_t LSE_TIMEOUT_MS   = 2500UL; // 兼容 32.768 kHz 圆柱晶振冷起振 (0.5~2s)
constexpr uint32_t RTC_WAIT_MS      = 250UL;

static RtcSource s_src    = RTC_SRC_NONE;
static bool      s_ready  = false;
static bool      s_synced = false;

static bool isLeapYear(uint16_t y) {
    return ((y % 4U == 0U) && (y % 100U != 0U)) || (y % 400U == 0U);
}

static uint8_t daysInMonth(uint16_t y, uint8_t m) {
    static const uint8_t DM[12] = { 31,28,31,30,31,30,31,31,30,31,30,31 };
    if (m < 1 || m > 12) return 31;
    if (m == 2 && isLeapYear(y)) return 29;
    return DM[m - 1];
}

// 2000-01-01 起算天数（Howard Hinnant 算法，无浮点开销）
static uint32_t daysFrom2000(uint16_t y, uint8_t m, uint8_t d) {
    int32_t yy = (int32_t)y - (m <= 2 ? 1 : 0);
    int32_t era = (yy >= 0 ? yy : yy - 399) / 400;
    uint32_t yoe = (uint32_t)(yy - era * 400);
    uint32_t doy = (153U * (uint32_t)(m + (m > 2 ? -3 : 9)) + 2U) / 5U + (uint32_t)d - 1U;
    uint32_t doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;
    int32_t daysFrom1970 = era * 146097 + (int32_t)doe - 719468;
    int32_t days2000 = daysFrom1970 - 10957; // 1970-01-01 -> 2000-01-01 = 10957 天
    return (days2000 > 0) ? (uint32_t)days2000 : 0UL;
}

static void dateFromDays2000(uint32_t days, uint16_t& outY, uint8_t& outM, uint8_t& outD, uint8_t& outWk) {
    // 2000-01-01 为星期六 (weekday=5, 0=MON..6=SUN)
    outWk = (uint8_t)((days + 5UL) % 7UL);
    int32_t z = (int32_t)days + 10957 + 719468;
    int32_t era = (z >= 0 ? z : z - 146096) / 146097;
    uint32_t doe = (uint32_t)(z - era * 146097);
    uint32_t yoe = (doe - doe / 1460U + doe / 36524U - doe / 146096U) / 365U;
    int32_t y = (int32_t)yoe + era * 400;
    uint32_t doy = doe - (365U * yoe + yoe / 4U - yoe / 100U);
    uint32_t mp = (5U * doy + 2U) / 153U;
    uint32_t d = doy - (153U * mp + 2U) / 5U + 1U;
    uint32_t m = mp + (mp < 10U ? 3U : (uint32_t)-9);
    y += (m <= 2U ? 1 : 0);
    outY = (uint16_t)y;
    outM = (uint8_t)m;
    outD = (uint8_t)d;
}

static bool rtcWaitRtoff() {
    uint32_t start = millis();
    while ((RTC->CRL & RTC_CRL_RTOFF) == 0U) {
        if ((uint32_t)(millis() - start) >= RTC_WAIT_MS) return false;
    }
    return true;
}

static bool rtcWaitRsf() {
    RTC->CRL &= (uint16_t)~RTC_CRL_RSF;
    uint32_t start = millis();
    while ((RTC->CRL & RTC_CRL_RSF) == 0U) {
        if ((uint32_t)(millis() - start) >= RTC_WAIT_MS) return false;
    }
    return true;
}

static uint32_t rtcReadCounter() {
    uint16_t hi1 = RTC->CNTH;
    uint16_t lo  = RTC->CNTL;
    uint16_t hi2 = RTC->CNTH;
    if (hi1 != hi2) {
        lo = RTC->CNTL;
        hi1 = hi2;
    }
    return ((uint32_t)hi1 << 16) | (uint32_t)lo;
}

static bool rtcWriteCounter(uint32_t secs) {
    HAL_PWR_EnableBkUpAccess();
    if (!rtcWaitRtoff()) return false;
    RTC->CRL |= RTC_CRL_CNF;
    RTC->CNTH = (uint16_t)(secs >> 16);
    RTC->CNTL = (uint16_t)(secs & 0xFFFFU);
    RTC->CRL &= (uint16_t)~RTC_CRL_CNF;
    return rtcWaitRtoff();
}

static void rtcConfigureClock() {
    // 1. 优先起振外部 32.768 kHz LSE 晶振
    RCC->BDCR |= RCC_BDCR_LSEON;
    uint32_t start = millis();
    bool lseOk = false;
    while ((uint32_t)(millis() - start) < LSE_TIMEOUT_MS) {
        if ((RCC->BDCR & RCC_BDCR_LSERDY) != 0U) {
            lseOk = true;
            break;
        }
    }

    uint32_t prescaler = 32767UL;
    if (lseOk) {
        RCC->BDCR = (RCC->BDCR & ~RCC_BDCR_RTCSEL_Msk) | RCC_BDCR_RTCSEL_LSE;
        s_src = RTC_SRC_LSE;
        prescaler = 32767UL;
    } else {
        // 2. 回退内部 LSI (~40 kHz)
        RCC->CSR |= RCC_CSR_LSION;
        uint32_t lsiStart = millis();
        while (((RCC->CSR & RCC_CSR_LSIRDY) == 0U) && ((uint32_t)(millis() - lsiStart) < 100UL)) {
        }
        RCC->BDCR = (RCC->BDCR & ~RCC_BDCR_RTCSEL_Msk) | RCC_BDCR_RTCSEL_LSI;
        s_src = RTC_SRC_LSI;
        prescaler = 39999UL;
    }

    RCC->BDCR |= RCC_BDCR_RTCEN;
    (void)rtcWaitRsf();
    if (rtcWaitRtoff()) {
        RTC->CRL |= RTC_CRL_CNF;
        RTC->PRLH = (uint16_t)((prescaler >> 16) & 0x0FU);
        RTC->PRLL = (uint16_t)(prescaler & 0xFFFFU);
        RTC->CRL &= (uint16_t)~RTC_CRL_CNF;
        (void)rtcWaitRtoff();
    }
    BKP->DR1 = BKP_MAGIC_INIT;
}

} // namespace

void rtcClockInit() {
    __HAL_RCC_PWR_CLK_ENABLE();
    __HAL_RCC_BKP_CLK_ENABLE();
    HAL_PWR_EnableBkUpAccess();

    uint16_t dr1 = BKP->DR1;
    uint16_t dr2 = BKP->DR2;
    bool rtcEn = ((RCC->BDCR & RCC_BDCR_RTCEN) != 0U);
    uint32_t rtcSel = (RCC->BDCR & RCC_BDCR_RTCSEL_Msk);

    if ((dr1 == BKP_MAGIC_INIT) && rtcEn && (rtcSel == RCC_BDCR_RTCSEL_LSE)) {
        // 备份域已基于 LSE 正常初始化，绝不触发 BDRST，直接续用 CR1220 保持的时钟
        s_src = RTC_SRC_LSE;
        (void)rtcWaitRsf();
        s_ready  = true;
        s_synced = (dr2 == BKP_MAGIC_SYNCED);
        return;
    }

    // 首次启用或电池曾掉电：重新配置备份域与 RTC 预分频
    RCC->BDCR |= RCC_BDCR_BDRST;
    RCC->BDCR &= ~RCC_BDCR_BDRST;
    HAL_PWR_EnableBkUpAccess();

    rtcConfigureClock();
    BKP->DR2 = 0U;
    s_ready  = true;
    s_synced = false;
}

RtcSource rtcClockSource() {
    return s_src;
}

bool rtcClockIsSynced() {
    return s_ready && s_synced;
}

uint32_t rtcClockGetCounter() {
    if (!s_ready || !s_synced) {
        return 0UL;
    }
    return rtcReadCounter();
}

bool rtcClockGet(RtcDateTime& outDt) {
    outDt.valid   = false;
    outDt.year    = 2000;
    outDt.month   = 1;
    outDt.day     = 1;
    outDt.weekday = 5;
    outDt.hour    = 0;
    outDt.minute  = 0;
    outDt.second  = 0;

    if (!s_ready || !s_synced) {
        return false;
    }

    uint32_t secs = rtcReadCounter();
    uint32_t days = secs / 86400UL;
    uint32_t sod  = secs % 86400UL;

    dateFromDays2000(days, outDt.year, outDt.month, outDt.day, outDt.weekday);
    if (outDt.year < 2020 || outDt.year > 2099) {
        return false;
    }
    outDt.hour   = (uint8_t)(sod / 3600UL);
    outDt.minute = (uint8_t)((sod % 3600UL) / 60UL);
    outDt.second = (uint8_t)(sod % 60UL);
    outDt.valid  = true;
    return true;
}

void rtcClockGetDiag(RtcDiag& outDiag) {
    RtcDateTime dt = {};
    bool ok = rtcClockGet(dt);
    outDiag.source  = static_cast<uint8_t>(s_src);
    outDiag.ready   = s_ready ? 1u : 0u;
    outDiag.synced  = s_synced ? 1u : 0u;
    outDiag.dtValid = ok ? 1u : 0u;
    outDiag.dr1     = BKP->DR1;
    outDiag.dr2     = BKP->DR2;
    outDiag.bdcr    = RCC->BDCR;
    outDiag.counter = rtcReadCounter();
    outDiag.year    = dt.year;
    outDiag.month   = dt.month;
    outDiag.day     = dt.day;
    outDiag.weekday = dt.weekday;
    outDiag.hour    = dt.hour;
    outDiag.minute  = dt.minute;
    outDiag.second  = dt.second;
}

void rtcClockSync(uint16_t year, uint8_t month, uint8_t day,
                  uint8_t hour, uint8_t minute, uint8_t second) {
    if (!s_ready) return;
    if (year < 2020 || year > 2099) return;
    if (month < 1 || month > 12) return;
    if (day < 1 || day > daysInMonth(year, month)) return;
    if (hour > 23 || minute > 59 || second > 59) return;

    uint32_t target = daysFrom2000(year, month, day) * 86400UL
                    + (uint32_t)hour * 3600UL
                    + (uint32_t)minute * 60UL
                    + (uint32_t)second;

    if (s_synced) {
        uint32_t cur = rtcReadCounter();
        int32_t diff = (int32_t)(target - cur);
        if (diff >= -1 && diff <= 1) {
            return; // 误差 <= 1s，无需反复写入备份域
        }
    }

    if (rtcWriteCounter(target)) {
        BKP->DR2 = BKP_MAGIC_SYNCED;
        s_synced = true;
    }
}
