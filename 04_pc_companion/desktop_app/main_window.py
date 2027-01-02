"""
桌面四季（Pocket Seasons）Windows 桌面伴侣主窗口。

优化涵盖：
  - APP-02：共享 DisplayStateModel，清晰区分实时、历史值（含日期时间，无实时评价）与 15s 过期状态；
  - APP-04：后台只读连接异步查询（合并初始化与 showEvent，快速切换丢弃旧结果）+ 异步原子 CSV 导出；
  - APP-06：关闭行为明确为“关闭到托盘 / 完全退出”，无托盘时保证可找回，退出信号统一交应用层幂等清理；
  - APP-08：连接失败/存储告警/补传摘要独立可追溯，不被图表刷新文案覆盖，提供脱敏诊断详情弹窗与复制；
  - APP-11：宽/窄窗响应式布局（820×560 两列卡片不裁切、顶部优先显示状态与重连、全键盘快捷键可达）。
"""

from __future__ import annotations

import datetime
import time
from typing import Callable, Optional

from PySide6.QtCore import Qt, QTimer, Signal
from PySide6.QtGui import QCloseEvent, QKeySequence, QShortcut
from PySide6.QtWidgets import (
    QApplication,
    QDialog,
    QFileDialog,
    QFrame,
    QGridLayout,
    QHBoxLayout,
    QLabel,
    QMainWindow,
    QMessageBox,
    QPlainTextEdit,
    QPushButton,
    QSizePolicy,
    QSystemTrayIcon,
    QVBoxLayout,
    QWidget,
)

from app_config import AppConfig
from backfill_client import BackfillSummary
from companion_engine import ConnectionSnapshot, StorageStatusSnapshot
from desktop_app.display_state import DisplayStateModel
from desktop_app.env_chart import (
    COLOR_BG,
    COLOR_BORDER,
    COLOR_CO2,
    COLOR_HUMI,
    COLOR_MUTED,
    COLOR_PANEL,
    COLOR_PM25,
    COLOR_TEMP,
    COLOR_TEXT,
    EnvTrendChart,
)
from desktop_app.history_jobs import ExportResult, HistoryJobManager, QueryResult
from desktop_app.settings_dialog import SettingsDialog
from env_store import EnvStore
from protocol import EnvTelemetry, McuStatus


class KpiCard(QFrame):
    def __init__(self, title: str, accent: str, unit: str = "", parent=None, *, val_font_px: int = 26) -> None:
        super().__init__(parent)
        self._accent = accent
        self._unit = unit
        self.setSizePolicy(QSizePolicy.Policy.Ignored, QSizePolicy.Policy.Preferred)
        self.setMinimumWidth(140)
        self.setStyleSheet(
            f"QFrame {{ background: {COLOR_PANEL}; border: 1px solid {COLOR_BORDER}; border-radius: 10px; }}"
        )
        lay = QVBoxLayout(self)
        lay.setContentsMargins(12, 9, 12, 9)
        lay.setSpacing(3)

        top = QHBoxLayout()
        top.setSpacing(6)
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
        val_row.setSpacing(4)
        self._lbl_val = QLabel("--")
        self._lbl_val.setStyleSheet(
            f"color: {accent}; font-size: {val_font_px}px; font-weight: 700; border: none;"
        )
        val_row.addWidget(self._lbl_val)
        if unit:
            lbl_u = QLabel(unit)
            lbl_u.setStyleSheet(f"color: {COLOR_MUTED}; font-size: 13px; padding-top: 7px; border: none;")
            val_row.addWidget(lbl_u)
        val_row.addStretch(1)
        lay.addLayout(val_row)

        self._lbl_sub = QLabel("等待设备上报")
        self._lbl_sub.setSizePolicy(QSizePolicy.Policy.Ignored, QSizePolicy.Policy.Preferred)
        self._lbl_sub.setStyleSheet(f"color: {COLOR_MUTED}; font-size: 11px; border: none;")
        lay.addWidget(self._lbl_sub)

    def set_value(
        self,
        text: str,
        sub: str = "",
        badge: str = "",
        badge_color: str = "#334155",
        *,
        rich_text: str = "",
    ) -> None:
        if rich_text:
            self._lbl_val.setTextFormat(Qt.TextFormat.RichText)
            self._lbl_val.setText(rich_text)
        else:
            self._lbl_val.setTextFormat(Qt.TextFormat.PlainText)
            self._lbl_val.setText(text)
        if sub:
            self._lbl_sub.setText(sub)
            self._lbl_sub.show()
        else:
            self._lbl_sub.clear()
            self._lbl_sub.hide()
        if badge:
            self._lbl_badge.setText(badge)
            self._lbl_badge.setStyleSheet(
                f"color: #FFFFFF; background: {badge_color}; font-size: 11px; "
                f"padding: 1px 8px; border-radius: 8px; border: none; font-weight: 600;"
            )
            self._lbl_badge.show()
        else:
            self._lbl_badge.hide()


