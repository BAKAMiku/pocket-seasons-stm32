#include "ui_status_icons.h"
#include "lcd_driver.h"

namespace {

// MiniSTM32_StatusIcons_v2.9.6_r1 逐像素规范
// 清除与合成区域: rect_xywh = [264, 6, 51, 11] (x=264..314, y=6..16)
constexpr uint16_t AREA_X = 264;
constexpr uint16_t AREA_Y = 6;
constexpr uint16_t AREA_W = 51;
constexpr uint16_t AREA_H = 11;

constexpr uint16_t COL_BG    = 0x10C5; // '.' 顶栏原底色
constexpr uint16_t COL_INK   = 0xB63B; // '#' 主笔画、断开叉、电量填充
constexpr uint16_t COL_EDGE  = 0x636E; // '+' 固定过渡像素
constexpr uint16_t COL_MUTED = 0x8494; // '-' 预留电池短横

// 图标相对 AREA (264, 6) 的局部起点与尺寸
constexpr uint8_t APP_DX  = 1;  // x = 265..277 (13x10)
constexpr uint8_t APP_DY  = 1;  // y = 7..16
constexpr uint8_t APP_W   = 13;
constexpr uint8_t APP_H   = 10;

constexpr uint8_t BAT_DX  = 19; // x = 283..295 (13x8)
constexpr uint8_t BAT_DY  = 2;  // y = 8..15
constexpr uint8_t BAT_W   = 13;
constexpr uint8_t BAT_H   = 8;

constexpr uint8_t WIFI_DX = 37; // x = 301..313 (13x10)
constexpr uint8_t WIFI_DY = 1;  // y = 7..16
constexpr uint8_t WIFI_W  = 13;
constexpr uint8_t WIFI_H  = 10;

// 只读点阵（存于 Flash .rodata，零 SRAM 占用，与 MiniSTM32_StatusIcons_v2.9.6_r1.json 逐像素一致）
static const char APP_ON[APP_H][APP_W + 1] = {
    ".+#########+.",
    "+#.........#+",
    "#...........#",
    "#...........#",
    "#...........#",
    "#...........#",
    "+#.........#+",
    ".+#########+.",
    ".....+#+.....",
    "....#####....",
};

static const char APP_OFF[APP_H][APP_W + 1] = {
    ".+#########+.",
    "+#.........#+",
    "#....#.#....#",
    "#.....#.....#",
    "#....#.#....#",
    "#...........#",
    "+#.........#+",
    ".+#########+.",
    ".....+#+.....",
    "....#####....",
};

static const char BAT_RESERVED[BAT_H][BAT_W + 1] = {
    "+#########+..",
    "#.........#..",
    "#.........#.+",
    "#...---...#.#",
    "#.........#.#",
    "#.........#.+",
    "#.........#..",
    "+#########+..",
};

static const char BAT_SHELL[BAT_H][BAT_W + 1] = {
    "+#########+..",
    "#.........#..",
    "#.........#.+",
    "#.........#.#",
    "#.........#.#",
    "#.........#.+",
    "#.........#..",
    "+#########+..",
};

static const char WIFI_ON[WIFI_H][WIFI_W + 1] = {
    "...+#####+...",
    ".+##+...+##+.",
    "##.........##",
    "+...+###+...+",
    "..+##...##+..",
    "..#.......#..",
    ".....###.....",
    "....#+.+#....",
    ".............",
    ".....+#+.....",
};

static const char WIFI_OFF[WIFI_H][WIFI_W + 1] = {
    "...+#####+...",
    ".+##+...+##+.",
    "##.........##",
    "+...+###+...+",
    "..+##...##+..",
    "..#.......#..",
    ".....###.....",
    "....#+.+#.#.#",
    "...........#.",
    ".....+#+..#.#",
};

static TopStatusState s_target = { false, false, STATUS_BATTERY_RESERVED, false };
static TopStatusState s_drawn  = { false, false, STATUS_BATTERY_RESERVED, false };
static bool           s_valid  = false;

static inline uint16_t decodePixel(char ch) {
    switch (ch) {
        case '#': return COL_INK;
        case '+': return COL_EDGE;
        case '-': return COL_MUTED;
        default:  return COL_BG;
    }
}

static inline void compositeRow(uint16_t* line, uint8_t dx, const char* srcRow, uint8_t w) {
    for (uint8_t c = 0; c < w; c++) {
        line[dx + c] = decodePixel(srcRow[c]);
    }
}

} // namespace

void statusIconsSet(bool appOnline, bool wifiConnected, uint8_t batteryPct, bool batteryCharging) {
    s_target.appOnline       = appOnline;
    s_target.wifiConnected   = wifiConnected;
    s_target.batteryPct      = batteryPct;
    s_target.batteryCharging = batteryCharging;
}

void statusIconsInvalidate() {
    s_valid = false;
}

void statusIconsDraw(bool force) {
    if (!force && s_valid &&
        s_drawn.appOnline == s_target.appOnline &&
        s_drawn.wifiConnected == s_target.wifiConnected &&
        s_drawn.batteryPct == s_target.batteryPct &&
        s_drawn.batteryCharging == s_target.batteryCharging) {
        return;
    }

    const bool batReserved = (s_target.batteryPct == STATUS_BATTERY_RESERVED);
    uint8_t batFillW = 0;
    if (!batReserved) {
        uint16_t pct = (s_target.batteryPct > 100u) ? 100u : (uint16_t)s_target.batteryPct;
        batFillW = static_cast<uint8_t>((pct * 7u + 50u) / 100u);
        if (batFillW > 7u) batFillW = 7u;
    }

    uint16_t line[AREA_W];
    for (uint8_t row = 0; row < AREA_H; row++) {
        for (uint8_t c = 0; c < AREA_W; c++) {
            line[c] = COL_BG;
        }

        // 1. App (x=265..277, y=7..16)
        if (row >= APP_DY && row < (APP_DY + APP_H)) {
            const uint8_t ly = static_cast<uint8_t>(row - APP_DY);
            compositeRow(line, APP_DX, s_target.appOnline ? APP_ON[ly] : APP_OFF[ly], APP_W);
        }

        // 2. Battery (x=283..295, y=8..15)
        if (row >= BAT_DY && row < (BAT_DY + BAT_H)) {
            const uint8_t ly = static_cast<uint8_t>(row - BAT_DY);
            compositeRow(line, BAT_DX, batReserved ? BAT_RESERVED[ly] : BAT_SHELL[ly], BAT_W);
            // fill_local_xywh = [2, 2, 7, 4]
            if (!batReserved && batFillW > 0u && ly >= 2u && ly < 6u) {
                for (uint8_t fc = 0; fc < batFillW; fc++) {
                    line[BAT_DX + 2u + fc] = COL_INK;
                }
            }
        }

        // 3. Wi-Fi (x=301..313, y=7..16)
        if (row >= WIFI_DY && row < (WIFI_DY + WIFI_H)) {
            const uint8_t ly = static_cast<uint8_t>(row - WIFI_DY);
            compositeRow(line, WIFI_DX, s_target.wifiConnected ? WIFI_ON[ly] : WIFI_OFF[ly], WIFI_W);
        }

        lcdBlitRect(AREA_X, static_cast<uint16_t>(AREA_Y + row), AREA_W, 1, line);
    }

    s_drawn = s_target;
    s_valid = true;
}
