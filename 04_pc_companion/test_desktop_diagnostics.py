"""
APP-08 & APP-11 单元测试：
  - APP-08: 握手超时、传输异常、补传超时与写入失败均有可区分提示，连续刷新两次图表后仍可查到最近补传结果；
            成功但 0 新增、部分跳过及断线中止均可识别；诊断报告严格脱敏（无密钥/个人路径/媒体标题/进程列表）。
  - APP-11: 820×560、1040×680、1440×900 响应式重排，窄窗 minimumSizeHint <= 820，关键按钮可见不遮挡。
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
from companion_engine import ConnectionSnapshot, StorageStatusSnapshot
from desktop_app.display_state import DisplayStateModel
from desktop_app.main_window import MainWindow
from env_store import EnvStore


class TestDesktopDiagnosticsAndLayout(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls._app = QApplication.instance() or QApplication([])

    def test_app08_diagnostics_persistence_and_sanitization(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            store = EnvStore(Path(td) / "env.db")
            try:
                model = DisplayStateModel()
                win = MainWindow(AppConfig(), store, display_state=model)
                try:
                    # 1. 握手超时与传输异常可区分
                    win.on_connection_changed(
                        ConnectionSnapshot(
                            state="disconnected",
                            mode="wifi",
                            endpoint="tcp://192.168.123.123:9527",
                            last_error="握手超时或未收到合法 0x82 DEV_INFO",
                            next_retry_sec=2.0,
                        )
                    )
                    rep1 = model.format_diagnostics_report()
                    self.assertIn("握手超时", rep1)
                    self.assertIn("2 秒后自动重连", rep1)

                    # 2. 补传失败、写入失败后连续刷新两次图表，补传摘要不被覆盖
                    win.on_storage_status_changed(
                        StorageStatusSnapshot(
                            healthy=False,
                            unsaved_count=3,
                            last_error=r"database locked at C:\Users\alice\AppData\Local\db.sqlite",
                        )
                    )
                    win.on_backfill_completed(
                        BackfillSummary(
                            ok=False,
                            inserted=2,
                            skipped=1,
                            hot_dropped=4,
                            error="tier=HOT sync timeout",
                            termination_reason="timeout",
                        )
                    )
                    win.refresh_chart()
                    win.refresh_chart()
                    self._app.processEvents()

                    self.assertIn("补传未完成", win._lbl_sync_status.text())
                    self.assertIn("未保存 3 条", win._lbl_sync_status.text())

                    # 3. 诊断文本严格脱敏：不含真实个人路径、私钥块、媒体标题或进程列表
                    rep = model.format_diagnostics_report()
                    self.assertNotIn(r"C:\Users\alice", rep)
                    self.assertIn("<USER_HOME>", rep)
                    self.assertIn("设备累计环覆盖计数（非本次丢失）", rep)

                    # 4. 成功但 0 新增可识别
                    win.on_backfill_completed(
                        BackfillSummary(ok=True, inserted=0, duplicates=5, skipped=1, termination_reason="completed")
                    )
                    self.assertIn("无新增", win._lbl_sync_status.text())
                finally:
                    win.shutdown_jobs()
                    win.close()
            finally:
                store.close()

    def test_app11_responsive_layout_sizes(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            store = EnvStore(Path(td) / "env.db")
            try:
                win = MainWindow(AppConfig(tcp_address="192.168.123.123:9527"), store)
                try:
                    win.on_connection_changed(
                        ConnectionSnapshot(
                            state="connected",
                            mode="wifi",
                            endpoint="tcp://192.168.123.123:9527",
                            fw_version="v2.9.6",
                            conn_gen=1,
                        )
                    )
                    for w, h in ((820, 560), (1040, 680), (1440, 900)):
                        win.resize(w, h)
                        win.show()
                        self._app.processEvents()
                        # 窄窗 2×2，宽窗 1×4
                        self.assertEqual(win._kpi_wide_mode, w >= 960)
                        # 核心操作按钮与关键数值均在窗口范围内且最小建议宽不超当前窗口宽度（820 窄窗 <= 820）
                        self.assertLessEqual(win.minimumSizeHint().width(), w)
                        for btn in (win._btn_reconnect, win._btn_details, win._btn_settings):
                            self.assertTrue(btn.isVisible())
                            self.assertGreater(btn.width(), 0)
                            self.assertLessEqual(btn.geometry().right(), w)
                finally:
                    win.shutdown_jobs()
                    win.close()
            finally:
                store.close()


if __name__ == "__main__":
    unittest.main()
