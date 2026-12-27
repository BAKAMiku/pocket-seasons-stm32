/**
 * 正点原子 MiniSTM32 (320x240 ILI9341) — Windows PC 系统监控仪表盘 UI
 *
 * 布局设计（暗色赛博卡片风，1Hz 无闪烁局部刷新）：
 *   [0..24]    顶部状态栏：WIN PC MONITOR | 本地时间 HH:MM:SS | LIVE/WAIT 状态指示
 *   [28..119]  上排双卡片（h=92）：
 *              - 左卡 (x=8..155)  : CPU 超大百分比 + 告警进度条 + 44点实时历史趋势图
 *              - 右卡 (x=164..311): NETWORK DN/UP 彩色徽章 + 大字速率 + 双通道对数条 + 峰值
 *   [124..219] 下排通栏卡片 (x=8..311, h=96)：
 *              - 左栏 (x=16..108) : MEMORY 超大百分比 + 总占用进度条 + USED / FREE 明细
 *              - 右栏 (x=120..304): TOP 5 APPS 彩色排名徽章 + 进程名 + 相对占用条 + RSS 内存
 *   [224..239] 底部共享 STM32 MCU 资源监控条
 */

#include "ui_sysmon.h"
#include "lcd_driver.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

// ===================== 调色板 (RGB565) =====================
constexpr uint16_t COL_BG        = 0x0863; // 深午夜蓝黑 #080C18
constexpr uint16_t COL_HEADER    = 0x10C5; // 顶栏深灰蓝
constexpr uint16_t COL_CARD      = 0x10E6; // 卡片填充色
constexpr uint16_t COL_BORDER    = 0x29A9; // 卡片描边色
constexpr uint16_t COL_TRACK     = 0x1927; // 进度条/图表底槽
constexpr uint16_t COL_MUTED     = 0x8C71; // 次级标签灰
constexpr uint16_t COL_SOFT      = 0xCE79; // 柔和浅白
constexpr uint16_t COL_MINT      = 0x07EC; // 内存翡翠绿
constexpr uint16_t COL_SKY       = 0x3DFF; // 下载天蓝
constexpr uint16_t COL_SKY_BG    = 0x0212; // DN 徽章深蓝底
constexpr uint16_t COL_AMBER     = 0xFD20; // 上传/告警橙
constexpr uint16_t COL_AMBER_BG  = 0x4100; // UP 徽章深橙底
constexpr uint16_t COL_DANGER    = 0xF800; // 高负载红
constexpr uint16_t COL_VIOLET    = 0xA3BF; // 柔和紫蓝（第4名）
constexpr uint16_t COL_SLATE     = 0x5B2E; // 石板蓝（第5名）

static const uint16_t CPU_THEMES[4] = {
    COLOR_CYAN,   // 0: 赛博青
    COLOR_ORANGE, // 1: 复古橙
    COL_MINT,     // 2: 极客绿
    COLOR_YELLOW  // 3: 琥珀金
};

static const uint16_t RANK_COLORS[RAM_TOP_MAX] = {
    COL_AMBER,  // #1 琥珀金
    COL_SKY,    // #2 霓虹蓝
    COL_MINT,   // #3 翡翠绿
    COL_VIOLET, // #4 紫罗兰
    COL_SLATE   // #5 石板灰蓝
};

constexpr uint8_t  HIST_LEN = 44;             // 44 根 3px 步进趋势柱 = 132px（5s/根，覆盖 220s）
constexpr uint32_t CPU_HIST_INTERVAL_MS = 5000UL;
static uint8_t  s_cpuHist[HIST_LEN] = {0};
static uint8_t  s_histHead = 0;
static uint32_t s_histWinStartMs = 0;
static uint32_t s_histSum = 0;
static uint16_t s_histCount = 0;
static uint32_t s_peakRxBps = 0;
static uint32_t s_peakTxBps = 0;
static bool     s_lastOnline = false;

static uint16_t loadColor(uint8_t pct, uint16_t normalCol) {
    if (pct >= 90) return COL_DANGER;
    if (pct >= 72) return COL_AMBER;
    return normalCol;
}

