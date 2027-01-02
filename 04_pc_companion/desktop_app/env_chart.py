"""
24 小时同图趋势图组件（PyQtGraph 多纵轴 + 归一化切换 + 十字准星悬停 + 离线缺口断线）。
"""

from __future__ import annotations

import bisect
import datetime
import math
from typing import Callable, List, Optional, Tuple

import numpy as np
import pyqtgraph as pg
from PySide6.QtCore import Qt, Signal
from PySide6.QtGui import QColor, QFont
from PySide6.QtWidgets import (
    QCheckBox,
    QFrame,
    QGraphicsItem,
    QGraphicsView,
    QHBoxLayout,
    QLabel,
    QPushButton,
    QSizePolicy,
    QVBoxLayout,
    QWidget,
)

from env_store import EnvSeries, is_finite

COLOR_TEMP = "#F97316"  # 暖橙：温度
COLOR_HUMI = "#38BDF8"  # 青蓝：湿度
COLOR_CO2 = "#22C55E"   # 翠绿：CO2
COLOR_PM25 = "#FACC15"  # 明黄：PM2.5
COLOR_PM10 = "#C084FC"  # 柔紫：PM10
COLOR_BG = "#0F172A"
COLOR_PANEL = "#1E293B"
COLOR_BORDER = "#334155"
COLOR_TEXT = "#E2E8F0"
COLOR_MUTED = "#94A3B8"
CURVE_LINE_WIDTH = 1.2

# 各通道重启预热短缺口平滑连接上限（覆盖重启耗时 + 各自预热时长；超过该时长仍按断线处理）
TRH_SMOOTH_GAP_MAX_SEC = 300.0  # 温湿度：3 min 预热 + 重启耗时
CO2_SMOOTH_GAP_MAX_SEC = 180.0  # CO2：1 min 预热 + 重启耗时
PM_SMOOTH_GAP_MAX_SEC = 180.0   # PM2.5/PM10：30 s 预热 + 重启耗时
TRH_SMOOTH_BRIDGE_STEPS = 16


class LocalTimeAxisItem(pg.AxisItem):
    """将 Unix 秒时间戳格式化为本地时间的坐标轴。"""

    def __init__(self, *args, **kwargs) -> None:
        super().__init__(*args, **kwargs)
        self.enableAutoSIPrefix(False)

    def tickStrings(self, values, scale, spacing):
        out = []
        show_date = spacing >= 3600 * 6
        for v in values:
            try:
                dt = datetime.datetime.fromtimestamp(float(v))
                out.append(dt.strftime("%m-%d %H:%M") if show_date else dt.strftime("%H:%M"))
            except Exception:
                out.append("")
        return out


def _normalize_values(vals: List[float]) -> Tuple[np.ndarray, float, float]:
    arr = np.array(vals, dtype=float)
    finite = arr[np.isfinite(arr)]
    if finite.size == 0:
        return arr, 0.0, 1.0
    lo = float(np.min(finite))
    hi = float(np.max(finite))
    if hi - lo < 1e-6:
        lo -= 1.0
        hi += 1.0
    norm = (arr - lo) / (hi - lo) * 100.0
    return norm, lo, hi


def _calc_range(vals: List[float], default_lo: float, default_hi: float, min_span: float, pad_ratio: float = 0.12) -> Tuple[float, float]:
    arr = np.array(vals, dtype=float)
    finite = arr[np.isfinite(arr)]
    if finite.size == 0:
        return default_lo, default_hi
    lo = float(np.min(finite))
    hi = float(np.max(finite))
    if hi - lo < min_span:
        mid = 0.5 * (lo + hi)
        lo = mid - 0.5 * min_span
        hi = mid + 0.5 * min_span
    pad = (hi - lo) * pad_ratio
    return lo - pad, hi + pad


def smooth_bridge_short_gaps(
    x: np.ndarray,
    y: np.ndarray,
    max_gap_sec: float = TRH_SMOOTH_GAP_MAX_SEC,
    num_steps: int = TRH_SMOOTH_BRIDGE_STEPS,
) -> Tuple[np.ndarray, np.ndarray]:
    """
    仅用于图表渲染层：对长度 <= max_gap_sec 的内部 NaN 缺口使用单调余弦 S 曲线平滑连接。
    - 不修改底层序列/SQLite/CSV/统计值；
    - 严格保持在两端点值区间 [min(y0, y1), max(y0, y1)] 内，无过冲；
    - 超过 max_gap_sec 的长断联或首尾开放缺口仍保留 NaN 断线。
    """
    if x.size < 2 or y.size != x.size or max_gap_sec <= 0.0:
        return x, y

    finite_idx = np.flatnonzero(np.isfinite(x) & np.isfinite(y))
    if finite_idx.size < 2:
        return x, y

    # 快速路径：若不存在需平滑连接的短缺口，直接原样返回
    has_short_gap = False
    for k in range(finite_idx.size - 1):
        a = int(finite_idx[k])
        b = int(finite_idx[k + 1])
        if b > a + 1:
            dt = float(x[b] - x[a])
            if 0.0 < dt <= max_gap_sec:
                has_short_gap = True
                break
    if not has_short_gap:
        return x, y

    steps = max(2, int(num_steps))
    u = np.linspace(0.0, 1.0, steps + 1, dtype=float)[1:-1]
    w = 0.5 * (1.0 - np.cos(np.pi * u))

    xs: List[np.ndarray] = []
    ys: List[np.ndarray] = []
    first = int(finite_idx[0])
    if first > 0:
        xs.append(x[:first])
        ys.append(y[:first])

    for k in range(finite_idx.size - 1):
        a = int(finite_idx[k])
        b = int(finite_idx[k + 1])
        xs.append(x[a : a + 1])
        ys.append(y[a : a + 1])
        if b > a + 1:
            dt = float(x[b] - x[a])
            if 0.0 < dt <= max_gap_sec:
                xs.append(x[a] + dt * u)
                ys.append(y[a] + (y[b] - y[a]) * w)
            else:
                xs.append(x[a + 1 : b])
                ys.append(y[a + 1 : b])

    last = int(finite_idx[-1])
    xs.append(x[last:])
    ys.append(y[last:])
    return np.concatenate(xs), np.concatenate(ys)


