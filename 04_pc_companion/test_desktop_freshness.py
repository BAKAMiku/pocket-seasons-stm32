"""
APP-02 单元测试：主窗口与托盘共享 DisplayStateModel，明确区分实时、历史与 15s 过期读数。
"""

from __future__ import annotations

import os
import tempfile
import unittest
from pathlib import Path

os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")

from PySide6.QtWidgets import QApplication

from app_config import AppConfig
from backfill_client import BackfillSummary
from companion_engine import ConnectionSnapshot
from desktop_app.display_state import DisplayStateModel, gb_air_quality_level
from desktop_app.main_window import MainWindow
from env_store import EnvStore
from protocol import EnvTelemetry, McuStatus


def _make_env(co2: int = 610, temp_c: float = 0.0, humi_rh: float = 50.0, is_demo: bool = False) -> EnvTelemetry:
    status = 0x06 | (0x08 if is_demo else 0)
    return EnvTelemetry(
        ver=1,
        status=status,
        pm_valid=False,
        co2_valid=True,
        trh_valid=True,
        is_demo=is_demo,
        pm25=None,
        pm10=None,
        co2_ppm=co2,
        temp_c=temp_c,
        humi_rh=humi_rh,
    )


def _make_mcu() -> McuStatus:
    return McuStatus(
        ver=1,
        cpu_pct=15,
        ram_pct=62,
        flash_pct=40,
        page=5,
        rtc_source=1,
        rtc_synced=True,
        hot_count=12,
        cold_count=30,
        uptime_s=3661,
    )


class FakeClock:
    def __init__(self, t: float = 100.0) -> None:
        self.t = t

    def __call__(self) -> float:
        return self.t