static void drawProgressBar(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint8_t pct, uint16_t fillCol) {
    if (pct > 100) pct = 100;
    uint16_t fw = (uint16_t)(((uint32_t)w * pct) / 100);
    if (fw > 0) {
        lcdFillRect(x, y, fw, h, fillCol);
    }
    if (fw < w) {
        lcdFillRect(x + fw, y, w - fw, h, COL_TRACK);
    }
}

// 将字节/秒格式化为定宽 7 字符紧凑字符串（如 "12.4M/s", " 482K/s", " 0.0K/s"）
static void formatSpeed(uint32_t bps, char* out, size_t outLen) {
    if (bps >= 1024UL * 1024UL * 100UL) {
        uint32_t mb = bps / (1024UL * 1024UL);
        snprintf(out, outLen, "%4luM/s", (unsigned long)mb);
    } else if (bps >= 1024UL * 1024UL) {
        uint32_t tenthMb = (bps * 10UL) / (1024UL * 1024UL);
        snprintf(out, outLen, "%2lu.%1luM/s", (unsigned long)(tenthMb / 10), (unsigned long)(tenthMb % 10));
    } else if (bps >= 1024UL * 100UL) {
        uint32_t kb = bps / 1024UL;
        snprintf(out, outLen, "%4luK/s", (unsigned long)kb);
    } else {
        uint32_t tenthKb = (bps * 10UL) / 1024UL;
        snprintf(out, outLen, "%2lu.%1luK/s", (unsigned long)(tenthKb / 10), (unsigned long)(tenthKb % 10));
    }
}

// 格式化单进程 RSS 内存为定宽 7 字符（如 " 3.2 GB", " 842 MB", "  96 MB"）
static void formatAppMem(uint32_t mb, char* out, size_t outLen) {
    if (mb >= 1024UL) {
        uint32_t tenthGb = (mb * 10UL) / 1024UL;
        snprintf(out, outLen, "%2lu.%1lu GB", (unsigned long)(tenthGb / 10), (unsigned long)(tenthGb % 10));
    } else {
        snprintf(out, outLen, "%4lu MB", (unsigned long)mb);
    }
}

// 对数映射网络速率至 0..100（覆盖 1 KB/s ~ 100 MB/s）
static uint8_t speedToBarPct(uint32_t bps) {
    if (bps < 512) return 0;
    float logv = log10f((float)bps); // 512 -> 2.71, 100MB -> 8.0
    float norm = (logv - 2.7f) / (8.0f - 2.7f);
    if (norm < 0.0f) norm = 0.0f;
    if (norm > 1.0f) norm = 1.0f;
    return (uint8_t)(norm * 100.0f);
}

static void drawStatusBadge(bool online) {
    if (online) {
        lcdFillRect(248, 5, 64, 14, 0x0320); // 深绿底
        lcdDrawRect(248, 5, 64, 14, COLOR_GREEN);
        lcdDrawText(256, 8, "* LIVE", COLOR_GREEN, 0x0320, 1, 7);
    } else {
        lcdFillRect(248, 5, 64, 14, 0x4100); // 深琥珀底
        lcdDrawRect(248, 5, 64, 14, COL_AMBER);
        lcdDrawText(256, 8, "* WAIT", COL_AMBER, 0x4100, 1, 7);
    }
    s_lastOnline = online;
}

void sysmonInit() {
    memset(s_cpuHist, 0, sizeof(s_cpuHist));
    s_histHead = 0;
    s_histWinStartMs = 0;
    s_histSum = 0;
    s_histCount = 0;
    s_peakRxBps = 0;
    s_peakTxBps = 0;
    s_lastOnline = false;
}

void sysmonRecordCpuSample(uint8_t cpuPct, uint32_t nowMs) {
    if (cpuPct > 100) cpuPct = 100;

    // 首次收到数据时立即落盘第 1 根柱子，并开启 5 秒均值窗口
    if (s_histWinStartMs == 0) {
        s_cpuHist[s_histHead] = cpuPct;
        s_histHead = (uint8_t)((s_histHead + 1) % HIST_LEN);
        s_histWinStartMs = (nowMs == 0) ? 1UL : nowMs;
        s_histSum = 0;
        s_histCount = 0;
        return;
    }

    s_histSum += cpuPct;
    s_histCount++;

    if ((int32_t)(nowMs - s_histWinStartMs) >= (int32_t)CPU_HIST_INTERVAL_MS) {
        uint8_t avgPct = (s_histCount > 0) ? (uint8_t)(s_histSum / s_histCount) : cpuPct;
        s_cpuHist[s_histHead] = avgPct;
        s_histHead = (uint8_t)((s_histHead + 1) % HIST_LEN);
        s_histWinStartMs = (nowMs == 0) ? 1UL : nowMs;
        s_histSum = 0;
        s_histCount = 0;
    }
}