class EnvTrendChart(QWidget):
    """同图展示温度、湿度、CO2 的多纵轴/归一化交互式趋势图。"""

    range_changed = Signal(float)
    export_requested = Signal()
    normalized_changed = Signal(bool)

    DEFAULT_RANGE_HOURS = 8.0
    RANGES = [
        ("1H", 1.0),
        ("8H", 8.0),
        ("24H", 24.0),
        ("7D", 24.0 * 7),
        ("30D", 24.0 * 30),
    ]

    def __init__(
        self,
        initial_hours: float = DEFAULT_RANGE_HOURS,
        initial_normalized: bool = False,
        parent=None,
    ) -> None:
        super().__init__(parent)
        self._hours = initial_hours
        self._normalized = initial_normalized
        self._series = EnvSeries([], [], [], [])
        self._range_buttons: dict[float, QPushButton] = {}
        self._last_hover_key: Optional[Tuple] = None
        self._is_hovering: bool = False

        pg.setConfigOptions(antialias=True, background=COLOR_BG, foreground=COLOR_TEXT)

        root = QVBoxLayout(self)
        root.setContentsMargins(0, 0, 0, 0)
        root.setSpacing(8)

        # 顶部控制栏：支持窄屏自动折行（APP-11），保证所有按钮与图例在 820px 下可见且不遮挡
        self._ctrl_container = QVBoxLayout()
        self._ctrl_container.setSpacing(6)

        self._ctrl_row1 = QHBoxLayout()
        self._ctrl_row1.setSpacing(6)
        self._ctrl_row2 = QHBoxLayout()
        self._ctrl_row2.setSpacing(6)

        range_label = QLabel("时间区间：")
        range_label.setStyleSheet(f"color: {COLOR_MUTED}; font-size: 12px;")
        self._ctrl_row1.addWidget(range_label)

        for label, hrs in self.RANGES:
            btn = QPushButton(label)
            btn.setCheckable(True)
            btn.setFocusPolicy(Qt.FocusPolicy.StrongFocus)
            btn.setCursor(Qt.CursorShape.PointingHandCursor)
            btn.setFixedHeight(26)
            btn.setMinimumWidth(40)
            btn.setStyleSheet(self._range_btn_style())
            btn.clicked.connect(lambda _checked=False, h=hrs: self._select_range(h))
            self._ctrl_row1.addWidget(btn)
            self._range_buttons[hrs] = btn

        self._chk_temp = self._make_legend_check("温度 (°C)", COLOR_TEMP)
        self._chk_humi = self._make_legend_check("湿度 (%RH)", COLOR_HUMI)
        self._chk_co2 = self._make_legend_check("CO₂ (ppm)", COLOR_CO2)
        self._chk_pm25 = self._make_legend_check("PM2.5 (µg/m³)", COLOR_PM25)
        self._chk_pm10 = self._make_legend_check("PM10 (µg/m³)", COLOR_PM10, checked=False)

        self._btn_norm = QPushButton("归一化 0-100%")
        self._btn_norm.setCheckable(True)
        self._btn_norm.setChecked(self._normalized)
        self._btn_norm.setFocusPolicy(Qt.FocusPolicy.StrongFocus)
        self._btn_norm.setCursor(Qt.CursorShape.PointingHandCursor)
        self._btn_norm.setFixedHeight(26)
        self._btn_norm.setStyleSheet(self._action_btn_style())
        self._btn_norm.toggled.connect(self._on_norm_toggled)

        self._btn_export = QPushButton("导出 CSV")
        self._btn_export.setFocusPolicy(Qt.FocusPolicy.StrongFocus)
        self._btn_export.setCursor(Qt.CursorShape.PointingHandCursor)
        self._btn_export.setFixedHeight(26)
        self._btn_export.setStyleSheet(self._action_btn_style())
        self._btn_export.clicked.connect(self.export_requested.emit)

        self._ctrl_container.addLayout(self._ctrl_row1)
        self._ctrl_container.addLayout(self._ctrl_row2)
        self._toolbar_wrapped: Optional[bool] = None
        self._relayout_toolbar(wide=False)
        root.addLayout(self._ctrl_container)

        # 图表容器
        chart_frame = QFrame()
        chart_frame.setStyleSheet(
            f"QFrame {{ background: {COLOR_BG}; border: 1px solid {COLOR_BORDER}; border-radius: 10px; }}"
        )
        chart_layout = QVBoxLayout(chart_frame)
        chart_layout.setContentsMargins(6, 6, 6, 6)
        chart_layout.setSpacing(4)

        self._hover_label = QLabel("移动鼠标至曲线上方查看精确数值（离线时段自动断线，不补零）")
        self._hover_label.setTextFormat(Qt.TextFormat.RichText)
        self._hover_label.setFixedHeight(22)
        self._hover_label.setSizePolicy(QSizePolicy.Policy.Ignored, QSizePolicy.Policy.Fixed)
        self._hover_label.setStyleSheet(
            f"color: {COLOR_MUTED}; font-size: 12px; padding: 2px 6px; border: none;"
        )
        chart_layout.addWidget(self._hover_label)

        self._glw = pg.GraphicsLayoutWidget()
        self._glw.setBackground(COLOR_BG)
        self._glw.ci.layout.setContentsMargins(4, 4, 4, 4)
        self._glw.setViewportUpdateMode(QGraphicsView.ViewportUpdateMode.MinimalViewportUpdate)
        self._glw.setOptimizationFlag(QGraphicsView.OptimizationFlag.DontAdjustForAntialiasing, True)

        axis_bottom = LocalTimeAxisItem(orientation="bottom")
        self._plot: pg.PlotItem = self._glw.addPlot(row=0, col=0, axisItems={"bottom": axis_bottom})
        self._plot.setMenuEnabled(False)
        self._plot.hideButtons()
        self._plot.showGrid(x=True, y=True, alpha=0.16)
        self._plot.getViewBox().setMouseEnabled(x=False, y=False)
        self._plot.getViewBox().setMenuEnabled(False)

        # 左轴区（温湿度放左侧）：外左 = 湿度 (%RH)，内左 = 温度 (°C) 或 归一化 (%)
        self._axis_temp = self._plot.getAxis("left")
        self._axis_temp.setPen(pg.mkPen(COLOR_TEMP, width=1.2))
        self._axis_temp.setTextPen(pg.mkPen(COLOR_TEMP))
        self._axis_temp.setLabel("温度", units="°C", color=COLOR_TEMP)

        self._axis_humi = pg.AxisItem("left")
        self._axis_humi.setPen(pg.mkPen(COLOR_HUMI, width=1.2))
        self._axis_humi.setTextPen(pg.mkPen(COLOR_HUMI))
        self._axis_humi.setLabel("湿度", units="%RH", color=COLOR_HUMI)

        self._left_axes_box = pg.GraphicsLayout()
        self._left_axes_box.setContentsMargins(0, 0, 0, 0)
        self._left_axes_box.layout.setContentsMargins(0, 0, 0, 0)
        self._left_axes_box.layout.setHorizontalSpacing(4)
        self._plot.layout.removeItem(self._axis_temp)
        self._left_axes_box.addItem(self._axis_humi, row=0, col=0)
        self._left_axes_box.addItem(self._axis_temp, row=0, col=1)
        self._plot.layout.addItem(self._left_axes_box, 2, 0)

        self._vb_humi = pg.ViewBox()
        self._vb_humi.setMouseEnabled(x=False, y=False)
        self._vb_humi.setMenuEnabled(False)
        self._vb_humi.setAcceptedMouseButtons(Qt.MouseButton.NoButton)
        self._vb_humi.setAcceptHoverEvents(False)
        self._plot.scene().addItem(self._vb_humi)
        self._axis_humi.linkToView(self._vb_humi)
        self._vb_humi.setXLink(self._plot)

        # 右轴 1（内右侧）：CO2 (ppm)
        self._plot.showAxis("right")
        self._axis_co2 = self._plot.getAxis("right")
        self._axis_co2.setPen(pg.mkPen(COLOR_CO2, width=1.2))
        self._axis_co2.setTextPen(pg.mkPen(COLOR_CO2))
        self._axis_co2.setLabel("CO₂", units="ppm", color=COLOR_CO2)

        self._vb_co2 = pg.ViewBox()
        self._vb_co2.setMouseEnabled(x=False, y=False)
        self._vb_co2.setMenuEnabled(False)
        self._vb_co2.setAcceptedMouseButtons(Qt.MouseButton.NoButton)
        self._vb_co2.setAcceptHoverEvents(False)
        self._plot.scene().addItem(self._vb_co2)
        self._axis_co2.linkToView(self._vb_co2)
        self._vb_co2.setXLink(self._plot)

        # 右轴 2（外右侧）：PM2.5 / PM10 共用纵轴 (µg/m³)
        self._axis_pm = pg.AxisItem("right")
        self._axis_pm.setPen(pg.mkPen(COLOR_PM25, width=1.2))
        self._axis_pm.setTextPen(pg.mkPen(COLOR_PM25))
        self._axis_pm.setLabel("PM", units="µg/m³", color=COLOR_PM25)
        self._plot.layout.addItem(self._axis_pm, 2, 3)

        self._vb_pm = pg.ViewBox()
        self._vb_pm.setMouseEnabled(x=False, y=False)
        self._vb_pm.setMenuEnabled(False)
        self._vb_pm.setAcceptedMouseButtons(Qt.MouseButton.NoButton)
        self._vb_pm.setAcceptHoverEvents(False)
        self._plot.scene().addItem(self._vb_pm)
        self._axis_pm.linkToView(self._vb_pm)
        self._vb_pm.setXLink(self._plot)

        # 精简非交互坐标轴的悬停事件，减少高频鼠标移动时的场景命中遍历
        for ax in (axis_bottom, self._axis_temp, self._axis_humi, self._axis_co2, self._axis_pm):
            ax.setAcceptHoverEvents(False)
            ax.setAcceptedMouseButtons(Qt.MouseButton.NoButton)

        # 五条折线（connect="finite" 保证 NaN 自动断线不补零；开启裁剪、峰值降采样与设备坐标缓存防悬停全量重绘）
        self._curve_temp = pg.PlotDataItem(
            pen=pg.mkPen(COLOR_TEMP, width=CURVE_LINE_WIDTH, cosmetic=True),
            connect="finite",
            skipFiniteCheck=False,
        )
        self._curve_humi = pg.PlotDataItem(
            pen=pg.mkPen(COLOR_HUMI, width=CURVE_LINE_WIDTH, cosmetic=True),
            connect="finite",
            skipFiniteCheck=False,
        )
        self._curve_co2 = pg.PlotDataItem(
            pen=pg.mkPen(COLOR_CO2, width=CURVE_LINE_WIDTH, cosmetic=True),
            connect="finite",
            skipFiniteCheck=False,
        )
        self._curve_pm25 = pg.PlotDataItem(
            pen=pg.mkPen(COLOR_PM25, width=CURVE_LINE_WIDTH, cosmetic=True),
            connect="finite",
            skipFiniteCheck=False,
        )
        self._curve_pm10 = pg.PlotDataItem(
            pen=pg.mkPen(COLOR_PM10, width=CURVE_LINE_WIDTH, cosmetic=True),
            connect="finite",
            skipFiniteCheck=False,
        )
        self._plot.addItem(self._curve_temp)
        self._vb_humi.addItem(self._curve_humi)
        self._vb_co2.addItem(self._curve_co2)
        self._vb_pm.addItem(self._curve_pm25)
        self._vb_pm.addItem(self._curve_pm10)

        # 归一化模式下复用的额外曲线（放在主 ViewBox 上）
        self._curve_humi_norm = pg.PlotDataItem(
            pen=pg.mkPen(COLOR_HUMI, width=CURVE_LINE_WIDTH, cosmetic=True),
            connect="finite",
            skipFiniteCheck=False,
        )
        self._curve_co2_norm = pg.PlotDataItem(
            pen=pg.mkPen(COLOR_CO2, width=CURVE_LINE_WIDTH, cosmetic=True),
            connect="finite",
            skipFiniteCheck=False,
        )
        self._curve_pm25_norm = pg.PlotDataItem(
            pen=pg.mkPen(COLOR_PM25, width=CURVE_LINE_WIDTH, cosmetic=True),
            connect="finite",
            skipFiniteCheck=False,
        )
        self._curve_pm10_norm = pg.PlotDataItem(
            pen=pg.mkPen(COLOR_PM10, width=CURVE_LINE_WIDTH, cosmetic=True),
            connect="finite",
            skipFiniteCheck=False,
        )
        self._plot.addItem(self._curve_humi_norm)
        self._plot.addItem(self._curve_co2_norm)
        self._plot.addItem(self._curve_pm25_norm)
        self._plot.addItem(self._curve_pm10_norm)

        for curve_item in (
            self._curve_temp,
            self._curve_humi,
            self._curve_co2,
            self._curve_pm25,
            self._curve_pm10,
            self._curve_humi_norm,
            self._curve_co2_norm,
            self._curve_pm25_norm,
            self._curve_pm10_norm,
        ):
            curve_item.setClipToView(True)
            curve_item.setDownsampling(auto=True, method="peak")
            curve_item.setAcceptHoverEvents(False)
            curve_item.setAcceptedMouseButtons(Qt.MouseButton.NoButton)
            curve_item.curve.setAcceptHoverEvents(False)
            curve_item.curve.setAcceptedMouseButtons(Qt.MouseButton.NoButton)
            curve_item.curve.setCacheMode(QGraphicsItem.CacheMode.DeviceCoordinateCache)

        # 垂直十字准星线
        self._vline = pg.InfiniteLine(
            angle=90,
            movable=False,
            pen=pg.mkPen("#94A3B8", width=1, style=Qt.PenStyle.DashLine, cosmetic=True),
        )
        self._vline.setAcceptHoverEvents(False)
        self._vline.setAcceptedMouseButtons(Qt.MouseButton.NoButton)
        self._vline.hide()
        self._plot.addItem(self._vline, ignoreBounds=True)

        self._plot.vb.sigResized.connect(self._sync_views)
        self._mouse_proxy = pg.SignalProxy(
            self._plot.scene().sigMouseMoved,
            rateLimit=30,
            slot=self._on_mouse_moved,
        )

        chart_layout.addWidget(self._glw, 1)

        # 底部统计摘要
        self._stats_label = QLabel("当前区间尚无采样数据，等待设备 0x83 上报...")
        self._stats_label.setSizePolicy(QSizePolicy.Policy.Ignored, QSizePolicy.Policy.Fixed)
        self._stats_label.setFixedHeight(20)
        self._stats_label.setStyleSheet(f"color: {COLOR_MUTED}; font-size: 11px; padding: 0 6px; border: none;")
        chart_layout.addWidget(self._stats_label)

        root.addWidget(chart_frame, 1)

        self._sync_range_buttons()
        self._apply_axis_mode()

    @staticmethod
    def _range_btn_style() -> str:
        return (
            f"QPushButton {{ background: {COLOR_PANEL}; color: {COLOR_MUTED}; "
            f"border: 1px solid {COLOR_BORDER}; border-radius: 6px; font-size: 12px; padding: 0 8px; }}"
            f"QPushButton:hover {{ color: {COLOR_TEXT}; border-color: #64748B; }}"
            f"QPushButton:checked {{ background: #2563EB; color: #FFFFFF; border-color: #3B82F6; font-weight: 600; }}"
        )

    @staticmethod
    def _action_btn_style() -> str:
        return (
            f"QPushButton {{ background: {COLOR_PANEL}; color: {COLOR_TEXT}; "
            f"border: 1px solid {COLOR_BORDER}; border-radius: 6px; font-size: 12px; padding: 0 10px; }}"
            f"QPushButton:hover {{ border-color: #64748B; background: #263449; }}"
            f"QPushButton:checked {{ background: #0F766E; color: #FFFFFF; border-color: #14B8A6; }}"
        )

    def _make_legend_check(self, text: str, color: str, *, checked: bool = True) -> QCheckBox:
        chk = QCheckBox(text)
        chk.setChecked(checked)
        chk.setCursor(Qt.CursorShape.PointingHandCursor)
        chk.setStyleSheet(
            f"QCheckBox {{ color: {color}; font-size: 12px; font-weight: 600; spacing: 5px; }}"
        )
        chk.toggled.connect(self._update_curve_visibility)
        return chk

    def _sync_range_buttons(self) -> None:
        matched = False
        for hrs, btn in self._range_buttons.items():
            is_cur = abs(hrs - self._hours) < 1e-3
            btn.setChecked(is_cur)
            if is_cur:
                matched = True
        if not matched and self.DEFAULT_RANGE_HOURS in self._range_buttons:
            self._hours = self.DEFAULT_RANGE_HOURS
            self._range_buttons[self.DEFAULT_RANGE_HOURS].setChecked(True)

    DEFAULT_HOVER_HINT = "移动鼠标至曲线上方查看精确数值（离线时段自动断线，不补零）"

    def _select_range(self, hours: float) -> None:
        self._hours = hours
        self._sync_range_buttons()
        self.clear_hover()
        self.range_changed.emit(hours)

    def clear_hover(self) -> None:
        """清除悬停准星与读数（切换区间、无数据或鼠标离开时调用）。"""
        self._is_hovering = False
        self._last_hover_key = None
        if self._vline.isVisible():
            self._vline.hide()
        self._hover_label.setText(self.DEFAULT_HOVER_HINT)

    def _relayout_toolbar(self, wide: bool) -> None:
        want_wrapped = not wide
        if self._toolbar_wrapped == want_wrapped:
            return
        self._toolbar_wrapped = want_wrapped
        # 从两行中移除动态控件与伸缩项
        for w in (
            self._chk_temp,
            self._chk_humi,
            self._chk_co2,
            self._chk_pm25,
            self._chk_pm10,
            self._btn_norm,
            self._btn_export,
        ):
            self._ctrl_row1.removeWidget(w)
            self._ctrl_row2.removeWidget(w)
        # 清理行尾伸缩项
        for lay in (self._ctrl_row1, self._ctrl_row2):
            for i in range(lay.count() - 1, -1, -1):
                item = lay.itemAt(i)
                if item is not None and item.spacerItem() is not None:
                    lay.takeAt(i)
        if wide:
            self._ctrl_row1.addSpacing(8)
            self._ctrl_row1.addWidget(self._chk_temp)
            self._ctrl_row1.addWidget(self._chk_humi)
            self._ctrl_row1.addWidget(self._chk_co2)
            self._ctrl_row1.addWidget(self._chk_pm25)
            self._ctrl_row1.addWidget(self._chk_pm10)
            self._ctrl_row1.addStretch(1)
            self._ctrl_row1.addWidget(self._btn_norm)
            self._ctrl_row1.addWidget(self._btn_export)
        else:
            self._ctrl_row1.addStretch(1)
            self._ctrl_row1.addWidget(self._btn_norm)
            self._ctrl_row1.addWidget(self._btn_export)
            self._ctrl_row2.addWidget(self._chk_temp)
            self._ctrl_row2.addWidget(self._chk_humi)
            self._ctrl_row2.addWidget(self._chk_co2)
            self._ctrl_row2.addWidget(self._chk_pm25)
            self._ctrl_row2.addWidget(self._chk_pm10)
            self._ctrl_row2.addStretch(1)

    def resizeEvent(self, event) -> None:
        super().resizeEvent(event)
        self._relayout_toolbar(wide=(self.width() >= 1120))

    def set_export_busy(self, busy: bool) -> None:
        self._btn_export.setText("取消导出" if busy else "导出 CSV")

    def leaveEvent(self, event) -> None:
        super().leaveEvent(event)
        self.clear_hover()

    @property
    def current_hours(self) -> float:
        return self._hours

    @property
    def is_hovering(self) -> bool:
        return self._is_hovering

    def _on_norm_toggled(self, checked: bool) -> None:
        self._normalized = bool(checked)
        self._apply_axis_mode()
        self._redraw_series()
        self.normalized_changed.emit(self._normalized)

    def _apply_axis_mode(self) -> None:
        if self._normalized:
            self._axis_temp.setPen(pg.mkPen(COLOR_MUTED, width=1.2))
            self._axis_temp.setTextPen(pg.mkPen(COLOR_TEXT))
            self._axis_temp.setLabel("归一化刻度", units="%", color=COLOR_TEXT)
            self._axis_humi.setVisible(False)
            self._axis_co2.setVisible(False)
            self._axis_pm.setVisible(False)
            self._vb_humi.setVisible(False)
            self._vb_co2.setVisible(False)
            self._vb_pm.setVisible(False)
            self._curve_humi.setVisible(False)
            self._curve_co2.setVisible(False)
            self._curve_pm25.setVisible(False)
            self._curve_pm10.setVisible(False)
            self._curve_humi_norm.setVisible(self._chk_humi.isChecked())
            self._curve_co2_norm.setVisible(self._chk_co2.isChecked())
            self._curve_pm25_norm.setVisible(self._chk_pm25.isChecked())
            self._curve_pm10_norm.setVisible(self._chk_pm10.isChecked())
            self._plot.setYRange(-4, 104, padding=0)
        else:
            self._axis_temp.setPen(pg.mkPen(COLOR_TEMP, width=1.2))
            self._axis_temp.setTextPen(pg.mkPen(COLOR_TEMP))
            self._axis_temp.setLabel("温度", units="°C", color=COLOR_TEMP)
            self._axis_humi.setVisible(True)
            self._axis_co2.setVisible(True)
            show_pm_axis = self._chk_pm25.isChecked() or self._chk_pm10.isChecked()
            self._axis_pm.setVisible(show_pm_axis)
            self._vb_humi.setVisible(True)
            self._vb_co2.setVisible(True)
            self._vb_pm.setVisible(show_pm_axis)
            self._curve_humi_norm.setVisible(False)
            self._curve_co2_norm.setVisible(False)
            self._curve_pm25_norm.setVisible(False)
            self._curve_pm10_norm.setVisible(False)
            self._curve_humi.setVisible(self._chk_humi.isChecked())
            self._curve_co2.setVisible(self._chk_co2.isChecked())
            self._curve_pm25.setVisible(self._chk_pm25.isChecked())
            self._curve_pm10.setVisible(self._chk_pm10.isChecked())
        self._update_curve_visibility()
        self._sync_views()

    def _update_curve_visibility(self) -> None:
        show_t = self._chk_temp.isChecked()
        show_h = self._chk_humi.isChecked()
        show_c = self._chk_co2.isChecked()
        show_p25 = self._chk_pm25.isChecked()
        show_p10 = self._chk_pm10.isChecked()
        self._curve_temp.setVisible(show_t)
        if self._normalized:
            self._curve_humi_norm.setVisible(show_h)
            self._curve_co2_norm.setVisible(show_c)
            self._curve_pm25_norm.setVisible(show_p25)
            self._curve_pm10_norm.setVisible(show_p10)
        else:
            self._curve_humi.setVisible(show_h)
            self._curve_co2.setVisible(show_c)
            self._curve_pm25.setVisible(show_p25)
            self._curve_pm10.setVisible(show_p10)
            show_pm_axis = show_p25 or show_p10
            self._axis_pm.setVisible(show_pm_axis)
            self._vb_pm.setVisible(show_pm_axis)

    def _sync_views(self) -> None:
        rect = self._plot.vb.sceneBoundingRect()
        self._vb_humi.setGeometry(rect)
        self._vb_co2.setGeometry(rect)
        self._vb_pm.setGeometry(rect)
        self._vb_humi.linkedViewChanged(self._plot.vb, self._vb_humi.XAxis)
        self._vb_co2.linkedViewChanged(self._plot.vb, self._vb_co2.XAxis)
        self._vb_pm.linkedViewChanged(self._plot.vb, self._vb_pm.XAxis)

    def set_series(self, series: EnvSeries, window_end_ts: Optional[float] = None) -> None:
        self._series = series
        self._window_end_ts = window_end_ts
        self._redraw_series()

    def _redraw_series(self) -> None:
        self._last_hover_key = None
        s = self._series
        if not s.timestamps:
            empty = np.array([], dtype=float)
            for c in (
                self._curve_temp,
                self._curve_humi,
                self._curve_co2,
                self._curve_pm25,
                self._curve_pm10,
                self._curve_humi_norm,
                self._curve_co2_norm,
                self._curve_pm25_norm,
                self._curve_pm10_norm,
            ):
                c.setData(empty, empty)
            self.clear_hover()
            self._stats_label.setText("当前区间尚无采样数据，等待设备 0x83 上报...")
            return

        x = np.array(s.timestamps, dtype=float)
        n_pts = len(s.timestamps)
        pm25_vals = s.pm25_ug if len(s.pm25_ug) == n_pts else [float("nan")] * n_pts
        pm10_vals = s.pm10_ug if len(s.pm10_ug) == n_pts else [float("nan")] * n_pts

        if self._normalized:
            t_y, t_lo, t_hi = _normalize_values(s.temp_c)
            h_y, h_lo, h_hi = _normalize_values(s.humi_rh)
            c_y, c_lo, c_hi = _normalize_values(s.co2_ppm)
            p25_y, _, _ = _normalize_values(pm25_vals)
            p10_y, _, _ = _normalize_values(pm10_vals)
            t_plot_x, t_plot_y = smooth_bridge_short_gaps(x, t_y, TRH_SMOOTH_GAP_MAX_SEC)
            h_plot_x, h_plot_y = smooth_bridge_short_gaps(x, h_y, TRH_SMOOTH_GAP_MAX_SEC)
            c_plot_x, c_plot_y = smooth_bridge_short_gaps(x, c_y, CO2_SMOOTH_GAP_MAX_SEC)
            p25_plot_x, p25_plot_y = smooth_bridge_short_gaps(x, p25_y, PM_SMOOTH_GAP_MAX_SEC)
            p10_plot_x, p10_plot_y = smooth_bridge_short_gaps(x, p10_y, PM_SMOOTH_GAP_MAX_SEC)
            self._curve_temp.setData(t_plot_x, t_plot_y)
            self._curve_humi_norm.setData(h_plot_x, h_plot_y)
            self._curve_co2_norm.setData(c_plot_x, c_plot_y)
            self._curve_pm25_norm.setData(p25_plot_x, p25_plot_y)
            self._curve_pm10_norm.setData(p10_plot_x, p10_plot_y)
            self._plot.setYRange(-4, 104, padding=0)
        else:
            t_arr = np.array(s.temp_c, dtype=float)
            h_arr = np.array(s.humi_rh, dtype=float)
            c_arr = np.array(s.co2_ppm, dtype=float)
            p25_arr = np.array(pm25_vals, dtype=float)
            p10_arr = np.array(pm10_vals, dtype=float)
            t_plot_x, t_plot_y = smooth_bridge_short_gaps(x, t_arr, TRH_SMOOTH_GAP_MAX_SEC)
            h_plot_x, h_plot_y = smooth_bridge_short_gaps(x, h_arr, TRH_SMOOTH_GAP_MAX_SEC)
            c_plot_x, c_plot_y = smooth_bridge_short_gaps(x, c_arr, CO2_SMOOTH_GAP_MAX_SEC)
            p25_plot_x, p25_plot_y = smooth_bridge_short_gaps(x, p25_arr, PM_SMOOTH_GAP_MAX_SEC)
            p10_plot_x, p10_plot_y = smooth_bridge_short_gaps(x, p10_arr, PM_SMOOTH_GAP_MAX_SEC)
            self._curve_temp.setData(t_plot_x, t_plot_y)
            self._curve_humi.setData(h_plot_x, h_plot_y)
            self._curve_co2.setData(c_plot_x, c_plot_y)
            self._curve_pm25.setData(p25_plot_x, p25_plot_y)
            self._curve_pm10.setData(p10_plot_x, p10_plot_y)

            t_lo, t_hi = _calc_range(s.temp_c, 15.0, 32.0, min_span=4.0)
            h_lo, h_hi = _calc_range(s.humi_rh, 20.0, 80.0, min_span=10.0)
            h_lo = max(0.0, h_lo)
            h_hi = min(100.0, h_hi)
            c_lo, c_hi = _calc_range(s.co2_ppm, 400.0, 1200.0, min_span=200.0)
            c_lo = max(350.0, c_lo)
            pm_lo, pm_hi = _calc_range(pm25_vals + pm10_vals, 0.0, 100.0, min_span=20.0)
            pm_lo = max(0.0, pm_lo)

            self._plot.setYRange(t_lo, t_hi, padding=0)
            self._vb_humi.setYRange(h_lo, h_hi, padding=0)
            self._vb_co2.setYRange(c_lo, c_hi, padding=0)
            self._vb_pm.setYRange(pm_lo, pm_hi, padding=0)

        end_ts = getattr(self, "_window_end_ts", None)
        if end_ts is None:
            end_ts = float(x[-1])
        start_ts = end_ts - self._hours * 3600.0
        # 若已有数据不足整窗口，仍保持窗口右缘对齐当前时间，左侧留空便于直观看到 24h 时间轴
        self._plot.setXRange(start_ts, end_ts + max(10.0, self._hours * 36.0), padding=0)
        self._sync_views()
        self._update_stats_footer()

    def _update_stats_footer(self) -> None:
        s = self._series
        if s.bucket_sec > 0:
            parts = [
                f"有效桶数：{s.raw_count}",
                f"每 {s.bucket_sec // 60} 分钟一组（桶均值统计）",
            ]
        else:
            parts = [f"有效点数：{s.raw_count}（图上点统计）"]

        def _fmt_stat(vals: List[float], label: str, unit: str, fmt: str) -> Optional[str]:
            clean = [v for v in vals if is_finite(v)]
            if not clean:
                return None
            return f"{label} {fmt.format(min(clean))}~{fmt.format(max(clean))}{unit} (均 {fmt.format(sum(clean)/len(clean))})"

        for stat in (
            _fmt_stat(s.temp_c, "温度", "°C", "{:.1f}"),
            _fmt_stat(s.humi_rh, "湿度", "%", "{:.1f}"),
            _fmt_stat(s.co2_ppm, "CO₂", "ppm", "{:.0f}"),
            _fmt_stat(s.pm25_ug, "PM2.5", "µg/m³", "{:.0f}"),
            _fmt_stat(s.pm10_ug, "PM10", "µg/m³", "{:.0f}"),
        ):
            if stat:
                parts.append(stat)
        self._stats_label.setText("   |   ".join(parts))

    def _is_gap_index(self, idx: int) -> bool:
        s = self._series
        if idx < len(s.is_gap_marker):
            return bool(s.is_gap_marker[idx])
        p25_ok = idx < len(s.pm25_ug) and is_finite(s.pm25_ug[idx])
        p10_ok = idx < len(s.pm10_ug) and is_finite(s.pm10_ug[idx])
        return (
            not is_finite(s.temp_c[idx])
            and not is_finite(s.humi_rh[idx])
            and not is_finite(s.co2_ppm[idx])
            and not p25_ok
            and not p10_ok
        )

    def _point_width(self, idx: int) -> int:
        s = self._series
        if idx < len(s.bucket_widths) and s.bucket_widths[idx] >= 0:
            return int(s.bucket_widths[idx])
        return max(0, int(s.bucket_sec))

    def _find_hover_target(self, x_val: float, px_to_sec: float) -> Optional[int]:
        """基于有效区间、缺口边界、实际采样粒度与像素距离定位悬停样本；缺口或越界返回 None。"""
        ts_list = self._series.timestamps
        n = len(ts_list)
        if n == 0:
            return None

        idx = bisect.bisect_left(ts_list, x_val)

        # 收集左右相邻的有效点（不跨过缺口标记吸附到远处样本）
        candidates: List[int] = []
        if idx > 0 and not self._is_gap_index(idx - 1):
            candidates.append(idx - 1)
        if idx < n and not self._is_gap_index(idx):
            candidates.append(idx)

        if not candidates:
            return None

        best_idx: Optional[int] = None
        best_dist = float("inf")

        for c in candidates:
            pt_start = ts_list[c]
            bw = self._point_width(c)
            pt_end = pt_start + bw
            if pt_start <= x_val <= pt_end:
                # 光标严格落在当前桶覆盖区间内
                dist = 0.0
                max_tol = 0.0
            else:
                dist = min(abs(x_val - pt_start), abs(x_val - pt_end))
                if bw > 0:
                    # 聚合桶/冷桶：外部吸附不超过半个桶宽，且受像素距离约束
                    max_tol = min(bw * 0.5, max(10.0, px_to_sec * 8.0))
                else:
                    # 5s 原始点：外部吸附严格不超过 15s（绝不跨缺口吸附）
                    max_tol = min(15.0, max(5.0, px_to_sec * 8.0))

            if dist <= max_tol and dist < best_dist:
                best_dist = dist
                best_idx = c

        return best_idx

    def hover_at_timestamp(self, x_val: float, px_to_sec: float = 1.0) -> str:
        """根据给定时间戳更新准星与悬停文案并返回最终文本（便于单测与事件复用）。"""
        if not self._series.timestamps:
            self.clear_hover()
            return self._hover_label.text()

        self._is_hovering = True
        nearest = self._find_hover_target(x_val, px_to_sec)

        if nearest is None:
            gap_sec = int(round(x_val))
            hover_key = ("gap", gap_sec)
            if hover_key != self._last_hover_key:
                self._last_hover_key = hover_key
                self._vline.setPos(x_val)
                if not self._vline.isVisible():
                    self._vline.show()
                try:
                    t_str = datetime.datetime.fromtimestamp(x_val).strftime("%Y-%m-%d %H:%M:%S")
                except Exception:
                    t_str = "--"
                self._hover_label.setText(f"时间 {t_str}   |   无采样数据（离线缺口）")
            return self._hover_label.text()

        snap_ts = self._series.timestamps[nearest]
        hover_key = ("pt", nearest, snap_ts, self._normalized)
        if hover_key == self._last_hover_key:
            return self._hover_label.text()
        self._last_hover_key = hover_key

        self._vline.setPos(snap_ts)
        if not self._vline.isVisible():
            self._vline.show()

        bw = self._point_width(nearest)
        dt_start = datetime.datetime.fromtimestamp(snap_ts)
        if bw > 0:
            dt_end = datetime.datetime.fromtimestamp(snap_ts + bw)
            dt_str = f"{dt_start.strftime('%Y-%m-%d %H:%M')}–{dt_end.strftime('%H:%M')}"
        else:
            dt_str = dt_start.strftime("%Y-%m-%d %H:%M:%S")

        t_v = self._series.temp_c[nearest]
        h_v = self._series.humi_rh[nearest]
        c_v = self._series.co2_ppm[nearest]
        p25_v = self._series.pm25_ug[nearest] if nearest < len(self._series.pm25_ug) else float("nan")
        p10_v = self._series.pm10_ug[nearest] if nearest < len(self._series.pm10_ug) else float("nan")

        t_txt = f"{t_v:.1f} °C" if is_finite(t_v) else "--"
        h_txt = f"{h_v:.1f} %RH" if is_finite(h_v) else "--"
        c_txt = f"{int(round(c_v))} ppm" if is_finite(c_v) else "--"
        p25_txt = f"{int(round(p25_v))} µg/m³" if is_finite(p25_v) else "--"
        p10_txt = f"{int(round(p10_v))} µg/m³" if is_finite(p10_v) else "--"

        cov_part = ""
        exp_min = self._series.expected_minutes
        if exp_min > 1 and (
            nearest < len(self._series.valid_minutes_co2)
            or nearest < len(self._series.valid_minutes_pm)
        ):
            max_vm = max(
                self._series.valid_minutes_temp[nearest] if nearest < len(self._series.valid_minutes_temp) else 0,
                self._series.valid_minutes_humi[nearest] if nearest < len(self._series.valid_minutes_humi) else 0,
                self._series.valid_minutes_co2[nearest] if nearest < len(self._series.valid_minutes_co2) else 0,
                self._series.valid_minutes_pm[nearest] if nearest < len(self._series.valid_minutes_pm) else 0,
            )
            if 0 < max_vm < exp_min:
                cov_part = f"&nbsp;&nbsp;&nbsp;<span style='color:{COLOR_MUTED};'>有效 {max_vm}/{exp_min} 分钟</span>"

        mode_tag = " [归一化]" if self._normalized else ""
        text = (
            f"<b>{dt_str}</b>{mode_tag}"
            f"&nbsp;&nbsp;&nbsp;<span style='color:{COLOR_TEMP};'>温度：{t_txt}</span>"
            f"&nbsp;&nbsp;&nbsp;<span style='color:{COLOR_HUMI};'>湿度：{h_txt}</span>"
            f"&nbsp;&nbsp;&nbsp;<span style='color:{COLOR_CO2};'>CO₂：{c_txt}</span>"
            f"&nbsp;&nbsp;&nbsp;<span style='color:{COLOR_PM25};'>PM2.5：{p25_txt}</span>"
            f"&nbsp;&nbsp;&nbsp;<span style='color:{COLOR_PM10};'>PM10：{p10_txt}</span>"
            f"{cov_part}"
        )
        self._hover_label.setText(text)
        return text

    def _on_mouse_moved(self, evt) -> None:
        if not self._series.timestamps:
            self.clear_hover()
            return
        pos = evt[0]
        rect = self._plot.vb.sceneBoundingRect()
        if not rect.contains(pos):
            self.clear_hover()
            return

        mouse_pt = self._plot.vb.mapSceneToView(pos)
        x_val = float(mouse_pt.x())
        view_range = self._plot.vb.viewRange()[0]
        px_w = max(1.0, float(rect.width()))
        px_to_sec = abs(float(view_range[1]) - float(view_range[0])) / px_w
        self.hover_at_timestamp(x_val, px_to_sec=px_to_sec)
