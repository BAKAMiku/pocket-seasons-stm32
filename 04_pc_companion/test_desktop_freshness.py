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
from desktop_app.display_state import DisplayStateModel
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

                    # 3. 收到新代次首帧 0x83 -> 恢复实时评价，保留合法 0.0 °C
                    win.on_env_received(_make_env(co2=620, temp_c=0.0, humi_rh=50.0), old_ts + 86400)
                    ev_live = model.get_env_view()
                    self.assertEqual(ev_live.freshness.state, "live")
                    self.assertEqual(ev_live.co2_badge, "空气优")
                    self.assertEqual(ev_live.temp_text, "0.0")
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


if __name__ == "__main__":
    unittest.main()
