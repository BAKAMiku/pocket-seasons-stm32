"""
APP-03 & APP-09 单元测试：
  - APP-03: 固定起点 1800000000，首分钟 12 个 600 ppm 原始点 + 次分钟 1 个 1200 ppm 冷桶，
            正序/逆序/重复写入下 300s 桶均为 900 ppm 且 CO2 覆盖 2/5 分钟；
            缺单通道独立求均值、保留合法 0°C、整桶缺失产生 NaN、原始点与冷桶重叠不双计、CSV 明细不改写。
  - APP-09: 24H 20 分钟缺口内第 3 分钟指向提示无采样；30D 最后有效桶结束后 2 小时不吸附；
            空区间清除旧读数；冷桶范围与部分通道空、合法零值、归一化模式原始单位均正确。
"""

from __future__ import annotations

import math
import os
import tempfile
import unittest
from pathlib import Path

os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")

from PySide6.QtWidgets import QApplication

from app_config import AppConfig
from desktop_app.env_chart import (
    CURVE_LINE_WIDTH,
    TRH_SMOOTH_GAP_MAX_SEC,
    EnvTrendChart,
    smooth_bridge_short_gaps,
)
from desktop_app.main_window import MainWindow
from env_store import EnvStore, unix_to_local2000
from protocol import EnvBacklogRecord, EnvSyncTier, EnvTelemetry


def _make_tel(
    co2: int | None = 600,
    temp_c: float | None = 22.0,
    humi_rh: float | None = 50.0,
    pm25: int | None = None,
    pm10: int | None = None,
) -> EnvTelemetry:
    co2_v = co2 is not None
    trh_v = temp_c is not None and humi_rh is not None
    pm_v = pm25 is not None or pm10 is not None
    status = (0x01 if pm_v else 0) | (0x02 if co2_v else 0) | (0x04 if trh_v else 0)
    return EnvTelemetry(
        ver=1,
        status=status,
        pm_valid=pm_v,
        co2_valid=co2_v,
        trh_valid=trh_v,
        is_demo=False,
        pm25=pm25,
        pm10=pm10,
        co2_ppm=co2,
        temp_c=temp_c,
        humi_rh=humi_rh,
    )


def _make_cold_rec(
    ts_unix: int,
    co2: int | None = 1200,
    temp_c: float | None = 24.0,
    humi_rh: float | None = 60.0,
    tz_offset: int = 8 * 3600,
) -> EnvBacklogRecord:
    co2_v = co2 is not None
    trh_v = temp_c is not None and humi_rh is not None
    status = (0x02 if co2_v else 0) | (0x04 if trh_v else 0)
    return EnvBacklogRecord(
        ts2000=unix_to_local2000(ts_unix, tz_offset),
        seq=1,
        pm25=None,
        pm10=None,
        co2_ppm=co2,
        temp_c=temp_c,
        humi_rh=humi_rh,
        status=status,
        rec_flags=0x03,
        pm_valid=False,
        co2_valid=co2_v,
        trh_valid=trh_v,
        is_demo=False,
        ts_valid=True,
        is_agg=True,
    )


