/**
 * 正点原子 MiniSTM32 (STM32F103RCT6) — Windows PC 双页桌面监控终端 v1.5
 *
 * 指示灯与按键规范：
 *   - LED0 (PA8, 红灯): 常灭
 *   - LED1 (PD2, 绿灯): 1 秒慢闪（亮 1s / 灭 1s），代表程序正常运行
 *   - WK_UP (PA0): 全局向后翻页（页面 1 <-> 页面 2）
 *   - KEY0 (PC5) / KEY1 (PA15):
 *       * 页面 1（Windows PC 系统监控）: 禁用
 *       * 页面 2（电脑音量与多媒体详情）: KEY0=音量减, KEY1=音量加（上报 DEV_EVENT 0x81）
 *   - RESET (NRST): 硬件强制重启
 */

#include <Arduino.h>
#include <stdio.h>
#include <string.h>

#include "env_backlog.h"
#include "ir_receiver.h"
#include "lcd_driver.h"
#include "pms5003_driver.h"
#include "protocol_cdc.h"
#include "bridge_telemetry_router.h"
#include "rtc_clock.h"
#include "scd40_driver.h"
#include "touch_xpt2046.h"
#include "ui_aquarium.h"
#include "ui_clock_weather.h"
#include "ui_env.h"
#include "ui_ir_test.h"
#include "ui_markets.h"
#include "ui_mcu_bar.h"
#include "ui_media.h"
#include "ui_status_icons.h"
#include "ui_sysmon.h"
#include "ui_tank_battle.h"
#include "ui_tetris.h"

// ===================== 1. 硬件引脚与版本定义 =====================
constexpr uint8_t FW_MAJOR = 2;
constexpr uint8_t FW_MINOR = 9;
constexpr uint8_t FW_PATCH = 7; // + PMS5003 RX-only PA3/PA4 driver, 30s warmup/sleep & PM backlog

constexpr uint32_t PIN_LED_RED   = PA8;  // LED0 红灯（低电平亮）-> 常灭
constexpr uint32_t PIN_LED_GREEN = PD2;  // LED1 绿灯（低电平亮）-> 1 秒慢闪
constexpr uint32_t PIN_KEY0      = PC5;  // 上拉，按下 LOW
constexpr uint32_t PIN_KEY1      = PA15; // 上拉，按下 LOW（需禁 JTAG）
constexpr uint32_t PIN_WKUP      = PA0;  // 下拉，按下 HIGH

// ===================== 2. 运行态数据模型 =====================
enum UiPage : uint8_t {
    PAGE_AQUARIUM = 0, // 页面 1：赛博鱼缸（KEY0 / 触屏喂食）
    PAGE_SYSMON   = 1, // 页面 2：Windows PC CPU/网络/内存 Top5 监控
    PAGE_MEDIA    = 2, // 页面 3：Windows 音量与多媒体详情
    PAGE_CLOCK    = 3, // 页面 4：桌面四季 · 复古翻页时钟 + 实时天气
    PAGE_MARKETS  = 4, // 页面 5：全球金融行情看板（A50/QQQ/DJI/BTC/ETH/USDCNY）
    PAGE_ENV      = 5, // 页面 6：室内空气监测（SCD40 CO2 + 温湿度，独立于 PC 运行）
    PAGE_TANK     = 6, // 页面 7：坦克大战（原红外调试页隐藏，长按 KEY1 5 秒进入/退出调试模式）
    PAGE_TETRIS   = 7, // 页面 8：俄罗斯方块（NEC 红外遥控 + 局部脏矩形低 CPU 渲染）
    PAGE_COUNT    = 8
};

struct AppState {
    UiPage      page          = PAGE_AQUARIUM;
    bool        online        = false;
    uint32_t    lastCommMs    = 0;
    uint8_t     themeIdx      = 0;

    SysStats    stats         = {};
    bool        statsDirty    = false;

    MediaDetail media         = {};
    bool        mediaDirty    = false;

    WeatherInfo weather       = {};
    bool        weatherDirty  = false;

    MarketBoard markets       = {};
    MarketBoard markets1y     = {};
    bool        marketsDirty  = false;

    bool        envDirty      = false;
    bool        irDirty       = false;
    bool        debugMode     = false;
    bool        uiDirtyStatic = true;
    bool        hasPcTime     = false;
};

static AppState g_app;
static Scd40Driver g_scd40;
static Pms5003Driver g_pms5003;
static env_backlog::EnvBacklogManager g_envBacklog;
static ir_nec::RepeatThrottle g_irVolThrottle;
static bool     g_irRedLedActive  = false;
static uint32_t g_irRedLedStartMs = 0;
static ps_proto::FrameParser  g_usbParser;
static ps_proto::FrameParser  g_uartParser;
static ps_proto::SessionState g_session;
static uint8_t g_txSeq = 0;
static Stream* g_activePort = nullptr;
static ps_bridge::BridgeStatusTracker g_bridgeStatus;

// 睡眠模式状态（无操作 15 分钟自动降亮度至 1%，仅支持触摸或 WK_UP 唤醒）
constexpr uint32_t SLEEP_IDLE_TIMEOUT_MS = 15UL * 60UL * 1000UL;
constexpr uint8_t  SLEEP_BACKLIGHT_PCT   = 1U;
constexpr uint8_t  AWAKE_BACKLIGHT_PCT   = 100U;
// 长按 KEY1 (PA15) 5 秒进入/退出隐藏调试模式（原红外遥控调试界面）
constexpr uint32_t KEY1_DEBUG_HOLD_MS    = 5000UL;

static bool     g_sleepActive        = false;
static uint32_t g_lastUserActivityMs = 0;
static uint32_t g_lastSleepDrawMs    = 0;
static uint8_t  g_sleepLastMinute    = 255U;

static inline void noteUserActivity(uint32_t now) {
    g_lastUserActivityMs = now;
}

static void enterSleepMode(uint32_t now) {
    if (g_sleepActive) return;
    g_sleepActive     = true;
    g_lastSleepDrawMs = now;
    g_sleepLastMinute = 255U;
    if (g_app.page == PAGE_TETRIS) {
        tetrisOnLeavePage();
    }
    lcdSetBacklightPercent(SLEEP_BACKLIGHT_PCT);
}

static void exitSleepMode(uint32_t now) {
    if (!g_sleepActive) return;
    g_sleepActive        = false;
    g_lastUserActivityMs = now;
    lcdSetBacklightPercent(AWAKE_BACKLIGHT_PCT);
    touchReset(now);
    g_app.statsDirty   = true;
    g_app.mediaDirty   = true;
    g_app.weatherDirty = true;
    g_app.marketsDirty = true;
    g_app.envDirty     = true;
    g_app.irDirty      = true;
}