void sysmonResetPeaks() {
    s_peakRxBps = 0;
    s_peakTxBps = 0;
}

void sysmonDrawStatic(bool online, uint8_t themeIdx) {
    uint16_t cpuAccent = CPU_THEMES[themeIdx % 4];

    // 1. 全屏底色 + 顶栏 (y=0..24)
    lcdFillRect(0, 0, LCD_W, LCD_H, COL_BG);
    lcdFillRect(0, 0, LCD_W, 24, COL_HEADER);
    lcdDrawHLine(0, 24, LCD_W, cpuAccent);
    lcdDrawText(8, 8, "WIN PC MONITOR", COLOR_WHITE, COL_HEADER, 1, 14);
    lcdDrawText(152, 8, "--:--:--", COL_MUTED, COL_HEADER, 1, 8);
    drawStatusBadge(online);

    // 2. 左上卡片：CPU (x=8, y=28, w=148, h=92)
    lcdFillRect(8, 28, 148, 92, COL_CARD);
    lcdDrawRect(8, 28, 148, 92, COL_BORDER);
    lcdFillRect(8, 28, 3, 16, cpuAccent);
    lcdDrawText(16, 33, "CPU", cpuAccent, COL_CARD, 1, 4);
    lcdDrawText(94, 33, " -.--GHz", COL_MUTED, COL_CARD, 1, 8);
    lcdDrawText(16, 46, " --%", COLOR_WHITE, COL_CARD, 3, 4);
    lcdFillRect(16, 71, 132, 7, COL_TRACK);
    // 趋势图外框 (x=16, y=83, w=132, h=30)
    lcdFillRect(16, 83, 132, 30, COL_TRACK);
    lcdDrawRect(15, 82, 134, 32, COL_BORDER);

    // 3. 右上卡片：NETWORK (x=164, y=28, w=148, h=92) — 与原 MEMORY 对换
    lcdFillRect(164, 28, 148, 92, COL_CARD);
    lcdDrawRect(164, 28, 148, 92, COL_BORDER);
    lcdFillRect(164, 28, 3, 16, COL_SKY);
    lcdDrawText(172, 33, "NETWORK", COL_SKY, COL_CARD, 1, 8);
    lcdDrawText(282, 33, "1Hz", COL_MUTED, COL_CARD, 1, 4);

    // DN 徽章 + 速率 + RX 条
    lcdFillRect(172, 47, 18, 11, COL_SKY_BG);
    lcdDrawRect(172, 47, 18, 11, COL_SKY);
    lcdDrawText(175, 49, "DN", COL_SKY, COL_SKY_BG, 1, 2);
    lcdDrawText(220, 46, " 0.0K/s", COLOR_WHITE, COL_CARD, 2, 7);
    lcdFillRect(172, 64, 132, 6, COL_TRACK);

    // UP 徽章 + 速率 + TX 条
    lcdFillRect(172, 77, 18, 11, COL_AMBER_BG);
    lcdDrawRect(172, 77, 18, 11, COL_AMBER);
    lcdDrawText(175, 79, "UP", COL_AMBER, COL_AMBER_BG, 1, 2);
    lcdDrawText(220, 76, " 0.0K/s", COLOR_WHITE, COL_CARD, 2, 7);
    lcdFillRect(172, 94, 132, 6, COL_TRACK);

    // 峰值行
    lcdDrawText(172, 105, "PK DN: 0.0K/s", COL_MUTED, COL_CARD, 1, 22);

    // 4. 下方通栏卡片：MEMORY + TOP 5 APPS (x=8, y=124, w=304, h=96)
    lcdFillRect(8, 124, 304, 96, COL_CARD);
    lcdDrawRect(8, 124, 304, 96, COL_BORDER);
    lcdFillRect(8, 124, 3, 18, COL_MINT);

    // 左栏：总内存仪表 (x=16..108)
    lcdDrawText(16, 130, "MEMORY", COL_MINT, COL_CARD, 1, 7);
    lcdDrawText(86, 130, "RAM", COL_MUTED, COL_CARD, 1, 3);
    lcdDrawText(16, 144, " --%", COLOR_WHITE, COL_CARD, 3, 4);
    lcdFillRect(16, 170, 90, 8, COL_TRACK);
    lcdDrawText(16, 185, "USED --.-G", COLOR_WHITE, COL_CARD, 1, 15);
    lcdDrawText(16, 199, "FREE --.-G", COL_MUTED, COL_CARD, 1, 15);

    // 中间竖分隔线
    lcdDrawVLine(113, 130, 84, COL_BORDER);

    // 右栏：TOP 5 内存占用排行 (x=120..304)
    lcdDrawText(120, 130, "TOP 5 APPS", COL_MINT, COL_CARD, 1, 12);
    lcdDrawText(283, 130, "RSS", COL_MUTED, COL_CARD, 1, 3);
    lcdDrawHLine(120, 140, 184, COL_TRACK);

    // 预先绘制 5 行的排名徽章与空白槽，避免刷新抖动
    for (uint8_t i = 0; i < RAM_TOP_MAX; i++) {
        uint16_t rowY = 144 + i * 14;
        uint16_t rCol = RANK_COLORS[i];
        lcdFillRect(120, rowY + 1, 9, 10, rCol);
        char numChar = (char)('1' + i);
        uint16_t numFg = (i < 3) ? COL_BG : COLOR_WHITE;
        lcdDrawChar(122, rowY + 3, numChar, numFg, rCol, 1);
        lcdDrawText(132, rowY + 2, "-", COL_MUTED, COL_CARD, 1, 12);
        lcdFillRect(206, rowY + 3, 50, 6, COL_TRACK);
        lcdDrawText(259, rowY + 2, "   --  ", COL_MUTED, COL_CARD, 1, 7);
    }

    // 底部共享 MCU 监控条由 main.cpp 统一绘制 (y=224..239)
}