class DiagnosticsDialog(QDialog):
    """脱敏连接与同步诊断详情对话框（APP-08）。"""

    def __init__(self, report_text: str, parent=None) -> None:
        super().__init__(parent)
        self.setWindowTitle("桌面四季 · 连接与同步诊断")
        self.resize(560, 360)
        self.setStyleSheet(
            f"QDialog {{ background: {COLOR_BG}; color: {COLOR_TEXT}; }}"
            f"QPlainTextEdit {{ background: {COLOR_PANEL}; color: {COLOR_TEXT}; border: 1px solid {COLOR_BORDER}; border-radius: 6px; font-family: Consolas, monospace; font-size: 12px; }}"
            f"QPushButton {{ background: {COLOR_PANEL}; color: {COLOR_TEXT}; border: 1px solid {COLOR_BORDER}; border-radius: 6px; padding: 5px 14px; font-size: 12px; }}"
            f"QPushButton:hover {{ background: #263449; border-color: #64748B; }}"
        )
        lay = QVBoxLayout(self)
        lay.setSpacing(10)

        self._text = QPlainTextEdit()
        self._text.setReadOnly(True)
        self._text.setPlainText(report_text)
        lay.addWidget(self._text, 1)

        btn_row = QHBoxLayout()
        btn_copy = QPushButton("复制诊断信息（已脱敏）")
        btn_copy.clicked.connect(self._copy)
        btn_close = QPushButton("关闭")
        btn_close.clicked.connect(self.accept)
        btn_row.addWidget(btn_copy)
        btn_row.addStretch(1)
        btn_row.addWidget(btn_close)
        lay.addLayout(btn_row)

    def _copy(self) -> None:
        cb = QApplication.clipboard()
        if cb is not None:
            cb.setText(self._text.toPlainText())