static inline uint16_t rdU16LE(const uint8_t* p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline void wrU16LE(uint8_t* p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline void wrU32LE(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void sendIrDiag(Stream& port) {
    ir_nec::IrStats st = irReceiverStats();
    ir_nec::IrEvent ev = {};
    bool hasEv = irTestGetLastEvent(ev);
    uint32_t nowMs = millis();

    uint8_t buf[50];
    buf[0] = static_cast<uint8_t>(g_app.page);
    buf[1] = irReceiverPinLevel() ? 1u : 0u;
    buf[2] = static_cast<uint8_t>(st.lastError);
    buf[3] = st.lastBits;
    wrU32LE(&buf[4],  st.edgeCount);
    wrU32LE(&buf[8],  st.glitchCount);
    wrU32LE(&buf[12], st.frameCount);
    wrU32LE(&buf[16], st.repeatCount);
    wrU32LE(&buf[20], st.errorCount);
    wrU32LE(&buf[24], st.lastRawBits);
    wrU16LE(&buf[28], st.lastLeaderLow);
    wrU16LE(&buf[30], st.lastLeaderHi);
    wrU16LE(&buf[32], st.lastLowUs);
    wrU16LE(&buf[34], st.lastHighUs);
    wrU16LE(&buf[36], hasEv ? ev.addr : 0u);
    buf[38] = hasEv ? ev.cmd : 0u;
    buf[39] = hasEv ? static_cast<uint8_t>(ev.key) : 0u;
    buf[40] = (hasEv && ev.isRepeat) ? 1u : 0u;
    buf[41] = hasEv ? 1u : 0u;
    wrU32LE(&buf[42], (st.edgeCount > 0) ? (uint32_t)(nowMs - st.lastEdgeMs) : 0xFFFFFFFFUL);
    wrU32LE(&buf[46], (st.errorCount > 0) ? (uint32_t)(nowMs - st.lastErrMs) : 0xFFFFFFFFUL);

    ps_proto::sendFrame(port, ps_proto::CMD_IR_DIAG, g_txSeq++, buf, sizeof(buf));
}

static inline uint32_t rdU32LE(const uint8_t* p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void copyField(char* dst, size_t dstCap, const uint8_t* src, uint16_t& offset, uint16_t totalLen, uint8_t fieldLen) {
    uint16_t avail = (offset < totalLen) ? (totalLen - offset) : 0;
    uint16_t n = (fieldLen < avail) ? fieldLen : avail;
    size_t copyN = (n < dstCap - 1) ? n : (dstCap - 1);
    if (copyN > 0) {
        memcpy(dst, src + offset, copyN);
    }
    dst[copyN] = '\0';
    offset = (uint16_t)(offset + n);
}

// ===================== 3. 协议帧处理 =====================
static void sendRtcDiag(Stream& port) {
    RtcDiag d = {};
    rtcClockGetDiag(d);
    uint8_t buf[24];
    buf[0] = d.source;
    buf[1] = d.ready;
    buf[2] = d.synced;
    buf[3] = d.dtValid;
    wrU16LE(&buf[4], d.dr1);
    wrU16LE(&buf[6], d.dr2);
    wrU32LE(&buf[8], d.bdcr);
    wrU32LE(&buf[12], d.counter);
    wrU16LE(&buf[16], d.year);
    buf[18] = d.month;
    buf[19] = d.day;
    buf[20] = d.weekday;
    buf[21] = d.hour;
    buf[22] = d.minute;
    buf[23] = d.second;
    ps_proto::sendFrame(port, ps_proto::CMD_RTC_DIAG, g_txSeq++, buf, sizeof(buf));
}

static void getDisplayClock(uint8_t& outH, uint8_t& outM, uint8_t& outS, RtcDateTime* outRtc = nullptr) {
    RtcDateTime rt = {};
    bool hasRtc = rtcClockGet(rt);
    if (outRtc != nullptr) {
        *outRtc = rt;
    }
    if (g_app.online && g_app.hasPcTime) {
        outH = g_app.stats.hour;
        outM = g_app.stats.minute;
        outS = g_app.stats.second;
    } else if (hasRtc) {
        outH = rt.hour;
        outM = rt.minute;
        outS = rt.second;
    } else {
        outH = g_app.stats.hour;
        outM = g_app.stats.minute;
        outS = g_app.stats.second;
    }
}

static void sendIrPulses(Stream& port) {
    uint16_t pulses[96];
    uint8_t cnt = irReceiverCopyPulses(pulses, 96);
    uint8_t buf[1 + 96 * 2];
    buf[0] = cnt;
    for (uint8_t i = 0; i < cnt; i++) {
        wrU16LE(&buf[1 + i * 2], pulses[i]);
    }
    ps_proto::sendFrame(port, ps_proto::CMD_IR_PULSES, g_txSeq++, buf, (uint16_t)(1 + cnt * 2));
}

static void sendCurrentEnvTelemetryTo(bool sendUsb, bool sendUart) {
    if (!sendUsb && !sendUart) return;
    // 同一采样快照：USB 与 Serial1 同时在线时保证两端内容严格一致（v1.3 §3.2）
    const env_core::EnvSnapshot& snap = g_scd40.core().snapshot();
    uint32_t nowMs = millis();
    uint8_t status = 0;
    bool pmOk  = (snap.pm.state == env_core::ENV_OK);
    bool co2Ok = (snap.co2.state == env_core::ENV_OK) && g_scd40.core().isCo2PublishReady(nowMs);
    bool trhOk = (snap.trH.state == env_core::ENV_OK) && g_scd40.core().isTrhPublishReady(nowMs);
    if (pmOk)  status |= ps_proto::ENV_STATUS_PM_VALID;
    if (co2Ok) status |= ps_proto::ENV_STATUS_CO2_VALID;
    if (trhOk) status |= ps_proto::ENV_STATUS_TRH_VALID;
    if (snap.demoMode) status |= ps_proto::ENV_STATUS_DEMO;
    const uint16_t pm25Val = pmOk  ? snap.pm25Ug  : 0U;
    const uint16_t pm10Val = pmOk  ? snap.pm10Ug  : 0U;
    const uint16_t co2Val  = co2Ok ? snap.co2Ppm  : 0U;
    const int16_t  tempVal = trhOk ? snap.tempX10 : 0;
    const uint16_t humiVal = trhOk ? snap.humiX10 : 0U;
    if (sendUsb) {
        ps_proto::sendEnvTelemetry(
            Serial, g_txSeq, status, pm25Val, pm10Val, co2Val, tempVal, humiVal);
    }
    if (sendUart) {
        ps_proto::sendEnvTelemetry(
            Serial1, g_txSeq, status, pm25Val, pm10Val, co2Val, tempVal, humiVal);
    }
}

static void syncTopStatusIcons() {
    // App 图标绑定桌面伴侣会话 g_app.online；
    // Wi-Fi 图标仅绑定 ESP32-C3 上报的独立 Wi-Fi 连接态（与桌面 App 是否在线解耦）；
    // 电池图标预留（STATUS_BATTERY_RESERVED）。
    statusIconsSet(g_app.online, g_bridgeStatus.wifiConnected(), STATUS_BATTERY_RESERVED, false);
}

static void markRemotePagesDirty() {
    g_app.statsDirty   = true;
    g_app.mediaDirty   = true;
    g_app.weatherDirty = true;
    g_app.marketsDirty = true;
    g_app.envDirty     = true;
}

static void handleIncomingFrame(const ps_proto::Frame& f, Stream& srcPort, ps_proto::PortId portId, uint32_t now) {
    // ESP32-C3 无线桥状态帧（0x0D）：严验 PORT_UART + 4B 载荷，更新桥存活与 Wi-Fi 态，严禁建立或刷新 PC 会话
    if (f.cmd == ps_proto::CMD_BRIDGE_STATUS) {
        g_bridgeStatus.onBridgeStatusFrame(portId, f, now);
        return;
    }

    ps_proto::SessionDecision dec = g_session.onFrame(portId, f, now);
    if (dec.action == ps_proto::FrameAction::IGNORE) {
        return;
    }
    if (dec.action == ps_proto::FrameAction::DIAG_ONLY) {
        if (f.len >= 1 && f.payload[0] == 2) {
            sendIrPulses(srcPort);
        } else if (f.len >= 1 && f.payload[0] == 3) {
            sendRtcDiag(srcPort);
        } else {
            sendIrDiag(srcPort);
        }
        return;
    }

    g_activePort     = &srcPort;
    g_app.online     = g_session.online();
    g_app.lastCommMs = g_session.lastCommMs();

    if (dec.becameOnline) {
        g_envBacklog.invalidateSession();
        markRemotePagesDirty();
    }
    if (dec.sendDevInfo) {
        ps_proto::sendDevInfo(srcPort, g_txSeq, FW_MAJOR, FW_MINOR, FW_PATCH, LCD_W, LCD_H);
    }

    switch (f.cmd) {
        case ps_proto::CMD_HEARTBEAT:
            break;

        case ps_proto::CMD_SYS_STATS:
            if (f.len >= 24) {
                g_app.stats.cpuPct     = f.payload[0];
                g_app.stats.ramPct     = f.payload[1];
                g_app.stats.cpuMhz     = rdU16LE(&f.payload[2]);
                g_app.stats.ramUsedMb  = rdU32LE(&f.payload[4]);
                g_app.stats.ramTotalMb = rdU32LE(&f.payload[8]);
                g_app.stats.netRxBps   = rdU32LE(&f.payload[12]);
                g_app.stats.netTxBps   = rdU32LE(&f.payload[16]);
                g_app.stats.hour       = f.payload[20];
                g_app.stats.minute     = f.payload[21];
                g_app.stats.second     = f.payload[22];
                g_app.stats.flags      = f.payload[23];
                g_app.hasPcTime        = true;
                g_app.statsDirty       = true;
                sysmonRecordCpuSample(g_app.stats.cpuPct, now);
                if (g_app.weather.dateValid) {
                    rtcClockSync(g_app.weather.year, g_app.weather.month, g_app.weather.day,
                                 g_app.stats.hour, g_app.stats.minute, g_app.stats.second);
                }

                // 同步时钟到页面 2 / 4 / 5
                g_app.media.hour   = g_app.stats.hour;
                g_app.media.minute = g_app.stats.minute;
                g_app.media.second = g_app.stats.second;
                if (g_app.page == PAGE_MEDIA) {
                    g_app.mediaDirty = true;
                } else if (g_app.page == PAGE_CLOCK) {
                    g_app.weatherDirty = true;
                } else if (g_app.page == PAGE_MARKETS) {
                    g_app.marketsDirty = true;
                } else if (g_app.page == PAGE_ENV) {
                    g_app.envDirty = true;
                }
            }
            break;

        case ps_proto::CMD_MEDIA_DETAIL:
            if (f.len >= 7) {
                g_app.media.playState = f.payload[0];
                g_app.media.volPct    = (f.payload[1] > 100) ? 100 : f.payload[1];
                g_app.media.muted     = f.payload[2];
                uint8_t titleLen      = f.payload[3];
                uint8_t artistLen     = f.payload[4];
                uint8_t albumLen      = f.payload[5];
                uint8_t sourceLen     = f.payload[6];

                uint16_t off = 7;
                copyField(g_app.media.title,  sizeof(g_app.media.title),  f.payload, off, f.len, titleLen);
                copyField(g_app.media.artist, sizeof(g_app.media.artist), f.payload, off, f.len, artistLen);
                copyField(g_app.media.album,  sizeof(g_app.media.album),  f.payload, off, f.len, albumLen);
                copyField(g_app.media.source, sizeof(g_app.media.source), f.payload, off, f.len, sourceLen);
                g_app.mediaDirty = true;
            }
            break;

        case ps_proto::CMD_RAM_TOP5:
            if (f.len >= 1) {
                uint8_t cnt = f.payload[0];
                if (cnt > RAM_TOP_MAX) cnt = RAM_TOP_MAX;
                uint16_t off = 1;
                uint8_t parsed = 0;
                for (uint8_t i = 0; i < cnt; i++) {
                    if (off + 5 > f.len) break;
                    uint32_t mb = rdU32LE(&f.payload[off]);
                    uint8_t nlen = f.payload[off + 4];
                    off = (uint16_t)(off + 5);
                    copyField(g_app.stats.topApps[i].name, sizeof(g_app.stats.topApps[i].name), f.payload, off, f.len, nlen);
                    g_app.stats.topApps[i].memMb = mb;
                    parsed++;
                }
                for (uint8_t i = parsed; i < RAM_TOP_MAX; i++) {
                    g_app.stats.topApps[i].name[0] = '\0';
                    g_app.stats.topApps[i].memMb = 0;
                }
                g_app.stats.topAppCount = parsed;
                g_app.statsDirty = true;
            }
            break;

        case ps_proto::CMD_WEATHER:
            if (f.len >= 14) {
                uint16_t yr = rdU16LE(&f.payload[0]);
                uint8_t  mo = f.payload[2];
                uint8_t  dy = f.payload[3];
                g_app.weather.dateValid   = (yr >= 2000 && mo >= 1 && mo <= 12 && dy >= 1 && dy <= 31);
                g_app.weather.valid       = ((f.payload[5] & 0x80u) == 0u);
                g_app.weather.year        = yr;
                g_app.weather.month       = mo;
                g_app.weather.day         = dy;
                g_app.weather.weekday     = f.payload[4];
                g_app.weather.weatherCode = (uint8_t)(f.payload[5] & 0x7Fu);
                g_app.weather.tempC       = (int8_t)f.payload[6];
                g_app.weather.feelsC      = (int8_t)f.payload[7];
                g_app.weather.tempMinC    = (int8_t)f.payload[8];
                g_app.weather.tempMaxC    = (int8_t)f.payload[9];
                g_app.weather.humidity    = f.payload[10];
                g_app.weather.windKmh     = f.payload[11];
                uint8_t cityLen           = f.payload[12];
                uint8_t condLen           = f.payload[13];
                uint16_t off = 14;
                copyField(g_app.weather.city, sizeof(g_app.weather.city), f.payload, off, f.len, cityLen);
                copyField(g_app.weather.cond, sizeof(g_app.weather.cond), f.payload, off, f.len, condLen);
                g_app.weatherDirty = true;
                if (g_app.weather.dateValid && g_app.hasPcTime) {
                    rtcClockSync(g_app.weather.year, g_app.weather.month, g_app.weather.day,
                                 g_app.stats.hour, g_app.stats.minute, g_app.stats.second);
                }
            }
            break;

        case ps_proto::CMD_MARKETS:
        case ps_proto::CMD_MARKETS_1Y:
            if (f.len >= 1) {
                MarketBoard& target = (f.cmd == ps_proto::CMD_MARKETS_1Y) ? g_app.markets1y : g_app.markets;
                uint8_t cnt = f.payload[0];
                if (cnt > MARKET_COUNT) cnt = MARKET_COUNT;
                uint16_t off = 1;
                uint8_t parsed = 0;
                for (uint8_t i = 0; i < cnt; i++) {
                    if (off + 29 > f.len) break;
                    MarketQuote& q = target.items[i];
                    memcpy(q.symbol, &f.payload[off], 6);
                    q.symbol[6] = '\0';
                    memcpy(q.priceStr, &f.payload[off + 6], 10);
                    q.priceStr[10] = '\0';
                    q.chgPctX100 = (int16_t)rdU16LE(&f.payload[off + 16]);
                    q.valid = (f.payload[off + 18] != 0);
                    memcpy(q.spark, &f.payload[off + 19], SPARK_LEN);
                    off = (uint16_t)(off + 29);
                    parsed++;
                }
                target.count = parsed;
                g_app.marketsDirty = true;
            }
            break;

        case ps_proto::CMD_DISPLAY_CTRL:
            if (f.len >= 2 && f.payload[1] == 1U) {
                enterSleepMode(now);
                if (f.payload[0] > 0 && f.payload[0] <= 100U) {
                    lcdSetBacklightPercent(f.payload[0]);
                }
            } else if (f.len >= 1) {
                if (g_sleepActive && f.payload[0] > SLEEP_BACKLIGHT_PCT) {
                    exitSleepMode(now);
                }
                uint8_t pct = (f.payload[0] == 0U) ? 0U : ((f.payload[0] <= 100U) ? f.payload[0] : 100U);
                lcdSetBacklightPercent(pct);
            }
            break;

        case ps_proto::CMD_ENV_SYNC: {
            env_backlog::SyncRequest req = {};
            if (env_backlog::decodeSyncRequest(f.payload, f.len, req)) {
                env_backlog::SyncResponse resp = {};
                if (g_envBacklog.handleSyncRequest(req, resp)) {
                    uint8_t txBuf[env_backlog::BACKLOG_HDR_SIZE +
                                  env_backlog::MAX_BATCH_RECORDS * env_backlog::RECORD_WIRE_SIZE];
                    uint16_t txLen = env_backlog::encodeSyncResponse(resp, txBuf, sizeof(txBuf));
                    if (txLen > 0) {
                        ps_proto::sendFrame(srcPort, ps_proto::CMD_ENV_BACKLOG, g_txSeq++, txBuf, txLen);
                    }
                }
            }
            break;
        }

        default:
            break;
    }
}

static void pollTransport(Stream& port, ps_proto::FrameParser& parser, ps_proto::PortId portId, uint32_t now) {
    parser.expirePartial(now);
    ps_proto::Frame frame;
    int budget = 256;
    while (budget-- > 0 && port.available() > 0) {
        int ch = port.read();
        if (ch < 0) break;
        if (parser.feed((uint8_t)ch, frame, now)) {
            handleIncomingFrame(frame, port, portId, now);
        }
    }
}

static void setDebugMode(bool enable, uint32_t now) {
    if (g_app.debugMode == enable) return;
    g_app.debugMode = enable;
    envUiSetDiagMode(enable);
    if (!enable && g_app.page == PAGE_TANK) {
        tankBattleEnter(now);
    }
    g_app.uiDirtyStatic = true;
    g_app.statsDirty    = true;
    g_app.mediaDirty    = true;
    g_app.weatherDirty  = true;
    g_app.marketsDirty  = true;
    g_app.envDirty      = true;
    g_app.irDirty       = true;
    touchReset(now);
}

static void switchToPage(UiPage nextPage, uint32_t now) {
    if (nextPage >= PAGE_COUNT) return;
    if (g_app.page == PAGE_TETRIS && nextPage != PAGE_TETRIS) {
        tetrisOnLeavePage();
    }
    if (nextPage == PAGE_TANK && !g_app.debugMode && g_app.page != PAGE_TANK) {
        tankBattleEnter(now);
    }
    if (nextPage == PAGE_ENV) {
        envUiSetDiagMode(g_app.debugMode);
    }
    g_app.page          = nextPage;
    g_app.uiDirtyStatic = true;
    g_app.statsDirty    = true;
    g_app.mediaDirty    = true;
    g_app.weatherDirty  = true;
    g_app.marketsDirty  = true;
    g_app.envDirty      = true;
    g_app.irDirty       = true;
    touchReset(now);
}

static void adjustVolumeByStep(int8_t dir) {
    if (g_app.online && g_activePort) {
        ps_proto::sendDevEvent(*g_activePort,
                               g_txSeq,
                               (dir < 0) ? ps_proto::EVT_ROTATE_LEFT : ps_proto::EVT_ROTATE_RIGHT,
                               static_cast<uint8_t>(g_app.page));
    }
    if (dir < 0) {
        if (g_app.media.volPct >= 2) g_app.media.volPct -= 2;
        else g_app.media.volPct = 0;
    } else {
        if (g_app.media.volPct <= 98) g_app.media.volPct += 2;
        else g_app.media.volPct = 100;
    }
    g_app.mediaDirty = true;
}

static void handleIrEvent(const ir_nec::IrEvent& ev, uint32_t now) {
    // 睡眠模式下仅支持触摸或 WK_UP 唤醒，屏蔽红外操作与红灯闪烁
    if (g_sleepActive) {
        return;
    }
    noteUserActivity(now);

    // 收到红外信号，DS0 红灯点亮 25ms 提示
    g_irRedLedActive  = true;
    g_irRedLedStartMs = now;
    digitalWrite(PIN_LED_RED, LOW);

    // 始终同步记录到第 7 页测试页历史
    irTestRecordEvent(ev);
    g_app.irDirty = true;

    // 若背光已关闭：任意红外新按键先仅唤醒背光，避免盲操误翻页/误喂食
    if (!lcdIsBacklightOn()) {
        if (!ev.isRepeat) {
            lcdSetBacklight(true);
            touchReset(now);
        }
        return;
    }

    // 页面 7 处于调试模式且为 CAPTURE 测试态时，拦截所有红外键仅在 LCD 上展示
    if (g_app.page == PAGE_TANK && g_app.debugMode && irTestIsCaptureMode()) {
        return;
    }

    // 电源与音量键在非 CAPTURE 模式下全局生效
    if (ev.key == ir_nec::KEY_POWER) {
        if (!ev.isRepeat) {
            lcdSetBacklight(!lcdIsBacklightOn());
        }
        return;
    }
    if (ev.key == ir_nec::KEY_VOL_DOWN || ev.key == ir_nec::KEY_VOL_UP) {
        if (g_irVolThrottle.shouldTrigger(ev, true, 150UL)) {
            adjustVolumeByStep((ev.key == ir_nec::KEY_VOL_DOWN) ? -1 : +1);
        }
        return;
    }

    // 数字键 1..7 直接切页（P7 坦克大战进行中与 P8 俄罗斯方块下 KEY_8 归游戏使用；其他状态 KEY_8 切往 P8）
    if (!ev.isRepeat) {
        switch (ev.key) {
            case ir_nec::KEY_1: switchToPage(PAGE_AQUARIUM, now); return;
            case ir_nec::KEY_2: switchToPage(PAGE_SYSMON,   now); return;
            case ir_nec::KEY_3: switchToPage(PAGE_MEDIA,    now); return;
            case ir_nec::KEY_4: switchToPage(PAGE_CLOCK,    now); return;
            case ir_nec::KEY_5: switchToPage(PAGE_MARKETS,  now); return;
            case ir_nec::KEY_6: switchToPage(PAGE_ENV,      now); return;
            case ir_nec::KEY_7: switchToPage(PAGE_TANK,     now); return;
            case ir_nec::KEY_8:
                if (g_app.page != PAGE_TETRIS &&
                    !(g_app.page == PAGE_TANK && !g_app.debugMode && tankBattleHandlesNavKeys())) {
                    switchToPage(PAGE_TETRIS, now);
                    return;
                }
                break;
            default:
                break;
        }
    }

    // 页面 7（正常态为坦克大战）：游戏进行中接管方向键与开炮键；非进行中允许左右键翻页
    if (g_app.page == PAGE_TANK && !g_app.debugMode) {
        if ((ev.key == ir_nec::KEY_LEFT || ev.key == ir_nec::KEY_RIGHT) && !tankBattleHandlesNavKeys()) {
            if (!ev.isRepeat) {
                int8_t step = (ev.key == ir_nec::KEY_LEFT) ? -1 : +1;
                switchToPage(static_cast<UiPage>((static_cast<uint8_t>(g_app.page) + PAGE_COUNT + step) % PAGE_COUNT), now);
            }
            return;
        }
        tankBattleOnIr(ev, now);
        return;
    }

    // 页面 8（俄罗斯方块）：已开局时接管左右方向键；其余控制键（UP/DOWN/PLAY/BACK/8/0/DEL）由游戏处理
    if (g_app.page == PAGE_TETRIS) {
        if ((ev.key == ir_nec::KEY_LEFT || ev.key == ir_nec::KEY_RIGHT) && !tetrisHandlesNavKeys()) {
            if (!ev.isRepeat) {
                int8_t step = (ev.key == ir_nec::KEY_LEFT) ? -1 : +1;
                switchToPage(static_cast<UiPage>((static_cast<uint8_t>(g_app.page) + PAGE_COUNT + step) % PAGE_COUNT), now);
            }
            return;
        }
        tetrisOnIr(ev, now);
        return;
    }

    // 其余操作仅响应首帧，忽略长按连发
    if (ev.isRepeat) {
        return;
    }

    switch (ev.key) {
        case ir_nec::KEY_LEFT:
            switchToPage(static_cast<UiPage>((static_cast<uint8_t>(g_app.page) + PAGE_COUNT - 1U) % PAGE_COUNT), now);
            break;

        case ir_nec::KEY_RIGHT:
            switchToPage(static_cast<UiPage>((static_cast<uint8_t>(g_app.page) + 1U) % PAGE_COUNT), now);
            break;

        case ir_nec::KEY_PLAY:
            if (g_app.page == PAGE_AQUARIUM) {
                aquariumFeed();
            } else if (g_app.page == PAGE_CLOCK) {
                clockWeatherCycleSeason();
                g_app.uiDirtyStatic = true;
                g_app.weatherDirty  = true;
            } else if (g_app.page == PAGE_MARKETS) {
                marketsToggleRange();
                g_app.marketsDirty = true;
            } else if (g_app.page == PAGE_ENV) {
                envUiCycleTrendChannel();
                g_app.envDirty = true;
            } else if (g_app.page == PAGE_SYSMON) {
                sysmonResetPeaks();
                g_app.statsDirty = true;
            }
            break;

        case ir_nec::KEY_UP:
            if (g_app.page == PAGE_AQUARIUM) {
                aquariumFeedAt(90);
            } else if (g_app.page == PAGE_CLOCK) {
                clockWeatherCycleSeason();
                g_app.uiDirtyStatic = true;
                g_app.weatherDirty  = true;
            } else if (g_app.page == PAGE_MARKETS) {
                marketsToggleRange();
                g_app.marketsDirty = true;
            } else if (g_app.page == PAGE_ENV) {
                envUiCycleTrendChannel();
                g_app.envDirty = true;
            }
            break;

        case ir_nec::KEY_DOWN:
            if (g_app.page == PAGE_AQUARIUM) {
                aquariumFeedAt(230);
            } else if (g_app.page == PAGE_CLOCK) {
                clockWeatherCycleSeason();
                g_app.uiDirtyStatic = true;
                g_app.weatherDirty  = true;
            } else if (g_app.page == PAGE_MARKETS) {
                marketsToggleRange();
                g_app.marketsDirty = true;
            } else if (g_app.page == PAGE_ENV && g_app.debugMode) {
                envUiToggleDiagMode();
                g_app.envDirty = true;
            }
            break;

        case ir_nec::KEY_ALIENTEK:
        case ir_nec::KEY_0:
            if (g_app.page == PAGE_ENV && g_app.debugMode) {
                envUiToggleDiagMode();
                g_app.envDirty = true;
            } else if (g_app.page == PAGE_CLOCK) {
                clockWeatherCycleSeason();
                g_app.uiDirtyStatic = true;
                g_app.weatherDirty  = true;
            } else if (g_app.page == PAGE_AQUARIUM) {
                aquariumFeed();
            }
            break;

        case ir_nec::KEY_DELETE:
            if (g_app.page == PAGE_SYSMON) {
                sysmonResetPeaks();
                g_app.statsDirty = true;
            } else if (g_app.page == PAGE_TANK && g_app.debugMode) {
                irTestClear();
                irReceiverResetStats();
                g_app.irDirty = true;
            }
            break;

        default:
            break;
    }
}

// ===================== 4. 主入口 =====================
void setup() {
    pinMode(PIN_LED_RED, OUTPUT);
    pinMode(PIN_LED_GREEN, OUTPUT);
    digitalWrite(PIN_LED_RED, HIGH);   // 红灯常灭
    digitalWrite(PIN_LED_GREEN, HIGH); // 绿灯默认熄灭（每 60 秒闪 10ms）

    Serial.begin(115200);
    Serial1.begin(115200);

    (void)lcdInit();
    rtcClockInit();
    touchInit();
    sysmonInit();
    mediaUiInit();
    aquariumInit();
    clockWeatherInit();
    marketsInit();
    envUiInit();
    irTestInit();
    tankBattleInit();
    tetrisInit();
    g_scd40.init(millis());
    g_pms5003.init(g_scd40.core(), millis());
    irReceiverInit();

    pinMode(PIN_KEY0, INPUT_PULLUP);
    pinMode(PIN_KEY1, INPUT_PULLUP);
    pinMode(PIN_WKUP, INPUT_PULLDOWN);

    // 默认进入页面 1：赛博鱼缸
    g_app.page = PAGE_AQUARIUM;
    syncTopStatusIcons();
    aquariumDrawStatic(false);
    mcuBarDrawStatic(static_cast<uint8_t>(g_app.page), PAGE_COUNT);
    g_app.uiDirtyStatic = false;
    g_lastUserActivityMs = millis();
}

void loop() {
    static uint32_t lastKeyMs       = 0;
    static uint32_t lastAqFrameMs   = 0;
    // MCU 自身 CPU/RAM/Flash 统计窗口 (每 500ms 刷新一次底部条)
    static uint32_t mcuWinStartUs   = 0;
    static uint32_t mcuBusyUs       = 0;
    static McuStats mcuStats        = { 0, 0, 0 };
    // WK_UP 边沿触发 + 防抖状态机（按住不放绝不连发，松手后才允许下一次翻页）
    static bool     wkupStableHigh  = false;
    static bool     wkupLastRaw     = false;
    static uint32_t wkupChangeMs    = 0;
    // 页面 3 KEY0 喂食边沿触发 + 防抖状态机
    static bool     k0FeedStableLow = false;
    static bool     k0FeedLastRaw   = false;
    static uint32_t k0FeedChangeMs  = 0;
    // 全局 KEY1 边沿防抖 + 5 秒长按切换调试模式状态机
    static bool     k1StableLow     = false;
    static bool     k1LastRaw       = false;
    static uint32_t k1ChangeMs      = 0;
    static uint32_t k1PressStartMs  = 0;
    static bool     k1LongFired     = false;
    // 页面 6 KEY0 边沿触发 + 防抖状态机
    static bool     k0EnvStableLow  = false;
    static bool     k0EnvLastRaw    = false;
    static uint32_t k0EnvChangeMs   = 0;
    static uint32_t lastEnvUiTickMs = 0;
    // 调试模式 / 页面 7 KEY0 边沿触发 + 防抖状态机
    static bool     k0IrStableLow   = false;
    static bool     k0IrLastRaw     = false;
    static uint32_t k0IrChangeMs    = 0;
    static uint32_t lastIrUiTickMs  = 0;
    static bool     k0TankStableLow = false;
    static bool     k0TankLastRaw   = false;
    static uint32_t k0TankChangeMs  = 0;
    // 页面 8 KEY0 边沿触发 + 防抖状态机
    static bool     k0TetStableLow  = false;
    static bool     k0TetLastRaw    = false;
    static uint32_t k0TetChangeMs   = 0;

    uint32_t loopStartUs = micros();
    uint32_t now = millis();
    if (mcuWinStartUs == 0) {
        mcuWinStartUs = loopStartUs;
        mcuStats.ramPct   = mcuMeasureRamPct();
        mcuStats.flashPct = mcuMeasureFlashPct();
        mcuBarUpdate(mcuStats);
    }

    // 1. 双通道非阻塞解析二进制帧（含独立残帧超时淘汰；绘图前后双排空应对 603 B 切页突发）
    pollTransport(Serial, g_usbParser, ps_proto::PortId::PORT_USB, now);
    pollTransport(Serial1, g_uartParser, ps_proto::PortId::PORT_UART, now);

    // 1.5 本地环境传感器全页独立后台采集（不依赖 PC 与当前页面）
    //     仅在出现真实新采样时间戳 (sampleMs 变化) 时写入双层离线补传环，绝不因错误/UI刷新重复入环；
    //     当 SCD40 暂时无效时，仅 PM 有效也按 5 秒节流独立入环补传。
    static uint32_t s_lastCo2SampleMs    = 0;
    static uint32_t s_lastTrhSampleMs    = 0;
    static uint32_t s_lastPmSampleMs     = 0;
    static uint32_t s_lastBacklogIngestMs = 0;
    static bool     s_hasBacklogIngested = false;
    static uint32_t s_lastBacklogTickMs  = 0;
    if (g_scd40.poll(now)) {
        g_app.envDirty = true;
    }
    if (g_pms5003.poll(now)) {
        g_app.envDirty = true;
    }
    {
        const env_core::EnvSnapshot& es = g_scd40.core().snapshot();
        bool co2Ok = (es.co2.state == env_core::ENV_OK) && g_scd40.core().isCo2PublishReady(now);
        bool trhOk = (es.trH.state == env_core::ENV_OK) && g_scd40.core().isTrhPublishReady(now);
        bool pmOk  = (es.pm.state  == env_core::ENV_OK);

        bool co2Fresh = co2Ok && (es.co2.sampleMs != 0) && (es.co2.sampleMs != s_lastCo2SampleMs);
        bool trhFresh = trhOk && (es.trH.sampleMs != 0) && (es.trH.sampleMs != s_lastTrhSampleMs);
        bool pmFresh  = pmOk  && (es.pm.sampleMs  != 0) && (es.pm.sampleMs  != s_lastPmSampleMs);

        bool scdHealthy = co2Ok || trhOk;
        uint32_t pmFallbackGapMs = scdHealthy ? (env_core::DEFAULT_PERIOD_MS + 2000UL)
                                              : env_core::DEFAULT_PERIOD_MS;
        bool shouldIngest = (co2Fresh || trhFresh) ||
                            (pmFresh && (!s_hasBacklogIngested ||
                                         (uint32_t)(now - s_lastBacklogIngestMs) >= pmFallbackGapMs));
        if (shouldIngest) {
            if (co2Fresh) s_lastCo2SampleMs = es.co2.sampleMs;
            if (trhFresh) s_lastTrhSampleMs = es.trH.sampleMs;
            if (pmFresh)  s_lastPmSampleMs  = es.pm.sampleMs;
            s_lastBacklogIngestMs = now;
            s_hasBacklogIngested  = true;

            uint8_t st = 0;
            if (pmOk)  st |= ps_proto::ENV_STATUS_PM_VALID;
            if (co2Ok) st |= ps_proto::ENV_STATUS_CO2_VALID;
            if (trhOk) st |= ps_proto::ENV_STATUS_TRH_VALID;
            if (es.demoMode) st |= ps_proto::ENV_STATUS_DEMO;
            g_envBacklog.ingestMeasurement(
                rtcClockGetCounter(),
                rtcClockIsSynced(),
                st,
                pmOk  ? es.pm25Ug  : 0U,
                pmOk  ? es.pm10Ug  : 0U,
                co2Ok ? es.co2Ppm  : 0U,
                trhOk ? es.tempX10 : 0,
                trhOk ? es.humiX10 : 0U);
        } else if ((uint32_t)(now - s_lastBacklogTickMs) >= 1000UL) {
            s_lastBacklogTickMs = now;
            g_envBacklog.tickClock(rtcClockGetCounter(), rtcClockIsSynced());
        }
    }

    // 1.6 板载红外遥控非阻塞消费（TIM5_CH2 中断捕获，脱离 PC 独立可用）
    ir_nec::IrEvent irEv;
    while (irReceiverPop(irEv)) {
        handleIrEvent(irEv, now);
    }

    // 2. 在线超时检测（> 10s 无有效 PC 帧自动释放活动端口、重置解析器并通知所有远端页面）
    now = millis();
    if (g_session.checkTimeout(now)) {
        g_app.online = false;
        g_activePort = nullptr;
        g_envBacklog.invalidateSession();
        g_usbParser.reset();
        g_uartParser.reset();
        markRemotePagesDirty();
    }
    g_bridgeStatus.checkTimeout(now);
    syncTopStatusIcons();

    // 2.5a 每 5 秒按双门禁路由发送 0x83 CMD_ENV_TELEMETRY（脱离 PC 时桥存活即向 Serial1 发送，USB+桥同在线用同快照双发）
    static bool     s_envTxInitialized = false;
    static uint32_t s_lastEnvTxMs      = 0;
    const ps_bridge::EnvTelemetryRoute envRoute = ps_bridge::computeEnvTelemetryRoute(
        g_app.online, g_session.activePort(), g_bridgeStatus.bridgeAlive());
    if (envRoute.any()) {
        if (!s_envTxInitialized || (uint32_t)(now - s_lastEnvTxMs) >= 5000UL) {
            sendCurrentEnvTelemetryTo(envRoute.sendUsb, envRoute.sendUart);
            s_lastEnvTxMs      = now;
            s_envTxInitialized = true;
        }
    } else {
        s_envTxInitialized = false;
    }

    // 2.5b 0x88 CMD_MCU_STATUS 继续严格受 PC 在线会话门禁控制（不随桥存活离线发送）
    static bool     s_mcuStatInitialized = false;
    static uint32_t s_lastMcuStatMs      = 0;
    if (g_app.online && g_activePort != nullptr) {
        if (!s_mcuStatInitialized || (uint32_t)(now - s_lastMcuStatMs) >= 5000UL) {
            uint8_t rtcFlags = static_cast<uint8_t>(rtcClockSource()) |
                               (rtcClockIsSynced() ? 0x80u : 0x00u);
            ps_proto::sendMcuStatus(
                *g_activePort,
                g_txSeq,
                mcuStats.cpuPct,
                mcuStats.ramPct,
                mcuStats.flashPct,
                static_cast<uint8_t>(g_app.page),
                rtcFlags,
                g_envBacklog.hotCount(),
                g_envBacklog.coldCount(),
                now / 1000UL);
            s_lastMcuStatMs      = now;
            s_mcuStatInitialized = true;
        }
    } else {
        s_mcuStatInitialized = false;
    }

    // 3. 绿灯每 60 秒闪烁 10ms 代表程序运行（夜间降亮度）；红灯(DS0)平时常灭，收到红外时亮 25ms
    if (g_irRedLedActive && ((uint32_t)(now - g_irRedLedStartMs) < 25UL)) {
        digitalWrite(PIN_LED_RED, LOW);
    } else {
        g_irRedLedActive = false;
        digitalWrite(PIN_LED_RED, HIGH);
    }
    static bool     s_greenLedInit    = false;
    static bool     s_greenLedOn      = false;
    static uint32_t s_greenLedNextMs  = 0;
    static uint32_t s_greenLedOnStart = 0;
    if (!s_greenLedInit) {
        // 开机先闪 10ms 确认存活，此后每 60s 必闪一次 10ms（避免模数窄窗口被单帧耗时跳过）
        s_greenLedInit    = true;
        s_greenLedOn      = true;
        s_greenLedOnStart = now;
        s_greenLedNextMs  = now + 60000UL;
        digitalWrite(PIN_LED_GREEN, LOW);
    } else if (s_greenLedOn) {
        if ((uint32_t)(now - s_greenLedOnStart) >= 10UL) {
            s_greenLedOn = false;
            digitalWrite(PIN_LED_GREEN, HIGH);
        }
    } else if ((int32_t)(now - s_greenLedNextMs) >= 0) {
        s_greenLedOn      = true;
        s_greenLedOnStart = now;
        s_greenLedNextMs  = now + 60000UL;
        digitalWrite(PIN_LED_GREEN, LOW);
    }

    // 3.5 无操作 15 分钟自动进入睡眠模式（亮度降至 5%，仅支持触摸或 WK_UP 唤醒）
    if (!g_sleepActive && ((uint32_t)(now - g_lastUserActivityMs) >= SLEEP_IDLE_TIMEOUT_MS)) {
        enterSleepMode(now);
    }

    // 4. 按键与全局触摸交互
    //    - WK_UP : 30ms 防抖 + 上升沿单次触发（睡眠/息屏时仅唤醒，唤醒态向后翻页）
    //    - 触摸  : 全页统一轮询；睡眠/息屏时仅唤醒并吞掉本次点击，防止误触页面
    //    - KEY0/KEY1 : 睡眠模式下屏蔽（仅支持触摸或 WK_UP 唤醒）
    //    - RESET : 硬件强制重启
    bool wkupRaw = (digitalRead(PIN_WKUP) == HIGH);
    if (wkupRaw != wkupLastRaw) {
        wkupLastRaw = wkupRaw;
        wkupChangeMs = now;
    }
    if ((now - wkupChangeMs >= 30UL) && (wkupRaw != wkupStableHigh)) {
        wkupStableHigh = wkupRaw;
        if (wkupStableHigh) {
            if (g_sleepActive) {
                exitSleepMode(now);
            } else if (!lcdIsBacklightOn()) {
                lcdSetBacklight(true);
                touchReset(now);
                noteUserActivity(now);
            } else {
                noteUserActivity(now);
                // 仅在确认的按下上升沿触发一次翻页（正常模式与调试模式均支持翻页查看各页调试模块）
                switchToPage(static_cast<UiPage>((static_cast<uint8_t>(g_app.page) + 1) % PAGE_COUNT), now);
            }
        }
    }

    // 全局 KEY1 (PA15) 防抖 + 长按 5 秒进入/退出调试模式 + 短按释放事件
    bool k1ShortClick = false;
    if (g_sleepActive) {
        k1StableLow = false;
        k1LastRaw   = false;
        k1LongFired = false;
    } else {
        bool k1Raw = (digitalRead(PIN_KEY1) == LOW);
        if (k1Raw != k1LastRaw) {
            k1LastRaw  = k1Raw;
            k1ChangeMs = now;
        }
        if ((now - k1ChangeMs >= 30UL) && (k1Raw != k1StableLow)) {
            k1StableLow = k1Raw;
            if (k1StableLow) {
                k1PressStartMs = now;
                k1LongFired    = false;
                noteUserActivity(now);
            } else {
                if (!k1LongFired) {
                    k1ShortClick = true;
                    noteUserActivity(now);
                }
            }
        }
        if (k1StableLow && !k1LongFired && ((uint32_t)(now - k1PressStartMs) >= KEY1_DEBUG_HOLD_MS)) {
            k1LongFired = true;
            noteUserActivity(now);
            setDebugMode(!g_app.debugMode, now);
        }
    }

    int16_t tapX = 0, tapY = 0;
    bool hasTouch = touchPollClick(now, tapX, tapY);
    if (hasTouch) {
        if (g_sleepActive) {
            exitSleepMode(now);
            hasTouch = false;
        } else if (!lcdIsBacklightOn()) {
            lcdSetBacklight(true);
            touchReset(now);
            noteUserActivity(now);
            hasTouch = false;
        } else {
            noteUserActivity(now);
        }
    }

    if (g_sleepActive) {
        // 睡眠模式下屏蔽 KEY0/KEY1 与页面触摸事件，仅支持触摸或 WK_UP 唤醒
    } else if (g_app.page == PAGE_MEDIA && (now - lastKeyMs >= 160UL)) {
        if (digitalRead(PIN_KEY0) == LOW) {
            lastKeyMs = now;
            noteUserActivity(now);
            adjustVolumeByStep(-1);
        } else if (k1StableLow && !k1LongFired) {
            lastKeyMs = now;
            noteUserActivity(now);
            adjustVolumeByStep(+1);
        }
    } else if (g_app.page == PAGE_AQUARIUM) {
        // 页面 1：KEY0 边沿防抖触发喂食
        bool k0Low = (digitalRead(PIN_KEY0) == LOW);
        if (k0Low != k0FeedLastRaw) {
            k0FeedLastRaw = k0Low;
            k0FeedChangeMs = now;
        }
        if ((now - k0FeedChangeMs >= 30UL) && (k0Low != k0FeedStableLow)) {
            k0FeedStableLow = k0Low;
            if (k0FeedStableLow) {
                noteUserActivity(now);
                aquariumFeed();
            }
        }

        // 页面 1：触屏点击喂食（内置防误触、按压/抬手防抖、350ms 冷却与切页保护）
        if (hasTouch) {
            aquariumFeedAt(tapX);
        }
    } else if (g_app.page == PAGE_CLOCK) {
        // 页面 4：触屏点击切换四季主题配色
        if (hasTouch) {
            clockWeatherCycleSeason();
            g_app.uiDirtyStatic = true;
            g_app.weatherDirty = true;
        }
    } else if (g_app.page == PAGE_MARKETS) {
        // 页面 5：触屏点击切换日内(1D) / 年线(1Y)视图
        if (hasTouch) {
            marketsToggleRange();
            g_app.marketsDirty = true;
        }
    } else if (g_app.page == PAGE_ENV) {
        // 页面 6：KEY0 切换趋势通道 (TEMP&RH/CO2/PM)；调试模式下默认打开 P5 I2C 诊断视图（KEY1 短按可切换诊断/趋势）；触控点击三模块直切统计图
        bool k0Low = (digitalRead(PIN_KEY0) == LOW);
        if (k0Low != k0EnvLastRaw) {
            k0EnvLastRaw = k0Low;
            k0EnvChangeMs = now;
        }
        if ((now - k0EnvChangeMs >= 30UL) && (k0Low != k0EnvStableLow)) {
            k0EnvStableLow = k0Low;
            if (k0EnvStableLow) {
                noteUserActivity(now);
                if (g_app.debugMode && envUiIsDiagMode()) {
                    g_pms5003.setSleeping(!g_pms5003.isSleeping(), now);
                } else {
                    envUiCycleTrendChannel();
                }
                g_app.envDirty = true;
            }
        }

        if (k1ShortClick && g_app.debugMode) {
            envUiToggleDiagMode();
            g_app.envDirty = true;
        }

        if (hasTouch && tapX >= 0 && tapY >= 0 && envUiHandleTouch((uint16_t)tapX, (uint16_t)tapY)) {
            g_app.envDirty = true;
        }
    } else if (g_app.page == PAGE_TANK) {
        if (g_app.debugMode) {
            // 页面 7（调试模式 -> 红外调试模块）：KEY0 切 CAPTURE/LIVE，KEY1 短按清空统计
            bool k0Low = (digitalRead(PIN_KEY0) == LOW);
            if (k0Low != k0IrLastRaw) {
                k0IrLastRaw = k0Low;
                k0IrChangeMs = now;
            }
            if ((now - k0IrChangeMs >= 30UL) && (k0Low != k0IrStableLow)) {
                k0IrStableLow = k0Low;
                if (k0IrStableLow) {
                    noteUserActivity(now);
                    irTestToggleCaptureMode();
                    g_app.irDirty = true;
                }
            }
            if (k1ShortClick) {
                irTestClear();
                irReceiverResetStats();
                g_app.irDirty = true;
            }
        } else {
            // 页面 7（正常模式 -> 坦克大战）：KEY0 开始/暂停/继续，KEY1 短按重开，触屏点击控制
            bool k0Low = (digitalRead(PIN_KEY0) == LOW);
            if (k0Low != k0TankLastRaw) {
                k0TankLastRaw = k0Low;
                k0TankChangeMs = now;
            }
            if ((now - k0TankChangeMs >= 30UL) && (k0Low != k0TankStableLow)) {
                k0TankStableLow = k0Low;
                if (k0TankStableLow) {
                    noteUserActivity(now);
                    tankBattleOnBoardKey0(now);
                }
            }

            if (k1ShortClick) {
                tankBattleEnter(now);
                g_app.uiDirtyStatic = true;
                touchReset(now);
            }

            if (hasTouch) {
                tankBattleOnTouch(tapX, tapY, now);
            }
        }
    } else if (g_app.page == PAGE_TETRIS) {
        // 页面 8：KEY0 开始/暂停/继续，KEY1 短按重开，触屏点击控制
        bool k0Low = (digitalRead(PIN_KEY0) == LOW);
        if (k0Low != k0TetLastRaw) {
            k0TetLastRaw = k0Low;
            k0TetChangeMs = now;
        }
        if ((now - k0TetChangeMs >= 30UL) && (k0Low != k0TetStableLow)) {
            k0TetStableLow = k0Low;
            if (k0TetStableLow) {
                noteUserActivity(now);
                tetrisOnBoardKey0(now);
            }
        }

        if (k1ShortClick) {
            tetrisOnBoardKey1(now);
        }

        if (hasTouch) {
            tetrisOnTouch(tapX, tapY, now);
        }
    }

    // 5. 页面刷新（睡眠模式下仅维持必要低频刷新，暂停高频动画与游戏循环）
    bool didWork = false;
    if (g_app.page == PAGE_SYSMON) {
        if (g_app.uiDirtyStatic) {
            sysmonDrawStatic(g_app.online, g_app.themeIdx);
            mcuBarDrawStatic(static_cast<uint8_t>(g_app.page), PAGE_COUNT, g_app.debugMode);
            mcuBarUpdate(mcuStats);
            g_app.uiDirtyStatic = false;
            g_app.statsDirty = true;
            didWork = true;
        }
        if (g_app.statsDirty && (!g_sleepActive || ((uint32_t)(now - g_lastSleepDrawMs) >= 5000UL))) {
            sysmonUpdate(g_app.stats, g_app.online, g_app.themeIdx);
            g_app.statsDirty = false;
            if (g_sleepActive) g_lastSleepDrawMs = now;
            didWork = true;
        }
    } else if (g_app.page == PAGE_MEDIA) {
        if (g_app.uiDirtyStatic) {
            mediaUiDrawStatic(g_app.online);
            mcuBarDrawStatic(static_cast<uint8_t>(g_app.page), PAGE_COUNT, g_app.debugMode);
            mcuBarUpdate(mcuStats);
            g_app.uiDirtyStatic = false;
            g_app.mediaDirty = true;
            didWork = true;
        }
        if (g_app.mediaDirty && (!g_sleepActive || ((uint32_t)(now - g_lastSleepDrawMs) >= 5000UL))) {
            mediaUiUpdate(g_app.media, g_app.online);
            g_app.mediaDirty = false;
            if (g_sleepActive) g_lastSleepDrawMs = now;
            didWork = true;
        }
    } else if (g_app.page == PAGE_AQUARIUM) {
        if (g_app.uiDirtyStatic) {
            aquariumDrawStatic(g_app.online);
            mcuBarDrawStatic(static_cast<uint8_t>(g_app.page), PAGE_COUNT, g_app.debugMode);
            mcuBarUpdate(mcuStats);
            g_app.uiDirtyStatic = false;
            lastAqFrameMs = 0;
            didWork = true;
        }
        if (g_sleepActive) {
            // 睡眠模式暂停 25 FPS 游动动画，仅在分钟变化时更新一次顶部时钟与画面
            uint8_t showH, showM, showS;
            getDisplayClock(showH, showM, showS);
            if (showM != g_sleepLastMinute) {
                g_sleepLastMinute = showM;
                lastAqFrameMs = now;
                aquariumTick(now, g_app.online, showH, showM, showS);
                didWork = true;
            }
        } else if (now - lastAqFrameMs >= 40UL) { // 25 FPS 丝滑游动动画
            lastAqFrameMs = now;
            uint8_t showH, showM, showS;
            getDisplayClock(showH, showM, showS);
            aquariumTick(now, g_app.online, showH, showM, showS);
            didWork = true;
        }
    } else if (g_app.page == PAGE_CLOCK) {
        static uint32_t lastClockAnimMs = 0;
        if (g_app.uiDirtyStatic) {
            clockWeatherDrawStatic(g_app.online);
            mcuBarDrawStatic(static_cast<uint8_t>(g_app.page), PAGE_COUNT, g_app.debugMode);
            mcuBarUpdate(mcuStats);
            g_app.uiDirtyStatic = false;
            g_app.weatherDirty = true;
            lastClockAnimMs = 0;
            didWork = true;
        }
        uint32_t clockIntervalMs = g_sleepActive ? 1000UL : 250UL;
        if (g_app.weatherDirty || (now - lastClockAnimMs >= clockIntervalMs)) {
            lastClockAnimMs = now;
            RtcDateTime rt = {};
            uint8_t showH, showM, showS;
            getDisplayClock(showH, showM, showS, &rt);
            clockWeatherUpdate(g_app.weather, g_app.online, showH, showM, showS, now,
                               rt.valid, rt.year, rt.month, rt.day, rt.weekday);
            g_app.weatherDirty = false;
            didWork = true;
        }
    } else if (g_app.page == PAGE_MARKETS) {
        if (g_app.uiDirtyStatic) {
            marketsDrawStatic(g_app.online);
            mcuBarDrawStatic(static_cast<uint8_t>(g_app.page), PAGE_COUNT, g_app.debugMode);
            mcuBarUpdate(mcuStats);
            g_app.uiDirtyStatic = false;
            g_app.marketsDirty = true;
            didWork = true;
        }
        if (g_app.marketsDirty) {
            uint8_t showH, showM, showS;
            getDisplayClock(showH, showM, showS);
            marketsUpdate(g_app.markets, g_app.markets1y, g_app.online, showH, showM, showS);
            g_app.marketsDirty = false;
            didWork = true;
        }
    } else if (g_app.page == PAGE_ENV) {
        if (g_app.uiDirtyStatic) {
            envUiDrawStatic(g_app.online);
            mcuBarDrawStatic(static_cast<uint8_t>(g_app.page), PAGE_COUNT, g_app.debugMode);
            mcuBarUpdate(mcuStats);
            g_app.uiDirtyStatic = false;
            g_app.envDirty = true;
            lastEnvUiTickMs = 0;
            didWork = true;
        }
        uint32_t envIntervalMs = g_sleepActive ? 10000UL : 1000UL;
        if (g_app.envDirty || (now - lastEnvUiTickMs >= envIntervalMs)) {
            lastEnvUiTickMs = now;
            uint8_t showH, showM, showS;
            getDisplayClock(showH, showM, showS);
            envUiUpdate(g_scd40.core(), g_app.online, showH, showM, showS, now);
            g_app.envDirty = false;
            didWork = true;
        }
    } else if (g_app.page == PAGE_TANK) {
        if (g_app.debugMode) {
            if (g_app.uiDirtyStatic) {
                irTestDrawStatic(g_app.online);
                mcuBarDrawStatic(static_cast<uint8_t>(g_app.page), PAGE_COUNT, g_app.debugMode);
                mcuBarUpdate(mcuStats);
                g_app.uiDirtyStatic = false;
                g_app.irDirty = true;
                lastIrUiTickMs = 0;
                didWork = true;
            }
            if (!g_sleepActive && (g_app.irDirty || (now - lastIrUiTickMs >= 80UL))) {
                lastIrUiTickMs = now;
                irTestUpdate(irReceiverStats(), irReceiverPinLevel(), g_app.online, now);
                g_app.irDirty = false;
                didWork = true;
            }
        } else {
            if (g_app.uiDirtyStatic) {
                tankBattleDrawStatic();
                mcuBarDrawStatic(static_cast<uint8_t>(g_app.page), PAGE_COUNT, g_app.debugMode);
                mcuBarUpdate(mcuStats);
                g_app.uiDirtyStatic = false;
                didWork = true;
            }
            if (!g_sleepActive && tankBattleTick(now)) {
                didWork = true;
            }
        }
    } else if (g_app.page == PAGE_TETRIS) {
        if (g_app.uiDirtyStatic) {
            tetrisDrawStatic();
            mcuBarDrawStatic(static_cast<uint8_t>(g_app.page), PAGE_COUNT, g_app.debugMode);
            mcuBarUpdate(mcuStats);
            g_app.uiDirtyStatic = false;
            didWork = true;
        }
        if (!g_sleepActive && tetrisTick(now)) {
            didWork = true;
        }
    }

    // 5.5 绘图后立即再次排空串口接收环，降低 603 B 切页突发在重绘期间的溢出风险
    if (didWork) {
        uint32_t postDrawMs = millis();
        pollTransport(Serial, g_usbParser, ps_proto::PortId::PORT_USB, postDrawMs);
        pollTransport(Serial1, g_uartParser, ps_proto::PortId::PORT_UART, postDrawMs);
        syncTopStatusIcons();
    }
    if (g_app.page <= PAGE_ENV && !g_app.uiDirtyStatic) {
        statusIconsDraw(false);
    }

    // 6. 统计单片机自身 CPU 活跃耗时，并每 500ms（睡眠态每 5s）刷新底部 MCU 监控图形条
    static uint32_t lastMcuBarDrawMs = 0;
    uint32_t loopEndUs = micros();
    if (didWork) {
        mcuBusyUs += (loopEndUs - loopStartUs);
    }
    uint32_t winElapsedUs = loopEndUs - mcuWinStartUs;
    if (winElapsedUs >= 500000UL) {
        uint32_t cpu = (mcuBusyUs * 100UL) / winElapsedUs;
        if (cpu > 100UL) cpu = 100UL;
        mcuStats.cpuPct   = (uint8_t)cpu;
        mcuStats.ramPct   = mcuMeasureRamPct();
        mcuStats.flashPct = mcuMeasureFlashPct();
        if (!g_sleepActive || ((uint32_t)(now - lastMcuBarDrawMs) >= 5000UL)) {
            mcuBarUpdate(mcuStats);
            lastMcuBarDrawMs = now;
        }
        mcuBusyUs = 0;
        mcuWinStartUs = micros();
    }
}