class TestDesktopFreshness(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls._app = QApplication.instance() or QApplication([])

    def test_app02_historical_disconnect_reconnect_and_15s_boundary(self) -> None:
        clock = FakeClock(100.0)
        with tempfile.TemporaryDirectory() as td:
            store = EnvStore(Path(td) / "env.db")
            try:
                # 写入两天前的 610 ppm、合法 0.0 °C
                old_ts = 1798500000
                store.insert_telemetry(_make_env(co2=610, temp_c=0.0, humi_rh=45.0), ts=old_ts)

                model = DisplayStateModel(clock=clock, stale_sec=15.0)
                win = MainWindow(AppConfig(), store, display_state=model, clock=clock)
                try:
                    # 1. 冷启动仅显示历史值，绝不显示“空气优”
                    ev = model.get_env_view()
                    self.assertEqual(ev.freshness.state, "historical")
                    self.assertNotIn("空气优", ev.co2_badge)
                    self.assertEqual(ev.co2_badge, "历史值")
                    self.assertEqual(ev.temp_text, "0.0")
                    self.assertIn("历史值", ev.co2_sub)
                    self.assertIn("历史值", model.format_tray_tooltip())

                    # 2. 刚连上未收到新代次首帧 -> 仍是历史值，无实时评价
                    win.on_connection_changed(
                        ConnectionSnapshot(state="connected", mode="wifi", endpoint="tcp://127.0.0.1:9527", fw_version="v2.9.6", conn_gen=1)
                    )
                    self.assertEqual(model.env_freshness().state, "historical")
                    self.assertNotIn("空气优", model.get_env_view().co2_badge)

                    # 3. 收到新代次首帧 0x83 -> 恢复实时评价，保留合法 0.0 °C，且正常实时态不显示“实时 · ...”副标题
                    win.on_env_received(_make_env(co2=620, temp_c=0.0, humi_rh=50.0), old_ts + 86400)
                    ev_live = model.get_env_view()
                    self.assertEqual(ev_live.freshness.state, "live")
                    self.assertEqual(ev_live.co2_badge, "空气优")
                    self.assertEqual(ev_live.temp_text, "0.0")
                    self.assertEqual(ev_live.co2_sub, "")
                    self.assertEqual(ev_live.temp_sub, "")
                    self.assertEqual(ev_live.humi_sub, "")
                    self.assertIn("[实时]", model.format_tray_tooltip())

                    # 4. 推进至 14.9s -> 仍是实时；仅收到 0x88 不延长 0x83 有效期
                    clock.t = 114.9
                    win.on_mcu_status_updated(_make_mcu())
                    self.assertEqual(model.env_freshness().state, "live")
                    self.assertEqual(model.mcu_freshness().state, "live")

                    # 5. 推进至 15.0s -> 0x83 精准变“已过期”，0x88 仍是实时（反向独立）
                    clock.t = 115.0
                    self.assertEqual(model.env_freshness().state, "stale")
                    self.assertEqual(model.get_env_view().co2_badge, "已过期")
                    self.assertIn("[已过期]", model.format_tray_tooltip())
                    self.assertEqual(model.mcu_freshness().state, "live")

                    # 6. 仅收到 0x83 恢复环境实时，推进至 130.0s -> 0x88 独立过期
                    clock.t = 125.0
                    win.on_env_received(_make_env(co2=650, temp_c=21.0, humi_rh=52.0), old_ts + 86500)
                    clock.t = 130.0
                    self.assertEqual(model.env_freshness().state, "live")
                    self.assertEqual(model.mcu_freshness().state, "stale")

                    # 7. 补传完成绝不让实时卡片倒退为历史值
                    win.on_backfill_completed(BackfillSummary(ok=True, inserted=5))
                    self.assertEqual(model.env_freshness().state, "live")
                    self.assertEqual(model.get_env_view().co2_text, "650")

                    # 8. DEMO 帧标 DEMO，且不写入真实库
                    before_cnt = store.count_samples()
                    win.on_env_received(_make_env(co2=777, temp_c=25.0, humi_rh=55.0, is_demo=True), old_ts + 86505)
                    self.assertEqual(model.get_env_view().co2_badge, "DEMO")
                    self.assertEqual(store.count_samples(), before_cnt)

                    # 9. 断开连接立即标历史，移除实时评价
                    win.on_connection_changed(
                        ConnectionSnapshot(state="disconnected", mode="wifi", endpoint="tcp://127.0.0.1:9527", fw_version="--", conn_gen=1)
                    )
                    self.assertEqual(model.env_freshness().state, "historical")
                    self.assertEqual(model.get_env_view().co2_badge, "历史值")
                    self.assertIn("[历史值]", model.format_tray_tooltip())

                    # 10. 旧固件 (< 2.9.6) 连接 -> MCU 状态显示“不支持”
                    win.on_connection_changed(
                        ConnectionSnapshot(state="connected", mode="serial", endpoint="COM3", fw_version="v2.9.0", conn_gen=2)
                    )
                    self.assertEqual(model.mcu_freshness().state, "unsupported")
                    self.assertEqual(model.get_mcu_view().rtc_badge, "不支持")
                finally:
                    win.shutdown_jobs()
                    win.close()
            finally:
                store.close()

    def test_gb_merged_air_quality_and_header_pill(self) -> None:
        # 全通道达标 -> 空气优 (CO2 <= 1000, PM2.5 <= 35, PM10 <= 50)
        lbl, _, tip = gb_air_quality_level(1000, 35, 50)
        self.assertEqual(lbl, "空气优")
        self.assertIn("GB/T 18883-2022", tip)
        self.assertIn("GB 3095-2012", tip)

        # CO2 良 (1001..1500), PM 优 -> 空气良 · CO₂
        lbl, _, _ = gb_air_quality_level(1200, 20, 30)
        self.assertEqual(lbl, "空气良 · CO₂")

        # PM2.5 轻度污染 (76..115) 拖低整体 -> 轻度污染 · PM2.5
        lbl, _, _ = gb_air_quality_level(600, 90, 100)
        self.assertEqual(lbl, "轻度污染 · PM2.5")

        # PM10 严重污染 (> 420) 成为首要污染物
        lbl, _, _ = gb_air_quality_level(700, 120, 450)
        self.assertEqual(lbl, "严重污染 · PM10")

        # 主窗口：合并徽章显示在顶部 _air_pill，CO2 与 PM 卡片内部隐藏重复徽章
        with tempfile.TemporaryDirectory() as td:
            store = EnvStore(Path(td) / "env.db")
            try:
                win = MainWindow(AppConfig(), store)
                try:
                    win.on_connection_changed(
                        ConnectionSnapshot(state="connected", mode="wifi", endpoint="tcp://127.0.0.1:9527", fw_version="v2.9.7", conn_gen=1)
                    )
                    win.on_env_received(
                        EnvTelemetry(
                            ver=1,
                            status=0x07,
                            pm_valid=True,
                            co2_valid=True,
                            trh_valid=True,
                            is_demo=False,
                            pm25=22,
                            pm10=38,
                            co2_ppm=680,
                            temp_c=23.0,
                            humi_rh=48.0,
                        ),
                        1800000100,
                    )
                    self.assertIn("空气优", win._air_pill.text())
                    self.assertTrue(win._card_co2._lbl_badge.isHidden())
                    self.assertTrue(win._card_pm._lbl_badge.isHidden())
                    self.assertLessEqual(win._conn_pill.maximumWidth(), 220)
                    self.assertEqual(win._conn_pill.toolTip(), "")
                    self.assertFalse(hasattr(win, "_btn_switch"))
                    # CO2 与 PM 数字各自按国标分级着色，分隔符与默认文字保持 #94A3B8
                    self.assertIn("#22C55E", win._card_co2._lbl_val.text())
                    self.assertIn("#22C55E", win._card_pm._lbl_val.text())
                    self.assertIn("#94A3B8", win._card_pm._lbl_val.text())

                    # CO2 轻度污染(橙 #F97316) + PM2.5 轻度污染(橙 #F97316) + PM10 重度污染(紫 #A855F7) 独立着色
                    win.on_env_received(
                        EnvTelemetry(
                            ver=1,
                            status=0x07,
                            pm_valid=True,
                            co2_valid=True,
                            trh_valid=True,
                            is_demo=False,
                            pm25=90,
                            pm10=380,
                            co2_ppm=1680,
                            temp_c=23.0,
                            humi_rh=48.0,
                        ),
                        1800000105,
                    )
                    self.assertIn("#F97316", win._card_co2._lbl_val.text())
                    self.assertIn("#F97316", win._card_pm._lbl_val.text())
                    self.assertIn("#A855F7", win._card_pm._lbl_val.text())
                    self.assertIn("重度污染 · PM10", win._air_pill.text())
                finally:
                    win.shutdown_jobs()
                    win.close()
            finally:
                store.close()

    def test_tray_tooltip_multiline_without_endpoint(self) -> None:
        clock = FakeClock(200.0)
        model = DisplayStateModel(clock=clock, stale_sec=15.0)
        model.on_connection_changed(
            ConnectionSnapshot(
                state="connected",
                mode="wifi",
                endpoint="tcp://192.168.31.137:9527",
                fw_version="v2.9.7",
                conn_gen=1,
            )
        )
        model.on_env_received(
            EnvTelemetry(
                ver=1,
                status=0x07,
                pm_valid=True,
                co2_valid=True,
                trh_valid=True,
                is_demo=False,
                pm25=22,
                pm10=38,
                co2_ppm=680,
                temp_c=23.5,
                humi_rh=48.2,
            ),
            1800000200,
        )
        tip = model.format_tray_tooltip()
        self.assertNotIn("tcp://", tip)
        self.assertNotIn("192.168.31.137", tip)
        lines = tip.splitlines()
        self.assertEqual(
            lines,
            [
                "桌面四季 · 已连接 [实时]",
                "温度：23.5°C",
                "湿度：48.2%",
                "CO₂：680 ppm",
                "PM2.5/PM10：22 / 38 µg/m³",
            ],
        )


if __name__ == "__main__":
    unittest.main()
