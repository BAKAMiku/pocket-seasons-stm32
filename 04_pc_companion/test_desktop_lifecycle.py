"""
APP-06 单元测试：统一关闭窗口、退出和单实例唤起行为。
  - 关闭到托盘后隐藏窗口并继续运行；第二次启动只唤起已有主窗、不启动第二个引擎；
  - 关闭到退出与托盘退出各只清理一次（幂等），退出后可重新取得单实例；
  - 模拟阻塞引擎停止超时时，不提前关闭数据库。
"""

from __future__ import annotations

import os
import tempfile
import unittest
import uuid
from pathlib import Path
from unittest import mock

os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")

from PySide6.QtGui import QCloseEvent
from PySide6.QtWidgets import QApplication

from app_config import AppConfig
from desktop_app.app import PocketSeasonsApp, build_restart_command
from desktop_app.env_chart import EnvTrendChart
from env_store import EnvStore


class _FakeEngine:
    def __init__(self, stop_ok: bool = True) -> None:
        self.started = 0
        self.stopped = 0
        self.reconnects = 0
        self.stop_ok = stop_ok

    def start(self) -> None:
        self.started += 1

    def stop(self, timeout: float = 3.0) -> bool:
        self.stopped += 1
        return self.stop_ok

    def request_reconnect(self) -> None:
        self.reconnects += 1

    def apply_config(self, cfg: AppConfig, reconnect: bool = True) -> None:
        if reconnect:
            self.reconnects += 1


class TestDesktopLifecycle(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls._app = QApplication.instance() or QApplication([])

    def test_app06_tray_close_singleton_wake_and_idempotent_quit(self) -> None:
        srv_name = f"PocketSeasons_Test_{uuid.uuid4().hex}"
        with tempfile.TemporaryDirectory() as td:
            store = EnvStore(Path(td) / "env.db")
            eng1 = _FakeEngine(stop_ok=True)
            cfg = AppConfig(minimize_to_tray_on_close=True)
            app1 = PocketSeasonsApp(
                start_minimized=True,
                server_name=srv_name,
                config=cfg,
                store=store,
                engine=eng1,  # type: ignore[arg-type]
                auto_start_engine=True,
                exit_on_duplicate=False,
            )
            self.assertTrue(app1.acquired_singleton)
            self.assertEqual(eng1.started, 1)

            # 第二个实例尝试启动 -> 唤起已有实例，不取得所有权，不启动第二个引擎
            eng2 = _FakeEngine()
            app2 = PocketSeasonsApp(
                start_minimized=True,
                server_name=srv_name,
                config=cfg,
                store=store,
                engine=eng2,  # type: ignore[arg-type]
                auto_start_engine=True,
                exit_on_duplicate=False,
            )
            self.assertFalse(app2.acquired_singleton)
            self.assertEqual(eng2.started, 0)

            # 重复调用 quit_app 幂等：只停止引擎一次
            self.assertTrue(app1.quit_app(exit_event_loop=False))
            self.assertTrue(app1.quit_app(exit_event_loop=False))
            self.assertEqual(eng1.stopped, 1)

            # 退出后可以重新取得单实例所有权
            store2 = EnvStore(Path(td) / "env2.db")
            eng3 = _FakeEngine()
            app3 = PocketSeasonsApp(
                start_minimized=True,
                server_name=srv_name,
                config=AppConfig(minimize_to_tray_on_close=False),
                store=store2,
                engine=eng3,  # type: ignore[arg-type]
                auto_start_engine=True,
                exit_on_duplicate=False,
            )
            self.assertTrue(app3.acquired_singleton)
            # 取消“关闭到托盘”时，点击窗口关闭触发 quit_requested -> 走统一退出
            ev = QCloseEvent()
            with mock.patch.object(app3._app, "quit"):
                app3._window.closeEvent(ev)
                self._app.processEvents()
            self.assertEqual(eng3.stopped, 1)

    def test_app06_blocked_engine_does_not_close_store_prematurely(self) -> None:
        srv_name = f"PocketSeasons_Test_{uuid.uuid4().hex}"
        with tempfile.TemporaryDirectory() as td:
            store = EnvStore(Path(td) / "env.db")
            close_calls = []
            orig_close = store.close
            store.close = lambda: close_calls.append(1)  # type: ignore[method-assign]

            eng = _FakeEngine(stop_ok=False)
            app = PocketSeasonsApp(
                start_minimized=True,
                server_name=srv_name,
                config=AppConfig(),
                store=store,
                engine=eng,  # type: ignore[arg-type]
                auto_start_engine=True,
                exit_on_duplicate=False,
            )
            cleaned = app.quit_app(timeout=0.2, exit_event_loop=False)
            self.assertFalse(cleaned)
            # 引擎未退出时不关闭数据库，避免已关库后写入异常
            self.assertEqual(len(close_calls), 0)
            orig_close()

    def test_tray_menu_removes_serial_and_adds_restart_and_chart_8h(self) -> None:
        # 1. 折线图 6H 改为 8H，且旧配置 6.0 自动迁移到 8.0
        self.assertIn(("8H", 8.0), EnvTrendChart.RANGES)
        self.assertNotIn(("6H", 6.0), EnvTrendChart.RANGES)
        with tempfile.TemporaryDirectory() as td:
            cfg_path = Path(td) / "config.json"
            AppConfig(chart_range_hours=6.0).save(cfg_path)
            loaded = AppConfig.load(cfg_path)
            self.assertAlmostEqual(loaded.chart_range_hours, 8.0)

            # 2. 托盘菜单移除有线串口，新增重启应用
            srv_name = f"PocketSeasons_Test_{uuid.uuid4().hex}"
            store = EnvStore(Path(td) / "env.db")
            eng = _FakeEngine(stop_ok=True)
            app = PocketSeasonsApp(
                start_minimized=True,
                server_name=srv_name,
                config=AppConfig(),
                store=store,
                engine=eng,  # type: ignore[arg-type]
                auto_start_engine=True,
                exit_on_duplicate=False,
            )
            menu_texts = [a.text() for a in app._tray.contextMenu().actions() if not a.isSeparator()]
            self.assertFalse(any("有线串口" in t for t in menu_texts))
            self.assertIn("重启应用", menu_texts)
            self.assertIn("退出程序", menu_texts)

            # 3. 重启应用：先停止引擎并释放单实例锁，再拉起新进程；重复调用幂等
            spawned: list[tuple[list[str], dict]] = []

            def fake_spawn(cmd, **kwargs):
                self.assertEqual(eng.stopped, 1)
                self.assertIsNone(app._server)
                spawned.append((list(cmd), dict(kwargs)))
                return None

            ok = app.restart_app(exit_event_loop=False, spawn_fn=fake_spawn)
            self.assertTrue(ok)
            self.assertEqual(len(spawned), 1)
            self.assertTrue(len(spawned[0][0]) >= 2)
            # 幂等：再次调用不再重复拉起
            self.assertFalse(app.restart_app(exit_event_loop=False, spawn_fn=fake_spawn))
            self.assertEqual(len(spawned), 1)

            cmd = build_restart_command(["nonexistent_launcher.py", "--minimized"])
            self.assertTrue(cmd[1].endswith("launch_companion.pyw"))
            self.assertEqual(cmd[2:], ["--minimized"])


if __name__ == "__main__":
    unittest.main()
