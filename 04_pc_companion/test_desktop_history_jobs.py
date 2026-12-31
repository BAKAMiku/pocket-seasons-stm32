"""
APP-04 单元测试：长区间查询与 CSV 导出移出界面线程。
  - 30D -> 1H -> 7D 快切并打乱返回顺序，最终只显示 7D；
  - 托盘隐藏启动未展开前 0 次整段查图，首次显示只查 1 次；
  - 中途取消、目标不可写时原文件不受损；
  - 异步只读导出 CSV 与同步导出在同一快照下逐行一致。
"""

from __future__ import annotations

import os
import tempfile
import threading
import time
import unittest
from pathlib import Path

os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")

from PySide6.QtWidgets import QApplication

from app_config import AppConfig
from desktop_app.history_jobs import HistoryJobManager
from desktop_app.main_window import MainWindow
from env_store import EnvSeries, EnvStore, ExportCancelledError
from protocol import EnvTelemetry


def _tel(co2: int, temp: float, humi: float) -> EnvTelemetry:
    return EnvTelemetry(
        ver=1,
        status=0x06,
        pm_valid=False,
        co2_valid=True,
        trh_valid=True,
        is_demo=False,
        pm25=None,
        pm10=None,
        co2_ppm=co2,
        temp_c=temp,
        humi_rh=humi,
    )


class TestDesktopHistoryJobs(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls._app = QApplication.instance() or QApplication([])

    def _pump_events(self, cond, timeout: float = 3.0) -> bool:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            self._app.processEvents()
            if cond():
                return True
            time.sleep(0.01)
        return cond()

    def test_app04_out_of_order_range_switch_and_hidden_start_deferred(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            store = EnvStore(Path(td) / "env.db")
            try:
                calls = []
                gate_30d = threading.Event()
                started_30d = threading.Event()

                def fake_query(hours: float, now_ts: int, include_counts: bool):
                    calls.append(hours)
                    if abs(hours - 24.0 * 30) < 1e-3:
                        started_30d.set()
                        gate_30d.wait(timeout=2.0)
                        return EnvSeries([float(now_ts)], [30.0], [30.0], [3000.0], raw_count=1, bucket_sec=300), (1, 0)
                    if abs(hours - 1.0) < 1e-3:
                        time.sleep(0.05)
                        return EnvSeries([float(now_ts)], [1.0], [1.0], [100.0], raw_count=1, bucket_sec=0), (1, 0)
                    return EnvSeries([float(now_ts)], [7.0], [7.0], [700.0], raw_count=1, bucket_sec=60), (1, 0)

                jobs = HistoryJobManager(store, query_fn=fake_query)
                win = MainWindow(AppConfig(chart_range_hours=24.0), store, job_manager=jobs)
                try:
                    # 隐藏启动（未 show）-> 0 次整段查图
                    self._app.processEvents()
                    self.assertEqual(len(calls), 0)

                    # 首次显示 -> 仅查 1 次
                    win.show()
                    self.assertTrue(self._pump_events(lambda: len(calls) == 1))
                    self.assertEqual(len(calls), 1)

                    # 快切 30D -> 1H -> 7D，且让 30D 最晚返回（打乱返回顺序）
                    win._chart._select_range(24.0 * 30)
                    started_30d.wait(timeout=1.5)
                    win._chart._select_range(1.0)
                    win._chart._select_range(24.0 * 7)

                    # 等 7D 先完成
                    self.assertTrue(
                        self._pump_events(lambda: win._chart._series.co2_ppm == [700.0])
                    )
                    # 释放慢 30D，确认其乱序返回被丢弃，图表仍显示 7D
                    gate_30d.set()
                    time.sleep(0.15)
                    self._app.processEvents()
                    self.assertEqual(win._chart._series.co2_ppm, [700.0])
                    self.assertEqual(win._chart._series.bucket_sec, 60)
                finally:
                    win.shutdown_jobs()
                    jobs.shutdown()
                    win.close()
            finally:
                store.close()

    def test_app04_atomic_csv_export_cancel_error_and_parity(self) -> None:
        base = 1800000000
        with tempfile.TemporaryDirectory() as td:
            store = EnvStore(Path(td) / "env.db")
            try:
                for i in range(60):
                    store.insert_telemetry(_tel(600 + i, 22.0 + (i % 5) * 0.1, 50.0), ts=base + i * 5)

                # 1. 异步只读导出与同步导出逐项一致
                sync_csv = Path(td) / "sync.csv"
                async_csv = Path(td) / "async.csv"
                n_sync = store.export_csv(sync_csv, start_ts=base, end_ts=base + 500)
                n_async = store.export_csv_atomic(async_csv, start_ts=base, end_ts=base + 500, use_readonly=True)
                self.assertEqual(n_sync, n_async)
                self.assertEqual(sync_csv.read_text(encoding="utf-8-sig"), async_csv.read_text(encoding="utf-8-sig"))

                # 2. 中途取消不损毁目标原文件
                existing = Path(td) / "keep.csv"
                existing.write_text("ORIGINAL_CONTENT", encoding="utf-8")
                with self.assertRaises(ExportCancelledError):
                    store.export_csv_atomic(
                        existing,
                        start_ts=base,
                        end_ts=base + 500,
                        cancel_check=lambda: True,
                    )
                self.assertEqual(existing.read_text(encoding="utf-8"), "ORIGINAL_CONTENT")

                # 3. 后台任务失败（不可写目录）返回 ok=False，无假成功
                jobs = HistoryJobManager(store)
                results = []
                jobs.export_finished.connect(results.append)
                try:
                    # 指向已存在的目录作为输出文件，os.replace 必然报错
                    bad_target = Path(td) / "dir_as_file"
                    bad_target.mkdir()
                    self.assertTrue(jobs.start_export(str(bad_target), start_ts=base, end_ts=base + 500))
                    self.assertTrue(self._pump_events(lambda: len(results) == 1))
                    self.assertFalse(results[0].ok)
                    self.assertTrue(bool(results[0].error))
                finally:
                    jobs.shutdown()
            finally:
                store.close()


if __name__ == "__main__":
    unittest.main()
