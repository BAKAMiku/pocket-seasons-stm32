#pragma once

#include <stdint.h>

// 顶栏右上角统一三图标状态组（x=244..313, y=4..19，适用于 P1–P6）
// 从左到右顺序：[桌面 App 连接] [电池（预留）] [Wi-Fi]
// 即从右往左：右1=Wi-Fi，右2=电池（预留），右3=桌面 App 连接

constexpr uint8_t STATUS_BATTERY_RESERVED = 0xFF;

struct TopStatusState {
    bool    appOnline;
    bool    wifiConnected;
    uint8_t batteryPct;      // 0..100，STATUS_BATTERY_RESERVED(0xFF) 表示预留占位
    bool    batteryCharging; // 预留充电指示
};

// 更新顶栏三图标目标状态（仅更新状态缓存，不直接刷屏）
void statusIconsSet(bool appOnline,
                    bool wifiConnected,
                    uint8_t batteryPct = STATUS_BATTERY_RESERVED,
                    bool batteryCharging = false);

// 按需绘制顶栏右上角三图标；force=true 时强制重绘（切页/静态重绘时调用）
void statusIconsDraw(bool force = false);

// 失效缓存（下次 statusIconsDraw(false) 将触发重绘）
void statusIconsInvalidate();