class TestApp03AndApp09(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls._app = QApplication.instance() or QApplication([])

    def _run_weighted_scenario(self, order: str) -> None:
        base = 1800000000  # 整 300s 边界 (1800000000 % 300 == 0)
        tz = 8 * 3600
        with tempfile.TemporaryDirectory() as td:
            store = EnvStore(Path(td) / "env.db")
            try:
                raw_ts = [base + i * 5 for i in range(12)]
                cold_min1 = _make_cold_rec(base + 60, co2=1200, temp_c=0.0, humi_rh=40.0, tz_offset=tz)
                # 同分钟冷桶与原始点重叠，绝不双计
                cold_min0_overlap = _make_cold_rec(base, co2=9999, temp_c=99.0, humi_rh=99.0, tz_offset=tz)

                if order == "forward":
                    for ts in raw_ts:
                        store.insert_telemetry(_make_tel(co2=600, temp_c=20.0, humi_rh=60.0), ts=ts)
                    store.insert_backlog_batch(
                        EnvSyncTier.COLD, [cold_min0_overlap, cold_min1], tz_offset_sec=tz, now_ts=base + 300
                    )
                elif order == "reverse":
                    store.insert_backlog_batch(
                        EnvSyncTier.COLD, [cold_min1, cold_min0_overlap], tz_offset_sec=tz, now_ts=base + 300
                    )
                    for ts in reversed(raw_ts):
                        store.insert_telemetry(_make_tel(co2=600, temp_c=20.0, humi_rh=60.0), ts=ts)
                else:  # duplicate
                    for _ in range(2):
                        for ts in raw_ts:
                            store.insert_telemetry(_make_tel(co2=600, temp_c=20.0, humi_rh=60.0), ts=ts)
                        store.insert_backlog_batch(
                            EnvSyncTier.COLD, [cold_min0_overlap, cold_min1], tz_offset_sec=tz, now_ts=base + 300
                        )

                # 60s 查询 -> [600, 1200]
                s60 = store.query_range(base, base + 299, bucket_sec=60)
                self.assertEqual(len(s60.co2_ppm), 2)
                self.assertAlmostEqual(s60.co2_ppm[0], 600.0, places=3)
                self.assertAlmostEqual(s60.co2_ppm[1], 1200.0, places=3)

                # 300s 查询 -> 等权分钟均值 (600 + 1200)/2 = 900.0, 温度 (20 + 0)/2 = 10.0, 覆盖 2/5 分钟
                s300 = store.query_range(base, base + 299, bucket_sec=300)
                self.assertEqual(len(s300.co2_ppm), 1)
                self.assertAlmostEqual(s300.co2_ppm[0], 900.0, places=3)
                self.assertAlmostEqual(s300.temp_c[0], 10.0, places=3)
                self.assertEqual(s300.valid_minutes_co2[0], 2)
                self.assertEqual(s300.expected_minutes, 5)

                # CSV 导出保持合并明细（12 原始点 + 1 非重叠冷桶 = 13 行），不以 300s 均值覆盖原始记录
                csv_path = Path(td) / "out.csv"
                cnt = store.export_csv(csv_path, start_ts=base, end_ts=base + 299)
                self.assertEqual(cnt, 13)
            finally:
                store.close()

    def test_app03_equal_weight_forward_reverse_duplicate(self) -> None:
        for order in ("forward", "reverse", "duplicate"):
            with self.subTest(order=order):
                self._run_weighted_scenario(order)

    def test_app03_partial_channel_and_whole_bucket_gap(self) -> None:
        base = 1800000000
        with tempfile.TemporaryDirectory() as td:
            store = EnvStore(Path(td) / "env.db")
            try:
                # 桶 0: 分钟 0 只有温度 0.0°C，分钟 1 只有 CO2 800 ppm
                store.insert_telemetry(_make_tel(co2=None, temp_c=0.0, humi_rh=50.0), ts=base + 5)
                store.insert_telemetry(_make_tel(co2=800, temp_c=None, humi_rh=None), ts=base + 65)
                # 跳过桶 1 (base+300..599)，在桶 2 (base+600) 写入
                store.insert_telemetry(_make_tel(co2=900, temp_c=20.0, humi_rh=55.0), ts=base + 605)

                s300 = store.query_range(base, base + 899, bucket_sec=300)
                # 应该有 3 个元素：桶 0、NaN 缺口标记、桶 2
                self.assertEqual(len(s300.timestamps), 3)
                self.assertAlmostEqual(s300.temp_c[0], 0.0, places=3)
                self.assertAlmostEqual(s300.co2_ppm[0], 800.0, places=3)
                self.assertEqual(s300.valid_minutes_temp[0], 1)
                self.assertEqual(s300.valid_minutes_co2[0], 1)
                self.assertTrue(s300.is_gap_marker[1])
                self.assertTrue(math.isnan(s300.co2_ppm[1]))
                self.assertAlmostEqual(s300.co2_ppm[2], 900.0, places=3)
            finally:
                store.close()

    def test_app09_gap_hover_24h_and_30d_and_empty_clear(self) -> None:
        base = 1800000000
        tz = 8 * 3600
        with tempfile.TemporaryDirectory() as td:
            store = EnvStore(Path(td) / "env.db")
            try:
                # 24H 构造 20 分钟缺口：base..base+60 有 5s 点，base+1260..base+1320 有 5s 点
                for i in range(12):
                    store.insert_telemetry(_make_tel(co2=600, temp_c=0.0, humi_rh=50.0), ts=base + i * 5)
                for i in range(12):
                    store.insert_telemetry(_make_tel(co2=700, temp_c=22.0, humi_rh=52.0), ts=base + 1260 + i * 5)

                chart = EnvTrendChart(initial_hours=24.0, initial_normalized=False)
                s24 = store.query_range(base - 3600, base + 2000, bucket_sec=0)
                chart.set_series(s24, window_end_ts=float(base + 2000))

                # 缺口内第 3 分钟 (base + 60 + 180 = base + 240) -> 必须提示无采样数据，不吸附到远处
                txt_gap = chart.hover_at_timestamp(base + 240, px_to_sec=10.0)
                self.assertIn("无采样数据", txt_gap)

                # 指向第一个点 -> 保留合法 0.0 °C
                txt_pt = chart.hover_at_timestamp(base + 5, px_to_sec=10.0)
                self.assertIn("0.0 °C", txt_pt)
                self.assertIn("600 ppm", txt_pt)

                # 归一化模式下仍显示原始单位 °C / %RH / ppm
                chart._on_norm_toggled(True)
                txt_norm = chart.hover_at_timestamp(base + 5, px_to_sec=10.0)
                self.assertIn("0.0 °C", txt_norm)
                self.assertIn("600 ppm", txt_norm)

                # 30D 最后一个有效桶结束后 2 小时不再吸附
                s30 = store.query_range(base - 86400, base + 3600 * 5, bucket_sec=300)
                chart.set_series(s30, window_end_ts=float(base + 3600 * 5))
                last_valid_ts = max(
                    ts for ts, g in zip(s30.timestamps, s30.is_gap_marker) if not g
                )
                txt_after_2h = chart.hover_at_timestamp(last_valid_ts + 300 + 7200, px_to_sec=60.0)
                self.assertIn("无采样数据", txt_after_2h)

                # 切换为空区间 -> 清除旧读数与准星
                empty_s = store.query_range(base + 999999, base + 1000999, bucket_sec=0)
                chart.set_series(empty_s, window_end_ts=float(base + 1000999))
                self.assertEqual(chart._hover_label.text(), EnvTrendChart.DEFAULT_HOVER_HINT)
                self.assertFalse(chart._vline.isVisible())
            finally:
                store.close()

    def test_pm25_pm10_chart_aggregation_hover_and_pm_only(self) -> None:
        base = 1800000000
        with tempfile.TemporaryDirectory() as td:
            store = EnvStore(Path(td) / "env.db")
            try:
                # PM-only 样本（CO2/温湿度无效），含合法 0 ug/m3 与正常值
                store.insert_telemetry(_make_tel(co2=None, temp_c=None, humi_rh=None, pm25=0, pm10=12), ts=base + 5)
                store.insert_telemetry(_make_tel(co2=None, temp_c=None, humi_rh=None, pm25=20, pm10=32), ts=base + 65)
                # 间隔 > 30s 断线后再写入全通道样本
                store.insert_telemetry(_make_tel(co2=650, temp_c=23.5, humi_rh=48.0, pm25=38, pm10=54), ts=base + 185)

                chart = EnvTrendChart(initial_hours=24.0, initial_normalized=False)
                s24 = store.query_range(base, base + 300, bucket_sec=0)
                self.assertEqual(len(s24.pm25_ug), len(s24.timestamps))
                self.assertEqual(len(s24.pm10_ug), len(s24.timestamps))
                chart.set_series(s24, window_end_ts=float(base + 300))

                # PM-only 点不被误判为缺口，悬停显示合法 0 µg/m³ 与 12 µg/m³
                txt_pm_only = chart.hover_at_timestamp(base + 5, px_to_sec=5.0)
                self.assertNotIn("无采样数据", txt_pm_only)
                self.assertIn("PM2.5：0 µg/m³", txt_pm_only)
                self.assertIn("PM10：12 µg/m³", txt_pm_only)

                # 底部统计包含 PM2.5 与 PM10
                stats_txt = chart._stats_label.text()
                self.assertIn("PM2.5", stats_txt)
                self.assertIn("PM10", stats_txt)

                # 300s 等权聚合：三分钟均值为 (0+20+38)/3 和 (12+32+54)/3
                s300 = store.query_range(base, base + 299, bucket_sec=300)
                self.assertEqual(len(s300.pm25_ug), 1)
                self.assertAlmostEqual(s300.pm25_ug[0], (0 + 20 + 38) / 3.0, places=3)
                self.assertAlmostEqual(s300.pm10_ug[0], (12 + 32 + 54) / 3.0, places=3)
                self.assertEqual(s300.valid_minutes_pm[0], 3)

                # 归一化模式下悬停仍保留原始 µg/m³ 单位
                chart._on_norm_toggled(True)
                txt_norm = chart.hover_at_timestamp(base + 185, px_to_sec=5.0)
                self.assertIn("PM2.5：38 µg/m³", txt_norm)
                self.assertIn("PM10：54 µg/m³", txt_norm)

                # 取消勾选 PM2.5 和 PM10 时隐藏 PM 纵轴
                chart._on_norm_toggled(False)
                chart._chk_pm25.setChecked(False)
                chart._chk_pm10.setChecked(False)
                self.assertFalse(chart._axis_pm.isVisible())
                chart._chk_pm25.setChecked(True)
                self.assertTrue(chart._axis_pm.isVisible())
            finally:
                store.close()

    def test_trh_short_gap_smooth_bridge_and_long_gap_preserved(self) -> None:
        import numpy as np

        base = 1800000000
        with tempfile.TemporaryDirectory() as td:
            store = EnvStore(Path(td) / "env.db")
            try:
                # 1) 重启前最后两个有效点 (22.0°C, 40.0%)
                store.insert_telemetry(_make_tel(co2=600, temp_c=22.0, humi_rh=40.0), ts=base)
                store.insert_telemetry(_make_tel(co2=605, temp_c=22.0, humi_rh=40.0), ts=base + 5)

                # 2) 重启后 3 分钟预热期：CO2 正常上报，温湿度为空 (trh_valid=0)，总温湿度缺口 = 190s <= 300s
                for off in range(15, 190, 5):
                    store.insert_telemetry(_make_tel(co2=610, temp_c=None, humi_rh=None), ts=base + off)

                # 3) 3 分钟后温湿度恢复 (24.0°C, 50.0%)
                store.insert_telemetry(_make_tel(co2=615, temp_c=24.0, humi_rh=50.0), ts=base + 195)
                store.insert_telemetry(_make_tel(co2=620, temp_c=24.0, humi_rh=50.0), ts=base + 200)

                # 4) 10 分钟长断电（600s > 300s）后再恢复 (26.0°C, 60.0%) -> 必须保持断线
                store.insert_telemetry(_make_tel(co2=700, temp_c=26.0, humi_rh=60.0), ts=base + 800)

                s24 = store.query_range(base - 60, base + 900, bucket_sec=0)
                chart = EnvTrendChart(initial_hours=1.0, initial_normalized=False)
                chart.set_series(s24, window_end_ts=float(base + 900))

                # 验证渲染层：温湿度在 [base+5, base+195] 内已平滑连接且单调无过冲
                tx, ty = chart._curve_temp.getData()
                hx, hy = chart._curve_humi.getData()
                cx, cy = chart._curve_co2.getData()

                short_mask_t = (tx >= base + 5) & (tx <= base + 195)
                short_ty = ty[short_mask_t]
                self.assertGreater(short_ty.size, 2)
                self.assertTrue(np.all(np.isfinite(short_ty)))
                self.assertAlmostEqual(float(short_ty[0]), 22.0, places=5)
                self.assertAlmostEqual(float(short_ty[-1]), 24.0, places=5)
                self.assertTrue(np.all(np.diff(short_ty) >= -1e-9))  # 单调递增无过冲
                # 中点值应为 23.0°C（余弦 S 曲线对称）
                mid_val = float(short_ty[short_ty.size // 2])
                self.assertAlmostEqual(mid_val, 23.0, places=2)

                short_mask_h = (hx >= base + 5) & (hx <= base + 195)
                self.assertTrue(np.all(np.isfinite(hy[short_mask_h])))

                # 长断电区间 (base+200 .. base+800) 必须保留 NaN 断点
                long_mask_t = (tx > base + 200) & (tx < base + 800)
                self.assertTrue(np.any(np.isnan(ty[long_mask_t])))
                long_mask_h = (hx > base + 200) & (hx < base + 800)
                self.assertTrue(np.any(np.isnan(hy[long_mask_h])))
                # CO2 长断电也保留 NaN
                long_mask_c = (cx > base + 200) & (cx < base + 800)
                self.assertTrue(np.any(np.isnan(cy[long_mask_c])))

                # 归一化模式下同样平滑连接且长断电不断错
                chart._on_norm_toggled(True)
                ntx, nty = chart._curve_temp.getData()
                nhx, nhy = chart._curve_humi_norm.getData()
                self.assertTrue(np.all(np.isfinite(nty[(ntx >= base + 5) & (ntx <= base + 195)])))
                self.assertTrue(np.all(np.isfinite(nhy[(nhx >= base + 5) & (nhx <= base + 195)])))
                self.assertTrue(np.any(np.isnan(nty[(ntx > base + 200) & (ntx < base + 800)])))

                # 悬停在 3 分钟预热期内：显示真实 CO2，不伪造温湿度读数
                chart._on_norm_toggled(False)
                txt_warm = chart.hover_at_timestamp(base + 100, px_to_sec=5.0)
                self.assertIn("610 ppm", txt_warm)
                self.assertIn("温度：--", txt_warm)
                self.assertIn("湿度：--", txt_warm)

                # 底部统计均值严格只算真实 5 个有效点：(22+22+24+24+26)/5 = 23.6°C
                self.assertIn("温度 22.0~26.0°C (均 23.6)", chart._stats_label.text())

                # 开放尾部（刚重启尚未满 3 分钟，无右端点）不伪造延伸
                x_tail = np.array([0.0, 5.0, 10.0, 60.0], dtype=float)
                y_tail = np.array([22.0, 22.5, float("nan"), float("nan")], dtype=float)
                bx, by = smooth_bridge_short_gaps(x_tail, y_tail, max_gap_sec=TRH_SMOOTH_GAP_MAX_SEC)
                self.assertEqual(bx.size, x_tail.size)
                self.assertTrue(np.isnan(by[-1]))
            finally:
                store.close()

    def test_co2_and_pm_short_gap_smooth_bridge(self) -> None:
        import numpy as np

        base = 1800000000
        with tempfile.TemporaryDirectory() as td:
            store = EnvStore(Path(td) / "env.db")
            try:
                # 重启前：CO2=500, PM2.5=20, PM10=30
                store.insert_telemetry(
                    _make_tel(co2=500, temp_c=22.0, humi_rh=45.0, pm25=20, pm10=30), ts=base
                )
                # 35s 后 PM 先恢复 (PM2.5=40, PM10=50)，CO2 仍在 1min 预热中
                store.insert_telemetry(
                    _make_tel(co2=None, temp_c=None, humi_rh=None, pm25=40, pm10=50), ts=base + 40
                )
                # 65s 后 CO2 恢复 (CO2=700)，均在 <= 180s 短缺口内
                store.insert_telemetry(
                    _make_tel(co2=700, temp_c=None, humi_rh=None, pm25=40, pm10=50), ts=base + 70
                )
                # 10 分钟长断电 (600s > 180s) 后恢复 -> CO2 与 PM 均必须断线
                store.insert_telemetry(
                    _make_tel(co2=900, temp_c=23.0, humi_rh=46.0, pm25=60, pm10=70), ts=base + 670
                )

                s24 = store.query_range(base - 30, base + 700, bucket_sec=0)
                chart = EnvTrendChart(initial_hours=1.0, initial_normalized=False)
                chart.set_series(s24, window_end_ts=float(base + 700))

                cx, cy = chart._curve_co2.getData()
                p25x, p25y = chart._curve_pm25.getData()
                p10x, p10y = chart._curve_pm10.getData()

                # 短缺口平滑连接：CO2 [base..base+70] 与 PM [base..base+40] 无 NaN 且单调
                c_short = cy[(cx >= base) & (cx <= base + 70)]
                self.assertGreater(c_short.size, 2)
                self.assertTrue(np.all(np.isfinite(c_short)))
                self.assertAlmostEqual(float(c_short[c_short.size // 2]), 600.0, places=2)

                p25_short = p25y[(p25x >= base) & (p25x <= base + 40)]
                self.assertGreater(p25_short.size, 2)
                self.assertTrue(np.all(np.isfinite(p25_short)))
                self.assertAlmostEqual(float(p25_short[p25_short.size // 2]), 30.0, places=2)

                p10_short = p10y[(p10x >= base) & (p10x <= base + 40)]
                self.assertGreater(p10_short.size, 2)
                self.assertTrue(np.all(np.isfinite(p10_short)))
                self.assertAlmostEqual(float(p10_short[p10_short.size // 2]), 40.0, places=2)

                # 长断电区间 (base+70 .. base+670) 必须保持 NaN 断线
                self.assertTrue(np.any(np.isnan(cy[(cx > base + 70) & (cx < base + 670)])))
                self.assertTrue(np.any(np.isnan(p25y[(p25x > base + 70) & (p25x < base + 670)])))
                self.assertTrue(np.any(np.isnan(p10y[(p10x > base + 70) & (p10x < base + 670)])))

                # 归一化模式下同样平滑连接
                chart._on_norm_toggled(True)
                ncx, ncy = chart._curve_co2_norm.getData()
                np25x, np25y = chart._curve_pm25_norm.getData()
                self.assertTrue(np.all(np.isfinite(ncy[(ncx >= base) & (ncx <= base + 70)])))
                self.assertTrue(np.all(np.isfinite(np25y[(np25x >= base) & (np25x <= base + 40)])))
            finally:
                store.close()

    def test_default_8h_range_and_thin_curve_pens(self) -> None:
        # 1. 配置默认区间为 8H，组件默认及无效值回退均为 8H
        self.assertAlmostEqual(AppConfig().chart_range_hours, 8.0)

        chart_default = EnvTrendChart()
        self.assertAlmostEqual(chart_default.current_hours, 8.0)
        self.assertTrue(chart_default._range_buttons[8.0].isChecked())
        self.assertFalse(chart_default._range_buttons[24.0].isChecked())

        chart_fallback = EnvTrendChart(initial_hours=999.0)
        self.assertAlmostEqual(chart_fallback.current_hours, 8.0)
        self.assertTrue(chart_fallback._range_buttons[8.0].isChecked())

        # 2. 进入主窗口时即使旧配置记录了 24H，仍默认展示 8H
        with tempfile.TemporaryDirectory() as td:
            store = EnvStore(Path(td) / "env.db")
            win = MainWindow(AppConfig(chart_range_hours=24.0), store)
            try:
                self.assertAlmostEqual(win._chart.current_hours, 8.0)
                self.assertTrue(win._chart._range_buttons[8.0].isChecked())
            finally:
                win.shutdown_jobs()
                win.close()
                store.close()

        # 3. 默认不勾选 PM10，其余指标勾选且对应曲线可见性一致
        self.assertTrue(chart_default._chk_temp.isChecked())
        self.assertTrue(chart_default._chk_humi.isChecked())
        self.assertTrue(chart_default._chk_co2.isChecked())
        self.assertTrue(chart_default._chk_pm25.isChecked())
        self.assertFalse(chart_default._chk_pm10.isChecked())
        self.assertFalse(chart_default._curve_pm10.isVisible())
        self.assertFalse(chart_default._curve_pm10_norm.isVisible())
        self.assertTrue(chart_default._axis_pm.isVisible())

        # 4. 全部 5 条指标折线（含归一化曲线）均使用更细线宽 (1.2)
        self.assertAlmostEqual(CURVE_LINE_WIDTH, 1.2, places=3)
        for curve in (
            chart_default._curve_temp,
            chart_default._curve_humi,
            chart_default._curve_co2,
            chart_default._curve_pm25,
            chart_default._curve_pm10,
            chart_default._curve_humi_norm,
            chart_default._curve_co2_norm,
            chart_default._curve_pm25_norm,
            chart_default._curve_pm10_norm,
        ):
            pen = curve.opts["pen"]
            self.assertAlmostEqual(pen.widthF(), CURVE_LINE_WIDTH, places=3)
            self.assertTrue(pen.isCosmetic())


if __name__ == "__main__":
    unittest.main()
