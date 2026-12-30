"""
桌面四季（Pocket Seasons）Windows 桌面伴侣主窗口。
"""

from __future__ import annotations

import datetime
import time
from typing import Optional

from PySide6.QtCore import Qt, QTimer, Signal
from PySide6.QtGui import QCloseEvent
from PySide6.QtWidgets import (
    QFileDialog,
    QFrame,
    QHBoxLayout,
    QLabel,
    QMainWindow,
    QMessageBox,
    QPushButton,
    QVBoxLayout,
    QWidget,
)

from app_config import AppConfig
from backfill_client import BackfillSummary
from companion_engine import ConnectionSnapshot
from desktop_app.env_chart import (
    COLOR_BG,
    COLOR_BORDER,
    COLOR_CO2,
    COLOR_HUMI,
    COLOR_MUTED,
    COLOR_PANEL,
    COLOR_TEMP,
    COLOR_TEXT,
    EnvTrendChart,
)
from desktop_app.settings_dialog import SettingsDialog
from env_store import EnvStore
from protocol import EnvTelemetry, McuStatus


def _co2_level(co2_ppm: Optional[int]) -> tuple[str, str]:
    if co2_ppm is None:
        return "等待采样", "#64748B"
    if co2_ppm < 800:
        return "空气优", "#22C55E"
    if co2_ppm < 1200:
        return "空气良", "#84CC16"
    if co2_ppm < 2000:
        return "偏高 · 建议通风", "#F59E0B"
    return "过高 · 请立即通风", "#EF4444"


def _fmt_uptime(seconds: int) -> str:
    s = max(0, int(seconds))
    days, rem = divmod(s, 86400)
    hrs, rem = divmod(rem, 3600)
    mins, secs = divmod(rem, 60)
    if days > 0:
        return f"{days}d {hrs:02d}:{mins:02d}:{secs:02d}"
    return f"{hrs:02d}:{mins:02d}:{secs:02d}"


class KpiCard(QFrame):
    def __init__(self, title: str, accent: str, unit: str = "", parent=None) -> None:
        super().__init__(parent)
        self._accent = accent
        self._unit = unit
        self.setStyleSheet(
            f"QFrame {{ background: {COLOR_PANEL}; border: 1px solid {COLOR_BORDER}; border-radius: 10px; }}"
        )
        lay = QVBoxLayout(self)
        lay.setContentsMargins(14, 10, 14, 10)
        lay.setSpacing(4)

        top = QHBoxLayout()
        self._lbl_title = QLabel(title)
        self._lbl_title.setStyleSheet(f"color: {COLOR_MUTED}; font-size: 12px; border: none;")
        top.addWidget(self._lbl_title)
        top.addStretch(1)
        self._lbl_badge = QLabel("")
        self._lbl_badge.setStyleSheet(
            "font-size: 11px; padding: 1px 7px; border-radius: 8px; border: none;"
        )
        top.addWidget(self._lbl_badge)
        lay.addLayout(top)

        val_row = QHBoxLayout()
        self._lbl_val = QLabel("--")
        self._lbl_val.setStyleSheet(
            f"color: {accent}; font-size: 28px; font-weight: 700; border: none;"
        )
        val_row.addWidget(self._lbl_val)
        if unit:
            lbl_u = QLabel(unit)
            lbl_u.setStyleSheet(f"color: {COLOR_MUTED}; font-size: 13px; padding-top: 8px; border: none;")
            val_row.addWidget(lbl_u)
        val_row.addStretch(1)
        lay.addLayout(val_row)

        self._lbl_sub = QLabel("等待设备上报")
        self._lbl_sub.setStyleSheet(f"color: {COLOR_MUTED}; font-size: 11px; border: none;")
        lay.addWidget(self._lbl_sub)

    def set_value(self, text: str, sub: str = "", badge: str = "", badge_color: str = "#334155") -> None:
        self._lbl_val.setText(text)
        if sub:
            self._lbl_sub.setText(sub)
        if badge:
            self._lbl_badge.setText(badge)
            self._lbl_badge.setStyleSheet(
                f"color: #FFFFFF; background: {badge_color}; font-size: 11px; "
                f"padding: 1px 8px; border-radius: 8px; border: none; font-weight: 600;"
            )
            self._lbl_badge.show()
        else:
            self._lbl_badge.hide()