void sysmonUpdate(const SysStats& s, bool online, uint8_t themeIdx) {
    uint16_t cpuAccent = CPU_THEMES[themeIdx % 4];
    char buf[32];

    // 1. 顶栏时间与在线状态
    if (online != s_lastOnline) {
        drawStatusBadge(online);
    }
    snprintf(buf, sizeof(buf), "%02u:%02u:%02u", (unsigned)s.hour, (unsigned)s.minute, (unsigned)s.second);
    lcdDrawText(152, 8, buf, online ? COLOR_CYAN : COL_MUTED, COL_HEADER, 1, 8);

    // 2. 左上 CPU 卡片更新
    uint8_t cpuPct = (s.cpuPct > 100) ? 100 : s.cpuPct;
    uint16_t cpuCol = loadColor(cpuPct, cpuAccent);

    if (s.cpuMhz > 0) {
        uint16_t ghzInt = s.cpuMhz / 1000;
        uint16_t ghzDec = (s.cpuMhz % 1000) / 10;
        snprintf(buf, sizeof(buf), "%2u.%02uGHz", (unsigned)ghzInt, (unsigned)ghzDec);
    } else {
        snprintf(buf, sizeof(buf), " -.--GHz");
    }
    lcdDrawText(94, 33, buf, COL_MUTED, COL_CARD, 1, 8);

    snprintf(buf, sizeof(buf), "%3u%%", (unsigned)cpuPct);
    lcdDrawText(16, 46, buf, cpuCol, COL_CARD, 3, 4);
    drawProgressBar(16, 71, 132, 7, cpuPct, cpuCol);

    // 44 点 CPU 历史柱状趋势图 (x=16..147, y=83..112, h=30)，每 5 秒后台记录一根
    for (uint8_t i = 0; i < HIST_LEN; i++) {
        uint8_t idx = (uint8_t)((s_histHead + i) % HIST_LEN);
        uint8_t val = s_cpuHist[idx];
        uint16_t bh = (uint16_t)((val * 28) / 100);
        if (val > 0 && bh == 0) bh = 1;
        uint16_t bx = 16 + i * 3;
        if (bh < 28) {
            lcdFillRect(bx, 83, 2, 28 - bh, COL_TRACK);
        }
        if (bh > 0) {
            lcdFillRect(bx, 111 - bh, 2, bh, loadColor(val, cpuAccent));
        }
    }

    // 3. 右上 NETWORK 卡片更新
    if (s.netRxBps > s_peakRxBps) s_peakRxBps = s.netRxBps;
    if (s.netTxBps > s_peakTxBps) s_peakTxBps = s.netTxBps;

    char rxStr[12], txStr[12], peakStr[12];
    formatSpeed(s.netRxBps, rxStr, sizeof(rxStr));
    formatSpeed(s.netTxBps, txStr, sizeof(txStr));
    formatSpeed(s_peakRxBps, peakStr, sizeof(peakStr));

    lcdDrawText(220, 46, rxStr, COLOR_WHITE, COL_CARD, 2, 7);
    drawProgressBar(172, 64, 132, 6, speedToBarPct(s.netRxBps), COL_SKY);

    lcdDrawText(220, 76, txStr, COLOR_WHITE, COL_CARD, 2, 7);
    drawProgressBar(172, 94, 132, 6, speedToBarPct(s.netTxBps), COL_AMBER);

    snprintf(buf, sizeof(buf), "PK DN:%s", peakStr);
    lcdDrawText(172, 105, buf, COL_MUTED, COL_CARD, 1, 22);

    // 4. 下方通栏 MEMORY 卡片左栏更新
    uint8_t ramPct = (s.ramPct > 100) ? 100 : s.ramPct;
    uint16_t ramCol = loadColor(ramPct, COL_MINT);
    snprintf(buf, sizeof(buf), "%3u%%", (unsigned)ramPct);
    lcdDrawText(16, 144, buf, ramCol, COL_CARD, 3, 4);
    drawProgressBar(16, 170, 90, 8, ramPct, ramCol);

    uint32_t usedTenthGb = (s.ramUsedMb * 10UL) / 1024UL;
    uint32_t freeMb      = (s.ramTotalMb > s.ramUsedMb) ? (s.ramTotalMb - s.ramUsedMb) : 0;
    uint32_t freeTenthGb = (freeMb * 10UL) / 1024UL;

    snprintf(buf, sizeof(buf), "USED%3lu.%1luG", (unsigned long)(usedTenthGb / 10), (unsigned long)(usedTenthGb % 10));
    lcdDrawText(16, 185, buf, COLOR_WHITE, COL_CARD, 1, 15);
    snprintf(buf, sizeof(buf), "FREE%3lu.%1luG", (unsigned long)(freeTenthGb / 10), (unsigned long)(freeTenthGb % 10));
    lcdDrawText(16, 199, buf, COL_MUTED, COL_CARD, 1, 15);

    // 5. 下方通栏 MEMORY 卡片右栏：TOP 5 APPS 更新
    uint32_t maxAppMb = (s.topAppCount > 0 && s.topApps[0].memMb > 0) ? s.topApps[0].memMb : 1;
    for (uint8_t i = 0; i < RAM_TOP_MAX; i++) {
        uint16_t rowY = 144 + i * 14;
        uint16_t rCol = RANK_COLORS[i];

        if (i < s.topAppCount && s.topApps[i].name[0] != '\0') {
            uint16_t nameCol = (i == 0) ? COLOR_WHITE : COL_SOFT;
            lcdDrawText(132, rowY + 2, s.topApps[i].name, nameCol, COL_CARD, 1, 12);

            uint8_t barPct = (uint8_t)((s.topApps[i].memMb * 100UL) / maxAppMb);
            if (barPct < 8) barPct = 8;
            if (barPct > 100) barPct = 100;
            drawProgressBar(206, rowY + 3, 50, 6, barPct, rCol);

            char memStr[12];
            formatAppMem(s.topApps[i].memMb, memStr, sizeof(memStr));
            lcdDrawText(259, rowY + 2, memStr, (i == 0) ? COL_AMBER : COL_MUTED, COL_CARD, 1, 7);
        } else {
            lcdDrawText(132, rowY + 2, "-", COL_MUTED, COL_CARD, 1, 12);
            drawProgressBar(206, rowY + 3, 50, 6, 0, rCol);
            lcdDrawText(259, rowY + 2, "   --  ", COL_MUTED, COL_CARD, 1, 7);
        }
    }
}