class MainWindow(QMainWindow):
    config_updated = Signal(object)
    reconnect_requested = Signal()
    toggle_mode_requested = Signal()
    hidden_to_tray = Signal()
    quit_requested = Signal()

    def __init__(
        self,
        config: AppConfig,
        store: EnvStore,
        parent=None,
        *,
        display_state: Optional[DisplayStateModel] = None,
        job_manager: Optional[HistoryJobManager] = None,
        clock: Callable[[], float] = time.monotonic,
        tray_available_fn: Optional[Callable[[], bool]] = None,
    ) -> None:
        super().__init__(parent)
        self._config = config
        self._store = store
        self._clock = clock
        self._display_state = display_state or DisplayStateModel(clock=clock)
        self._owns_job_manager = job_manager is None
        self._jobs = job_manager or HistoryJobManager(store, parent=self)
        self._tray_available_fn = tray_available_fn or QSystemTrayIcon.isSystemTrayAvailable

        self._force_quit = False
        self._chart_dirty = False
        self._initial_chart_loaded = False
        self._last_chart_refresh_mono = 0.0
        self._last_counts_refresh_mono = 0.0
        self._db_counts: Optional[tuple[int, int]] = None
        self._kpi_wide_mode: Optional[bool] = None
        self._last_export_msg: str = ""
        self._last_query_error: str = ""

        self.setWindowTitle("桌面四季 · Pocket Seasons Companion")
        self.resize(1040, 680)
        self.setMinimumSize(820, 560)
        self.setStyleSheet(f"QMainWindow {{ background: {COLOR_BG}; color: {COLOR_TEXT}; }}")

        central = QWidget()
        self.setCentralWidget(central)
        root = QVBoxLayout(central)
        root.setContentsMargins(14, 12, 14, 10)
        root.setSpacing(10)

        # 1. 顶部栏（窄屏优先保证状态文本、重连和详情按钮可见不裁切）
        header = QHBoxLayout()
        header.setSpacing(8)

        title_box = QVBoxLayout()
        title_box.setSpacing(1)
        lbl_app = QLabel("桌面四季")
        lbl_app.setStyleSheet("color: #F8FAFC; font-size: 17px; font-weight: 700;")
        title_box.addWidget(lbl_app)
        lbl_sub = QLabel("Pocket Seasons 桌面伴侣")
        lbl_sub.setStyleSheet(f"color: {COLOR_MUTED}; font-size: 11px;")
        title_box.addWidget(lbl_sub)
        header.addLayout(title_box)

        # 合并后的国标综合空气质量徽章（紧邻标题左侧展示）
        self._air_pill = QLabel("● 空气质量：等待数据")
        self._air_pill.setSizePolicy(QSizePolicy.Policy.Maximum, QSizePolicy.Policy.Fixed)
        self._air_pill.setMinimumWidth(100)
        self._air_pill.setMaximumWidth(230)
        self._air_pill.setFixedHeight(28)
        self._air_pill.setStyleSheet(
            f"background: {COLOR_PANEL}; color: {COLOR_MUTED}; border: 1px solid {COLOR_BORDER}; "
            f"border-radius: 13px; padding: 4px 10px; font-size: 12px; font-weight: 600;"
        )
        header.addWidget(self._air_pill)
        header.addStretch(1)

        self._btn_reconnect = QPushButton("重连")
        self._btn_reconnect.setFocusPolicy(Qt.FocusPolicy.StrongFocus)
        self._btn_reconnect.setCursor(Qt.CursorShape.PointingHandCursor)
        self._btn_reconnect.setStyleSheet(self._header_btn_style())
        self._btn_reconnect.setToolTip("立即重连 (Ctrl+R)")
        self._btn_reconnect.clicked.connect(self.reconnect_requested.emit)
        header.addWidget(self._btn_reconnect)

        self._btn_details = QPushButton("详情")
        self._btn_details.setFocusPolicy(Qt.FocusPolicy.StrongFocus)
        self._btn_details.setCursor(Qt.CursorShape.PointingHandCursor)
        self._btn_details.setStyleSheet(self._header_btn_style())
        self._btn_details.setToolTip("查看 Wi-Fi 连接与补传诊断详情 (Ctrl+D)")
        self._btn_details.clicked.connect(self.open_diagnostics)
        header.addWidget(self._btn_details)

        self._btn_settings = QPushButton("设置")
        self._btn_settings.setFocusPolicy(Qt.FocusPolicy.StrongFocus)
        self._btn_settings.setCursor(Qt.CursorShape.PointingHandCursor)
        self._btn_settings.setStyleSheet(self._header_btn_style())
        self._btn_settings.setToolTip("连接与偏好设置 (Ctrl+,)")
        self._btn_settings.clicked.connect(self._open_settings)
        header.addWidget(self._btn_settings)

        # Wi-Fi / 连接状态胶囊置于顶栏最右侧（不设悬停提示，连接详情统一通过“详情”按钮查看）
        self._conn_pill = QLabel("● 未连接")
        self._conn_pill.setSizePolicy(QSizePolicy.Policy.Maximum, QSizePolicy.Policy.Fixed)
        self._conn_pill.setMinimumWidth(110)
        self._conn_pill.setMaximumWidth(220)
        self._conn_pill.setFixedHeight(28)
        self._conn_pill.setStyleSheet(
            f"background: {COLOR_PANEL}; color: {COLOR_MUTED}; border: 1px solid {COLOR_BORDER}; "
            f"border-radius: 13px; padding: 4px 10px; font-size: 12px; font-weight: 600;"
        )
        header.addWidget(self._conn_pill)

        root.addLayout(header)

        # 2. 响应式 KPI 卡片网格（宽窗 1×5，窄窗 2 行 3+2）
        self._kpi_grid = QGridLayout()
        self._kpi_grid.setSpacing(10)

        self._card_co2 = KpiCard("室内 CO₂ 浓度", COLOR_MUTED, "ppm")
        self._card_pm = KpiCard("PM2.5 / PM10", COLOR_MUTED, "µg/m³", val_font_px=21)
        self._card_temp = KpiCard("室内温度", COLOR_TEMP, "°C")
        self._card_humi = KpiCard("相对湿度", COLOR_HUMI, "%RH")

        # STM32 单片机状态卡片
        self._mcu_card = QFrame()
        self._mcu_card.setSizePolicy(QSizePolicy.Policy.Ignored, QSizePolicy.Policy.Preferred)
        self._mcu_card.setMinimumWidth(170)
        self._mcu_card.setStyleSheet(
            f"QFrame {{ background: {COLOR_PANEL}; border: 1px solid {COLOR_BORDER}; border-radius: 10px; }}"
        )
        mcu_lay = QVBoxLayout(self._mcu_card)
        mcu_lay.setContentsMargins(12, 9, 12, 9)
        mcu_lay.setSpacing(3)
        mcu_top = QHBoxLayout()
        mcu_top.setSpacing(6)
        lbl_mcu_t = QLabel("MiniSTM32 单片机")
        lbl_mcu_t.setStyleSheet(f"color: {COLOR_MUTED}; font-size: 12px; border: none;")
        mcu_top.addWidget(lbl_mcu_t)
        mcu_top.addStretch(1)
        self._lbl_mcu_rtc_badge = QLabel("等待首帧")
        self._lbl_mcu_rtc_badge.setStyleSheet(
            "color: #CBD5E1; background: #334155; font-size: 11px; "
            "padding: 1px 8px; border-radius: 8px; border: none; font-weight: 600;"
        )
        mcu_top.addWidget(self._lbl_mcu_rtc_badge)
        mcu_lay.addLayout(mcu_top)

        self._lbl_mcu_res = QLabel("CPU --%  |  RAM --%  |  Flash --%")
        self._lbl_mcu_res.setSizePolicy(QSizePolicy.Policy.Ignored, QSizePolicy.Policy.Preferred)
        self._lbl_mcu_res.setStyleSheet("color: #A78BFA; font-size: 12px; font-weight: 700; border: none;")
        mcu_lay.addWidget(self._lbl_mcu_res)
        self._lbl_mcu_page = QLabel("页面：--  |  运行：--")
        self._lbl_mcu_page.setSizePolicy(QSizePolicy.Policy.Ignored, QSizePolicy.Policy.Preferred)
        self._lbl_mcu_page.setStyleSheet(f"color: {COLOR_TEXT}; font-size: 11px; border: none;")
        mcu_lay.addWidget(self._lbl_mcu_page)
        self._lbl_mcu_buf = QLabel("离线缓存：热 -- / 冷 --")
        self._lbl_mcu_buf.setSizePolicy(QSizePolicy.Policy.Ignored, QSizePolicy.Policy.Preferred)
        self._lbl_mcu_buf.setStyleSheet(f"color: {COLOR_MUTED}; font-size: 11px; border: none;")
        mcu_lay.addWidget(self._lbl_mcu_buf)
        self._lbl_mcu_sub = QLabel("等待设备上报")
        self._lbl_mcu_sub.setSizePolicy(QSizePolicy.Policy.Ignored, QSizePolicy.Policy.Preferred)
        self._lbl_mcu_sub.setStyleSheet(f"color: {COLOR_MUTED}; font-size: 11px; border: none;")
        mcu_lay.addWidget(self._lbl_mcu_sub)

        self._relayout_kpi_cards(wide=False)
        root.addLayout(self._kpi_grid)

        # 3. 趋势图（每次进入应用默认展示 8H 区间）
        self._chart = EnvTrendChart(
            initial_hours=EnvTrendChart.DEFAULT_RANGE_HOURS,
            initial_normalized=config.chart_normalized,
        )
        self._chart.range_changed.connect(self._on_range_changed)
        self._chart.export_requested.connect(self._on_export_csv)
        self._chart.normalized_changed.connect(self._on_normalized_changed)
        root.addWidget(self._chart, 1)

        # 4. 底部状态条（左：独立补传与存储摘要；右：数据库表记录数；数据库路径移入设置页）
        footer = QHBoxLayout()
        footer.setSpacing(10)
        self._lbl_sync_status = QLabel("补传：暂无记录")
        self._lbl_sync_status.setSizePolicy(QSizePolicy.Policy.Ignored, QSizePolicy.Policy.Fixed)
        self._lbl_sync_status.setFixedHeight(18)
        self._lbl_sync_status.setStyleSheet(f"color: {COLOR_MUTED}; font-size: 11px;")
        footer.addWidget(self._lbl_sync_status, 1)

        self._lbl_db_counts = QLabel("")
        self._lbl_db_counts.setStyleSheet(f"color: {COLOR_MUTED}; font-size: 11px;")
        footer.addWidget(self._lbl_db_counts)
        root.addLayout(footer)

        # 绑定后台作业信号
        self._jobs.query_finished.connect(self._on_query_finished)
        self._jobs.export_finished.connect(self._on_export_finished)

        # 键盘快捷键（APP-11）
        QShortcut(QKeySequence("Ctrl+R"), self, activated=self.reconnect_requested.emit)
        QShortcut(QKeySequence("Ctrl+D"), self, activated=self.open_diagnostics)
        QShortcut(QKeySequence("Ctrl+E"), self, activated=self._on_export_csv)
        QShortcut(QKeySequence("Ctrl+,"), self, activated=self._open_settings)

        # 1s 定时器：更新新鲜度标签（15s 过期切换）并节流触发异步图表刷新
        self._refresh_timer = QTimer(self)
        self._refresh_timer.setInterval(1000)
        self._refresh_timer.timeout.connect(self._on_tick)
        self._refresh_timer.start()

        # 仅加载单行历史最新读数（绝不在构造期阻塞查全区间图表！）
        self._load_initial_state()

    @staticmethod
    def _header_btn_style() -> str:
        return (
            f"QPushButton {{ background: {COLOR_PANEL}; color: {COLOR_TEXT}; "
            f"border: 1px solid {COLOR_BORDER}; border-radius: 7px; padding: 5px 10px; font-size: 12px; }}"
            f"QPushButton:hover {{ background: #263449; border-color: #64748B; }}"
            f"QPushButton:focus {{ border-color: #3B82F6; }}"
        )

    def _relayout_kpi_cards(self, wide: bool) -> None:
        if self._kpi_wide_mode == wide:
            return
        self._kpi_wide_mode = wide
        for w in (self._card_co2, self._card_pm, self._card_temp, self._card_humi, self._mcu_card):
            self._kpi_grid.removeWidget(w)
        if wide:
            self._kpi_grid.addWidget(self._card_co2, 0, 0)
            self._kpi_grid.addWidget(self._card_pm, 0, 1)
            self._kpi_grid.addWidget(self._card_temp, 0, 2)
            self._kpi_grid.addWidget(self._card_humi, 0, 3)
            self._kpi_grid.addWidget(self._mcu_card, 0, 4)
            for c in range(5):
                self._kpi_grid.setColumnStretch(c, 1)
        else:
            self._kpi_grid.addWidget(self._card_co2, 0, 0)
            self._kpi_grid.addWidget(self._card_pm, 0, 1)
            self._kpi_grid.addWidget(self._card_temp, 0, 2)
            self._kpi_grid.addWidget(self._card_humi, 1, 0)
            self._kpi_grid.addWidget(self._mcu_card, 1, 1, 1, 2)
            for c in range(3):
                self._kpi_grid.setColumnStretch(c, 1)
            self._kpi_grid.setColumnStretch(3, 0)
            self._kpi_grid.setColumnStretch(4, 0)

    def resizeEvent(self, event) -> None:
        super().resizeEvent(event)
        self._relayout_kpi_cards(wide=(self.width() >= 960))

    def _load_initial_state(self) -> None:
        latest = self._store.get_latest()
        self._display_state.load_historical_env(latest)
        self.render_display_state()

    def set_force_quit(self, flag: bool = True) -> None:
        self._force_quit = flag

    def update_config_ref(self, cfg: AppConfig) -> None:
        self._config = cfg

    def render_display_state(self) -> None:
        """从共享 DisplayStateModel 渲染顶栏、环境卡片、MCU 卡片与底部独立摘要。"""
        st = self._display_state
        conn = st.conn
        ev = st.get_env_view()
        mv = st.get_mcu_view()

        mode_cn = "Wi-Fi" if conn.mode == "wifi" else "串口"
        if conn.state == "connected":
            if ev.freshness.state == "stale":
                dot_color = "#F59E0B"
                border = "#B45309"
                text = f"● {mode_cn} 已连接 · {ev.freshness.label}"
            else:
                dot_color = "#22C55E"
                border = "#15803D"
                text = f"● {mode_cn} 已连接 ({conn.fw_version})"
        elif conn.state == "connecting":
            dot_color = "#F59E0B"
            border = "#B45309"
            text = f"● {mode_cn} 连接中..."
        elif conn.state == "stopped":
            dot_color = "#EF4444"
            border = "#991B1B"
            text = "● 通信引擎已停止"
        else:
            dot_color = "#94A3B8"
            border = COLOR_BORDER
            text = f"● 未连接 · {conn.last_error[:24]}" if conn.last_error else f"● {mode_cn} 未连接"

        self._conn_pill.setText(text)
        self._conn_pill.setToolTip("")
        self._conn_pill.setStyleSheet(
            f"background: {COLOR_PANEL}; color: {dot_color}; border: 1px solid {border}; "
            f"border-radius: 13px; padding: 4px 10px; font-size: 12px; font-weight: 600;"
        )

        # 合并后的国标综合空气质量状态（顶部状态栏）
        self._air_pill.setText(f"● {ev.air_badge}")
        self._air_pill.setToolTip(ev.air_tooltip)
        self._air_pill.setStyleSheet(
            f"background: {COLOR_PANEL}; color: {ev.air_badge_color}; border: 1px solid {ev.air_badge_color}; "
            f"border-radius: 13px; padding: 4px 10px; font-size: 12px; font-weight: 600;"
        )

        # 环境 KPI 卡（空气质量等级已合并至顶部 _air_pill；CO2 与 PM 数字均按国标分级着色）
        self._card_co2.set_value(ev.co2_text, ev.co2_sub, rich_text=ev.co2_rich_text)
        self._card_pm.set_value(ev.pm_text, ev.pm_sub, rich_text=ev.pm_rich_text)
        self._card_temp.set_value(ev.temp_text, ev.temp_sub)
        self._card_humi.set_value(ev.humi_text, ev.humi_sub)

        # MCU 状态卡
        self._lbl_mcu_res.setText(mv.res_text)
        self._lbl_mcu_page.setText(mv.page_text)
        self._lbl_mcu_buf.setText(mv.buf_text)
        self._lbl_mcu_sub.setText(mv.sub_text)
        self._lbl_mcu_rtc_badge.setText(mv.rtc_badge)
        self._lbl_mcu_rtc_badge.setStyleSheet(
            f"color: #FFFFFF; background: {mv.rtc_badge_color}; font-size: 11px; "
            f"padding: 1px 8px; border-radius: 8px; border: none; font-weight: 600;"
        )

        # 底部独立同步/存储/导出状态（绝不被图表刷新覆写）
        left_parts = [st.format_backfill_summary_short()]
        if not st.storage.healthy:
            left_parts.append(f"⚠ 存储未保存 {st.storage.unsaved_count} 条")
        if self._last_export_msg:
            left_parts.append(self._last_export_msg)
        if self._last_query_error:
            left_parts.append(f"查询异常：{self._last_query_error}")
        self._lbl_sync_status.setText("   |   ".join(left_parts))

        if self._db_counts is not None:
            raw_n, bkt_n = self._db_counts
            self._lbl_db_counts.setText(f"本地表：原始 {raw_n:,} 行 · 冷桶 {bkt_n:,} 行")

    def on_connection_changed(self, snap: ConnectionSnapshot) -> None:
        self._display_state.on_connection_changed(snap)
        self.render_display_state()

    def on_env_received(self, env: EnvTelemetry, ts: int) -> None:
        self._display_state.on_env_received(env, ts)
        self.render_display_state()

    def on_mcu_status_updated(self, st: McuStatus) -> None:
        self._display_state.on_mcu_status(st)
        self.render_display_state()

    def on_storage_status_changed(self, snap: StorageStatusSnapshot) -> None:
        self._display_state.on_storage_status(snap)
        self.render_display_state()

    def on_data_committed(self, _kind: str = "live") -> None:
        """数据真正提交到 SQLite 后才标记图表待刷新（APP-04）。"""
        self._chart_dirty = True

    def on_backfill_completed(self, summary: BackfillSummary) -> None:
        """补传完成后仅刷新独立同步摘要与当前区间曲线，绝不覆盖实时 KPI 卡片。"""
        self._display_state.on_backfill_completed(summary)
        self.render_display_state()
        if self.isVisible():
            self.refresh_chart(include_counts=True)
        else:
            self._chart_dirty = True

    def on_cloud_sync_status(self, status) -> None:
        """接收云端增量同步状态更新并刷新 5 级时效显示（不覆盖更新的局域网读数）。"""
        self._display_state.on_cloud_sync_update(
            ok=bool(status.ok),
            last_error=str(status.last_error or ""),
            latest_sample=status.latest_sample,
        )
        self.render_display_state()

    def _on_tick(self) -> None:
        self.render_display_state()
        if not self.isVisible():
            return
        elapsed = self._clock() - self._last_chart_refresh_mono
        if self._chart.is_hovering:
            if self._chart_dirty and elapsed >= 15.0:
                self.refresh_chart()
            return
        if self._chart_dirty and elapsed >= 5.0:
            self.refresh_chart()
        elif self._initial_chart_loaded and elapsed >= 30.0:
            self.refresh_chart()

    def refresh_chart(self, *, include_counts: bool = False, now_ts: Optional[int] = None) -> int:
        """向后台只读工作线程提交图表查询（非阻塞）。"""
        self._chart_dirty = False
        now_m = self._clock()
        self._last_chart_refresh_mono = now_m
        want_counts = include_counts or (self._db_counts is None) or ((now_m - self._last_counts_refresh_mono) >= 30.0)
        if want_counts:
            self._last_counts_refresh_mono = now_m
        self._initial_chart_loaded = True
        return self._jobs.request_query(
            self._chart.current_hours,
            now_ts=now_ts,
            include_counts=want_counts,
        )

    def _on_query_finished(self, res: QueryResult) -> None:
        # 乱序保护：只接受最新序号的查询结果
        if res.seq != self._jobs.latest_query_seq:
            return
        if res.error:
            self._last_query_error = res.error
            self.render_display_state()
            return
        self._last_query_error = ""
        if res.series is not None:
            self._chart.set_series(res.series, window_end_ts=float(res.now_ts))
        if res.counts is not None:
            self._db_counts = res.counts
        self.render_display_state()

    def _on_range_changed(self, hours: float) -> None:
        self._config.chart_range_hours = hours
        try:
            self._config.save()
        except Exception:
            pass
        self.refresh_chart()

    def _on_normalized_changed(self, norm: bool) -> None:
        self._config.chart_normalized = norm
        try:
            self._config.save()
        except Exception:
            pass

    def _on_export_csv(self) -> None:
        if self._jobs.is_exporting:
            self._jobs.cancel_export()
            self._last_export_msg = "正在取消导出..."
            self.render_display_state()
            return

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
        if self._jobs.start_export(path, start_ts=start_ts, end_ts=now_ts):
            self._chart.set_export_busy(True)
            self._last_export_msg = "正在后台导出 CSV..."
            self.render_display_state()

    def _on_export_finished(self, res: ExportResult) -> None:
        self._chart.set_export_busy(False)
        if res.ok:
            self._last_export_msg = f"已导出 {res.count:,} 条"
            self.render_display_state()
            if self.isVisible():
                QMessageBox.information(
                    self,
                    "导出完成",
                    f"已导出当前区间 {res.count:,} 条环境记录至：\n{res.output_path}",
                )
        elif res.cancelled:
            self._last_export_msg = "CSV 导出已取消（原文件未改动）"
            self.render_display_state()
        else:
            self._last_export_msg = f"CSV 导出失败：{res.error}"
            self.render_display_state()
            if self.isVisible():
                QMessageBox.warning(
                    self,
                    "导出失败",
                    f"未能导出 CSV（原文件未改动）：\n{res.error}",
                )

    def open_diagnostics(self) -> None:
        dlg = DiagnosticsDialog(self._display_state.format_diagnostics_report(), self)
        dlg.exec()

    def _open_settings(self) -> None:
        conn = self._display_state.conn
        eff_summary = f"当前生效：{conn.mode.upper()} ({conn.tls_mode}) · {conn.endpoint} · 状态={conn.state}"
        dlg = SettingsDialog(
            self._config,
            self,
            db_path=self._store.db_path,
            active_conn_summary=eff_summary,
            save_on_accept=True,
        )
        if dlg.exec() == SettingsDialog.DialogCode.Accepted:
            new_cfg = dlg.result_config()
            self._config = new_cfg
            self.config_updated.emit(new_cfg)
            if dlg.last_warning:
                QMessageBox.warning(self, "设置提示", dlg.last_warning)

    def showEvent(self, event) -> None:
        super().showEvent(event)
        # 合并首次初始化与 showEvent，首次展开仅触发一次异步查询；隐藏启动前 0 次查图
        if not self._initial_chart_loaded or self._chart_dirty:
            self.refresh_chart(include_counts=True)

    def shutdown_jobs(self, timeout: float = 3.0) -> bool:
        self._refresh_timer.stop()
        if self._owns_job_manager:
            return self._jobs.shutdown(timeout=timeout)
        return True

    def closeEvent(self, event: QCloseEvent) -> None:
        if self._force_quit:
            event.accept()
            return
        # 若用户选择“完全退出”或系统无可用托盘，走统一幂等退出流程
        if not self._config.minimize_to_tray_on_close or not self._tray_available_fn():
            event.ignore()
            self.quit_requested.emit()
            return
        event.ignore()
        self.hide()
        self.hidden_to_tray.emit()