class MainWindow(QMainWindow):
    config_updated = Signal(object)
    reconnect_requested = Signal()
    toggle_mode_requested = Signal()
    hidden_to_tray = Signal()

    def __init__(self, config: AppConfig, store: EnvStore, parent=None) -> None:
        super().__init__(parent)
        self._config = config
        self._store = store
        self._force_quit = False
        self._last_env_ts: Optional[int] = None
        self._chart_dirty = False
        self._last_chart_refresh_mono = 0.0

        self.setWindowTitle("桌面四季 · Pocket Seasons Companion")
        self.resize(1040, 680)
        self.setMinimumSize(820, 560)
        self.setStyleSheet(f"QMainWindow {{ background: {COLOR_BG}; color: {COLOR_TEXT}; }}")

        central = QWidget()
        self.setCentralWidget(central)
        root = QVBoxLayout(central)
        root.setContentsMargins(16, 14, 16, 12)
        root.setSpacing(12)

        # 1. 顶部栏
        header = QHBoxLayout()
        header.setSpacing(10)

        title_box = QVBoxLayout()
        title_box.setSpacing(1)
        lbl_app = QLabel("桌面四季 · Pocket Seasons")
        lbl_app.setStyleSheet("color: #F8FAFC; font-size: 18px; font-weight: 700;")
        title_box.addWidget(lbl_app)
        lbl_sub = QLabel("MiniSTM32 环境监测持久化与 PC 实时推送伴侣")
        lbl_sub.setStyleSheet(f"color: {COLOR_MUTED}; font-size: 11px;")
        title_box.addWidget(lbl_sub)
        header.addLayout(title_box)

        header.addStretch(1)

        self._conn_pill = QLabel("● 未连接")
        self._conn_pill.setStyleSheet(
            f"background: {COLOR_PANEL}; color: {COLOR_MUTED}; border: 1px solid {COLOR_BORDER}; "
            f"border-radius: 13px; padding: 4px 12px; font-size: 12px; font-weight: 600;"
        )
        header.addWidget(self._conn_pill)

        self._btn_switch = QPushButton("切换串口/Wi-Fi")
        self._btn_switch.setCursor(Qt.CursorShape.PointingHandCursor)
        self._btn_switch.setStyleSheet(self._header_btn_style())
        self._btn_switch.clicked.connect(self.toggle_mode_requested.emit)
        header.addWidget(self._btn_switch)

        self._btn_reconnect = QPushButton("重连")
        self._btn_reconnect.setCursor(Qt.CursorShape.PointingHandCursor)
        self._btn_reconnect.setStyleSheet(self._header_btn_style())
        self._btn_reconnect.clicked.connect(self.reconnect_requested.emit)
        header.addWidget(self._btn_reconnect)

        self._btn_settings = QPushButton("设置")
        self._btn_settings.setCursor(Qt.CursorShape.PointingHandCursor)
        self._btn_settings.setStyleSheet(self._header_btn_style())
        self._btn_settings.clicked.connect(self._open_settings)
        header.addWidget(self._btn_settings)

        root.addLayout(header)

        # 2. 实时 KPI 卡片行
        kpi_row = QHBoxLayout()
        kpi_row.setSpacing(10)

        self._card_co2 = KpiCard("室内 CO₂ 浓度", COLOR_CO2, "ppm")
        self._card_temp = KpiCard("室内温度", COLOR_TEMP, "°C")
        self._card_humi = KpiCard("相对湿度", COLOR_HUMI, "%RH")

        # STM32 单片机状态卡片
        self._mcu_card = QFrame()
        self._mcu_card.setStyleSheet(
            f"QFrame {{ background: {COLOR_PANEL}; border: 1px solid {COLOR_BORDER}; border-radius: 10px; }}"
        )
        mcu_lay = QVBoxLayout(self._mcu_card)
        mcu_lay.setContentsMargins(14, 10, 14, 10)
        mcu_lay.setSpacing(4)
        mcu_top = QHBoxLayout()
        lbl_mcu_t = QLabel("MiniSTM32 单片机状态")
        lbl_mcu_t.setStyleSheet(f"color: {COLOR_MUTED}; font-size: 12px; border: none;")
        mcu_top.addWidget(lbl_mcu_t)
        mcu_top.addStretch(1)
        self._lbl_mcu_rtc_badge = QLabel("RTC --")
        self._lbl_mcu_rtc_badge.setStyleSheet(
            "color: #CBD5E1; background: #334155; font-size: 11px; "
            "padding: 1px 8px; border-radius: 8px; border: none; font-weight: 600;"
        )
        mcu_top.addWidget(self._lbl_mcu_rtc_badge)
        mcu_lay.addLayout(mcu_top)

        self._lbl_mcu_res = QLabel("CPU --%  |  RAM --%  |  Flash --%")
        self._lbl_mcu_res.setStyleSheet(f"color: #A78BFA; font-size: 13px; font-weight: 700; border: none;")
        mcu_lay.addWidget(self._lbl_mcu_res)
        self._lbl_mcu_page = QLabel("页面：--  |  运行：--")
        self._lbl_mcu_page.setStyleSheet(f"color: {COLOR_TEXT}; font-size: 11px; border: none;")
        mcu_lay.addWidget(self._lbl_mcu_page)
        self._lbl_mcu_buf = QLabel("离线缓存：热 -- / 冷 --")
        self._lbl_mcu_buf.setStyleSheet(f"color: {COLOR_MUTED}; font-size: 11px; border: none;")
        mcu_lay.addWidget(self._lbl_mcu_buf)

        kpi_row.addWidget(self._card_co2, 1)
        kpi_row.addWidget(self._card_temp, 1)
        kpi_row.addWidget(self._card_humi, 1)
        kpi_row.addWidget(self._mcu_card, 1)
        root.addLayout(kpi_row)

        # 3. 24 小时同图趋势图
        self._chart = EnvTrendChart(
            initial_hours=config.chart_range_hours,
            initial_normalized=config.chart_normalized,
        )
        self._chart.range_changed.connect(self._on_range_changed)
        self._chart.export_requested.connect(self._on_export_csv)
        self._chart.normalized_changed.connect(self._on_normalized_changed)
        root.addWidget(self._chart, 1)

        # 4. 底部状态条
        footer = QHBoxLayout()
        self._lbl_footer = QLabel("")
        self._lbl_footer.setStyleSheet(f"color: {COLOR_MUTED}; font-size: 11px;")
        footer.addWidget(self._lbl_footer, 1)
        root.addLayout(footer)

        # 定时刷新图表（每 1s 检查脏状态并合并至 >=5s 刷一次；鼠标悬停看图期间暂缓重绘防顿挫，最多延迟 15s）
        self._refresh_timer = QTimer(self)
        self._refresh_timer.setInterval(1000)
        self._refresh_timer.timeout.connect(self._refresh_if_visible)
        self._refresh_timer.start()

        self._load_initial_state()

    @staticmethod
    def _header_btn_style() -> str:
        return (
            f"QPushButton {{ background: {COLOR_PANEL}; color: {COLOR_TEXT}; "
            f"border: 1px solid {COLOR_BORDER}; border-radius: 7px; padding: 5px 12px; font-size: 12px; }}"
            f"QPushButton:hover {{ background: #263449; border-color: #64748B; }}"
        )

    def _load_initial_state(self) -> None:
        latest = self._store.get_latest()
        if latest:
            self._last_env_ts = latest["ts"]
            t_str = datetime.datetime.fromtimestamp(latest["ts"]).strftime("%H:%M:%S")
            co2 = latest["co2_ppm"]
            lvl, col = _co2_level(co2)
            self._card_co2.set_value(str(co2) if co2 is not None else "--", f"最近记录 {t_str}", lvl, col)
            self._card_temp.set_value(
                f"{latest['temp_c']:.1f}" if latest["temp_c"] is not None else "--",
                f"最近记录 {t_str}",
            )
            self._card_humi.set_value(
                f"{latest['humi_rh']:.1f}" if latest["humi_rh"] is not None else "--",
                f"最近记录 {t_str}",
            )
        self.refresh_chart()

    def set_force_quit(self, flag: bool = True) -> None:
        self._force_quit = flag

    def update_config_ref(self, cfg: AppConfig) -> None:
        self._config = cfg
        self._btn_switch.setText("切至有线串口" if cfg.mode == "wifi" else "切至 Wi-Fi 桥")

    def on_connection_changed(self, snap: ConnectionSnapshot) -> None:
        if snap.state == "connected":
            dot_color = "#22C55E"
            text = f"● 已连接 {snap.endpoint} ({snap.fw_version})"
            border = "#15803D"
        elif snap.state == "connecting":
            dot_color = "#F59E0B"
            text = f"● 连接中 {snap.endpoint}"
            border = "#B45309"
        else:
            dot_color = "#94A3B8"
            text = f"● 未连接 ({snap.endpoint})"
            border = COLOR_BORDER
        self._conn_pill.setText(text)
        self._conn_pill.setStyleSheet(
            f"background: {COLOR_PANEL}; color: {dot_color}; border: 1px solid {border}; "
            f"border-radius: 13px; padding: 4px 12px; font-size: 12px; font-weight: 600;"
        )
        self._btn_switch.setText("切至有线串口" if snap.mode == "wifi" else "切至 Wi-Fi 桥")

    def on_env_received(self, env: EnvTelemetry, ts: int) -> None:
        self._last_env_ts = ts
        t_str = datetime.datetime.fromtimestamp(ts).strftime("%H:%M:%S")
        suffix = " (DEMO)" if env.is_demo else ""

        if env.co2_valid and env.co2_ppm is not None:
            lvl, col = _co2_level(env.co2_ppm)
            self._card_co2.set_value(str(env.co2_ppm), f"更新于 {t_str}{suffix}", lvl, col)
        else:
            self._card_co2.set_value("--", f"传感器预热/无效 ({t_str})", "无效", "#64748B")

        if env.trh_valid and env.temp_c is not None and env.humi_rh is not None:
            self._card_temp.set_value(f"{env.temp_c:.1f}", f"更新于 {t_str}{suffix}")
            self._card_humi.set_value(f"{env.humi_rh:.1f}", f"更新于 {t_str}{suffix}")
        else:
            self._card_temp.set_value("--", f"无效 ({t_str})")
            self._card_humi.set_value("--", f"无效 ({t_str})")

        if self.isVisible():
            # 仅置脏标记由定时器节流合并刷新，避免与 5s 定时器双重查库重绘打断鼠标悬停
            self._chart_dirty = True

    def on_mcu_status_updated(self, st: McuStatus) -> None:
        self._lbl_mcu_res.setText(
            f"CPU {st.cpu_pct}%  |  RAM {st.ram_pct}%  |  Flash {st.flash_pct}%"
        )
        self._lbl_mcu_page.setText(
            f"页面：{st.page_name}  |  运行：{_fmt_uptime(st.uptime_s)}"
        )
        self._lbl_mcu_buf.setText(
            f"离线缓存：热 {st.hot_count}/180  |  冷 {st.cold_count}/600"
        )
        if st.rtc_synced:
            badge_txt = f"{st.rtc_source_name} 已校时"
            badge_bg = "#0F766E"
        else:
            badge_txt = f"{st.rtc_source_name} 未校时"
            badge_bg = "#B45309"
        self._lbl_mcu_rtc_badge.setText(badge_txt)
        self._lbl_mcu_rtc_badge.setStyleSheet(
            f"color: #FFFFFF; background: {badge_bg}; font-size: 11px; "
            f"padding: 1px 8px; border-radius: 8px; border: none; font-weight: 600;"
        )

    def on_backfill_completed(self, summary: BackfillSummary) -> None:
        """补传完成后仅刷新当前所选区间折线图与状态提示，绝不以历史值覆盖实时 KPI 卡片。"""
        if self.isVisible():
            self.refresh_chart()
        total = self._store.count_samples()
        if summary.ok:
            if summary.inserted > 0:
                extra = f"（重复 {summary.duplicates}，覆盖批次 {summary.overwritten_batches}）" if (summary.duplicates or summary.overwritten_batches) else ""
                self._lbl_footer.setText(
                    f"已补传断联期间 +{summary.inserted} 条历史记录{extra}   |   累计：{total:,} 条"
                )
        else:
            self._lbl_footer.setText(
                f"断联补传未完成：{summary.error}（已入库 +{summary.inserted}）   |   累计：{total:,} 条"
            )

    def _refresh_if_visible(self) -> None:
        if not self.isVisible():
            return
        elapsed = time.monotonic() - self._last_chart_refresh_mono
        if self._chart.is_hovering:
            # 悬停看图期间暂缓周期性整库重绘，避免指针顿挫；超过 15s 才兜底刷新一次
            if self._chart_dirty and elapsed >= 15.0:
                self.refresh_chart()
            return
        if self._chart_dirty and elapsed >= 5.0:
            self.refresh_chart()
        elif elapsed >= 15.0:
            self.refresh_chart()

    def refresh_chart(self) -> None:
        self._chart_dirty = False
        self._last_chart_refresh_mono = time.monotonic()
        now_ts = int(time.time())
        series = self._store.query_recent(self._chart.current_hours, now_ts=now_ts)
        self._chart.set_series(series, window_end_ts=float(now_ts))
        total = self._store.count_samples()
        self._lbl_footer.setText(
            f"本地 SQLite 累计记录：{total:,} 条   |   数据文件：{self._store.db_path}"
        )

    def _on_range_changed(self, hours: float) -> None:
        self._config.chart_range_hours = hours
        self._config.save()
        self.refresh_chart()

    def _on_normalized_changed(self, norm: bool) -> None:
        self._config.chart_normalized = norm
        self._config.save()

    def _on_export_csv(self) -> None:
        default_name = f"pocket_seasons_env_{datetime.datetime.now().strftime('%Y%m%d_%H%M%S')}.csv"
        path, _ = QFileDialog.getSaveFileName(
            self,
            "导出环境历史数据 (CSV)",
            default_name,
            "CSV 文件 (*.csv)",
        )
        if not path:
            return
        now_ts = int(time.time())
        start_ts = now_ts - int(round(self._chart.current_hours * 3600))
        count = self._store.export_csv(path, start_ts=start_ts, end_ts=now_ts)
        QMessageBox.information(self, "导出完成", f"已导出当前区间 {count} 条环境记录至：\n{path}")

    def _open_settings(self) -> None:
        dlg = SettingsDialog(self._config, self)
        if dlg.exec() == SettingsDialog.DialogCode.Accepted:
            new_cfg = dlg.result_config()
            new_cfg.save()
            self._config = new_cfg
            self.config_updated.emit(new_cfg)

    def showEvent(self, event) -> None:
        super().showEvent(event)
        self.refresh_chart()

    def closeEvent(self, event: QCloseEvent) -> None:
        if self._force_quit or not self._config.minimize_to_tray_on_close:
            event.accept()
            return
        event.ignore()
        self.hide()
        self.hidden_to_tray.emit()
