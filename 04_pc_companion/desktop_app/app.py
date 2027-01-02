"""
桌面四季（Pocket Seasons）Windows 桌面伴侣主入口：
  - 单实例锁（QLocalServer）：探测失败后重试唤起，确认取得所有权才启动引擎（APP-06）；
  - Win10 右下角系统托盘常驻 + 与主窗共享 DisplayStateModel（APP-02），窗口隐藏时仍更新过期/历史状态；
  - 选择性重连：仅活动链路参数变化才重连，改关闭偏好/城市不打断连接（APP-05）；
  - 统一幂等退出：先停新任务、排空/取消后台作业与写线程、确认退出后再关库与释放单实例（APP-06）。
"""

from __future__ import annotations

import argparse
import os
import subprocess
import sys
import time
from pathlib import Path
from typing import Callable, Optional

from PySide6.QtCore import QObject, Qt, QTimer, Signal
from PySide6.QtGui import QAction, QColor, QIcon, QPainter, QPen, QPixmap
from PySide6.QtNetwork import QLocalServer, QLocalSocket
from PySide6.QtWidgets import QApplication, QMenu, QMessageBox, QSystemTrayIcon

import app_config as app_config_mod
from app_config import AppConfig
from cloud_credentials import load_cloud_read_token
from cloud_sync import CloudSyncStatus, CloudSyncWorker
from companion_engine import CompanionEngine, ConnectionSnapshot, StorageStatusSnapshot
from desktop_app.display_state import DisplayStateModel
from desktop_app.history_jobs import HistoryJobManager
from desktop_app.main_window import MainWindow
from env_store import EnvStore
from protocol import EnvTelemetry

SINGLETON_SERVER_NAME = "PocketSeasonsCompanion_SingleInstance_v1"


def build_restart_command(argv: Optional[list[str]] = None) -> list[str]:
    """构造重启当前伴侣应用的启动命令，保留原有参数并适配脚本/打包模式。"""
    args = list(sys.argv if argv is None else argv)
    extra_args = args[1:]
    if getattr(sys, "frozen", False):
        return [sys.executable, *extra_args]
    script_path: Optional[Path] = None
    if args:
        cand = Path(args[0])
        if cand.is_file():
            script_path = cand.resolve()
    if script_path is None:
        script_path = (Path(__file__).resolve().parent.parent / "launch_companion.pyw").resolve()
    return [sys.executable, str(script_path), *extra_args]


def create_tray_icon(state: str = "disconnected") -> QIcon:
    """绘制高对比度 Win10 系统托盘状态图标（绿=在线 / 黄=连接中或过期 / 红=停止 / 灰=离线）。"""
    size = 64
    pm = QPixmap(size, size)
    pm.fill(Qt.GlobalColor.transparent)

    painter = QPainter(pm)
    painter.setRenderHint(QPainter.RenderHint.Antialiasing)

    bg_color = QColor("#0F172A")
    if state == "connected":
        ring_color = QColor("#22C55E")
        accent = QColor("#38BDF8")
    elif state in ("connecting", "stale"):
        ring_color = QColor("#F59E0B")
        accent = QColor("#FBBF24")
    elif state == "stopped":
        ring_color = QColor("#EF4444")
        accent = QColor("#FCA5A5")
    else:
        ring_color = QColor("#64748B")
        accent = QColor("#94A3B8")

    painter.setBrush(bg_color)
    painter.setPen(QPen(ring_color, 5))
    painter.drawRoundedRect(5, 5, size - 10, size - 10, 14, 14)

    painter.setPen(QPen(accent, 4, Qt.PenStyle.SolidLine, Qt.PenCapStyle.RoundCap, Qt.PenJoinStyle.RoundJoin))
    painter.drawLine(15, 40, 26, 28)
    painter.drawLine(26, 28, 36, 35)
    painter.drawLine(36, 35, 49, 20)

    painter.setBrush(ring_color)
    painter.setPen(Qt.PenStyle.NoPen)
    painter.drawEllipse(42, 12, 10, 10)

    painter.end()
    return QIcon(pm)


class EngineSignals(QObject):
    connection_changed = Signal(object)
    env_received = Signal(object, int)
    mcu_status_updated = Signal(object)
    backfill_completed = Signal(object)
    storage_status_changed = Signal(object)
    data_committed = Signal(str)
    cloud_sync_status = Signal(object)
    cloud_data_committed = Signal(int)


class PocketSeasonsApp:
    def __init__(
        self,
        start_minimized: bool = False,
        *,
        server_name: str = SINGLETON_SERVER_NAME,
        config: Optional[AppConfig] = None,
        store: Optional[EnvStore] = None,
        engine: Optional[CompanionEngine] = None,
        clock: Callable[[], float] = time.monotonic,
        auto_start_engine: bool = True,
        exit_on_duplicate: bool = True,
    ) -> None:
        self._app = QApplication.instance() or QApplication(sys.argv)
        self._app.setQuitOnLastWindowClosed(False)
        self._app.setApplicationName("PocketSeasonsCompanion")
        self._app.setWindowIcon(create_tray_icon("connected"))

        self._server_name = server_name
        self._server: Optional[QLocalServer] = None
        self._quitting = False
        self._cleaned_up = False
        self._acquired_singleton = self._acquire_single_instance()
        if not self._acquired_singleton:
            if exit_on_duplicate:
                sys.exit(0)
            return

        self._config = config if config is not None else AppConfig.load()
        self._store = store if store is not None else EnvStore()
        self._display_state = DisplayStateModel(clock=clock)
        self._jobs = HistoryJobManager(self._store)
        self._signals = EngineSignals()
        self._notified_tray_once = False
        self._cloud_worker: Optional[CloudSyncWorker] = None
        # 桌面端仅保留云端环境数据同步，不再通过 Wi-Fi 拉取设备环境数据
        self._config.cloud_sync_enabled = True
        self._display_state.set_cloud_mode(True)

        self._window = MainWindow(
            self._config,
            self._store,
            display_state=self._display_state,
            job_manager=self._jobs,
            clock=clock,
        )
        self._window.setWindowIcon(create_tray_icon("connected"))

        self._engine = engine or CompanionEngine(
            config=self._config,
            store=self._store,
            on_connection=self._signals.connection_changed.emit,
            on_env=None,       # 桌面端不经 Wi-Fi 拉取 0x83 环境数据，仅由 CloudSyncWorker 同步
            on_mcu_status=self._signals.mcu_status_updated.emit,
            on_backfill=None,  # 桌面端不经 Wi-Fi 执行 0x0C/0x87 补传
            on_storage_status=self._signals.storage_status_changed.emit,
            on_data_committed=self._signals.data_committed.emit,
            clock=clock,
        )

        # 绑定引擎信号
        self._signals.connection_changed.connect(self._on_connection_changed)
        self._signals.env_received.connect(self._on_env_received)
        self._signals.mcu_status_updated.connect(self._window.on_mcu_status_updated)
        self._signals.backfill_completed.connect(self._window.on_backfill_completed)
        self._signals.storage_status_changed.connect(self._on_storage_status_changed)
        self._signals.data_committed.connect(self._window.on_data_committed)
        self._signals.cloud_sync_status.connect(self._on_cloud_sync_status)
        self._signals.cloud_data_committed.connect(self._on_cloud_data_committed)

        # 绑定主窗信号
        self._window.config_updated.connect(self._on_config_updated)
        self._window.reconnect_requested.connect(self._engine.request_reconnect)
        self._window.toggle_mode_requested.connect(self._toggle_connection_mode)
        self._window.hidden_to_tray.connect(self._on_hidden_to_tray)
        self._window.quit_requested.connect(self.quit_app)

        # 系统托盘
        self._tray = QSystemTrayIcon(create_tray_icon("connecting"), self._app)
        self._tray.setToolTip(self._display_state.format_tray_tooltip())
        self._tray.activated.connect(self._on_tray_activated)
        self._build_tray_menu()
        self._tray.show()

        # 托盘独立 1s 新鲜度刷新定时器（主窗隐藏时仍更新托盘过期状态）
        self._tray_timer = QTimer()
        self._tray_timer.setInterval(1000)
        self._tray_timer.timeout.connect(self._refresh_tray_view)
        self._tray_timer.start()

        self._window.update_config_ref(self._config)
        self._refresh_tray_view()
        if auto_start_engine:
            self._engine.start()
            self._reconfigure_cloud_worker(start_now=True)

        if not start_minimized:
            self.show_window()

    @property
    def acquired_singleton(self) -> bool:
        return self._acquired_singleton

    def _wake_existing_instance(self) -> bool:
        probe = QLocalSocket()
        probe.connectToServer(self._server_name)
        if probe.waitForConnected(250):
            probe.write(b"SHOW")
            probe.flush()
            probe.waitForBytesWritten(250)
            probe.disconnectFromServer()
            return True
        return False

    def _acquire_single_instance(self) -> bool:
        """严格获取单实例所有权：先探测已有实例唤起；监听失败时重试唤起，未获所有权绝不启动引擎。"""
        if self._wake_existing_instance():
            return False

        QLocalServer.removeServer(self._server_name)
        server = QLocalServer()
        if server.listen(self._server_name):
            server.newConnection.connect(self._on_second_instance)
            self._server = server
            return True

        # 竞争窗口或权限冲突：再尝试唤起已有实例一次，确认无法接管时返回 False
        self._wake_existing_instance()
        return False

    def _on_second_instance(self) -> None:
        if self._server is None:
            return
        sock = self._server.nextPendingConnection()
        if sock is not None:
            sock.waitForReadyRead(100)
            sock.close()
        self.show_window()

    def _build_tray_menu(self) -> None:
        menu = QMenu()

        act_show = QAction("显示主窗口", menu)
        act_show.triggered.connect(self.show_window)
        menu.addAction(act_show)

        self._act_status = QAction("状态：正在连接...", menu)
        self._act_status.setEnabled(False)
        menu.addAction(self._act_status)

        menu.addSeparator()

        self._act_wifi = QAction(f"Wi-Fi 无线桥 (仅监控/控音 · {self._config.tcp_address})", menu)
        self._act_wifi.setCheckable(True)
        self._act_wifi.setChecked(self._config.mode == "wifi")
        self._act_wifi.triggered.connect(lambda: self._switch_mode("wifi"))
        menu.addAction(self._act_wifi)

        act_reconnect = QAction("立即重连", menu)
        act_reconnect.triggered.connect(self._engine.request_reconnect)
        menu.addAction(act_reconnect)

        menu.addSeparator()

        self._act_autostart = QAction("开机自动启动", menu)
        self._act_autostart.setCheckable(True)
        self._act_autostart.setChecked(app_config_mod.is_autostart_enabled())
        self._act_autostart.triggered.connect(self._on_autostart_toggled)
        menu.addAction(self._act_autostart)

        menu.addSeparator()

        self._act_restart = QAction("重启应用", menu)
        self._act_restart.triggered.connect(self.restart_app)
        menu.addAction(self._act_restart)

        act_quit = QAction("退出程序", menu)
        act_quit.triggered.connect(self.quit_app)
        menu.addAction(act_quit)

        self._tray.setContextMenu(menu)

    def show_window(self) -> None:
        self._window.showNormal()
        self._window.raise_()
        self._window.activateWindow()

    def _on_tray_activated(self, reason: QSystemTrayIcon.ActivationReason) -> None:
        if reason in (
            QSystemTrayIcon.ActivationReason.Trigger,
            QSystemTrayIcon.ActivationReason.DoubleClick,
        ):
            if self._window.isVisible() and not self._window.isMinimized():
                self._window.hide()
            else:
                self.show_window()

    def _on_hidden_to_tray(self) -> None:
        if not self._notified_tray_once:
            self._notified_tray_once = True
            self._tray.showMessage(
                "桌面四季仍在后台运行",
                "已最小化到右下角系统托盘，持续采集环境数据并向 STM32 推送 PC 状态。",
                QSystemTrayIcon.MessageIcon.Information,
                2500,
            )

    def _on_connection_changed(self, snap: ConnectionSnapshot) -> None:
        self._window.on_connection_changed(snap)
        self._refresh_tray_view()

    def _on_env_received(self, env: EnvTelemetry, ts: int) -> None:
        self._window.on_env_received(env, ts)
        self._refresh_tray_view()

    def _on_storage_status_changed(self, snap: StorageStatusSnapshot) -> None:
        self._window.on_storage_status_changed(snap)
        self._refresh_tray_view()

    def _on_cloud_sync_status(self, status: CloudSyncStatus) -> None:
        self._window.on_cloud_sync_status(status)
        self._refresh_tray_view()

    def _on_cloud_data_committed(self, count: int) -> None:
        if count > 0:
            self._window.on_data_committed("cloud")
            if self._window.isVisible():
                self._window.refresh_chart(include_counts=True)

    def _reconfigure_cloud_worker(self, *, start_now: bool = True) -> None:
        if self._cloud_worker is not None:
            try:
                self._cloud_worker.shutdown(timeout=2.0)
            except Exception:
                pass
            self._cloud_worker = None

        self._display_state.set_cloud_mode(True)
        if not start_now:
            self._window.render_display_state()
            self._refresh_tray_view()
            return

        token = load_cloud_read_token()
        self._cloud_worker = CloudSyncWorker(
            store=self._store,
            base_url=self._config.cloud_base_url,
            device_id=self._config.cloud_device_id,
            read_token=token,
            ca_cert_path=self._config.cloud_ca_file,
            poll_interval_sec=self._config.cloud_poll_interval_sec,
            initial_days=self._config.cloud_initial_days,
            on_status=self._signals.cloud_sync_status.emit,
            on_committed=self._signals.cloud_data_committed.emit,
        )
        self._cloud_worker.start()

    def _refresh_tray_view(self) -> None:
        conn = self._display_state.conn
        ev_fresh = self._display_state.env_freshness()
        if conn.state == "connected":
            icon_state = "stale" if ev_fresh.state == "stale" else "connected"
        elif ev_fresh.state == "cloud_normal":
            icon_state = "connected"
        elif ev_fresh.state in ("cloud_delayed", "sampling_interrupted"):
            icon_state = "stale"
        else:
            icon_state = conn.state
        self._tray.setIcon(create_tray_icon(icon_state))
        if conn.state == "connected":
            extra = f" · {ev_fresh.label}" if ev_fresh.state == "stale" else ""
            self._act_status.setText(f"● 已连接 {conn.endpoint} ({conn.fw_version}){extra}")
        elif ev_fresh.state in ("cloud_normal", "cloud_delayed", "sampling_interrupted"):
            self._act_status.setText(f"● {ev_fresh.label}")
        elif conn.state == "connecting":
            self._act_status.setText(f"● 正在连接 {conn.endpoint}...")
        elif conn.state == "stopped":
            self._act_status.setText("● 通信引擎已停止")
        else:
            self._act_status.setText(f"● 未连接 ({conn.endpoint})")
        self._tray.setToolTip(self._display_state.format_tray_tooltip())

    def _switch_mode(self, mode: str) -> None:
        if mode == self._config.mode:
            return
        old_cfg = AppConfig(**self._config.__dict__)
        self._config.mode = mode
        try:
            self._config.save()
        except Exception:
            pass
        self._sync_config_to_all(old_cfg=old_cfg)

    def _toggle_connection_mode(self) -> None:
        self._switch_mode("serial" if self._config.mode == "wifi" else "wifi")

    def _on_config_updated(self, new_cfg: AppConfig) -> None:
        old_cfg = self._config
        self._config = new_cfg
        self._sync_config_to_all(old_cfg=old_cfg)

    def _sync_config_to_all(self, *, old_cfg: Optional[AppConfig] = None) -> None:
        self._act_wifi.setText(f"Wi-Fi 无线桥 (仅监控/控音 · {self._config.tcp_address})")
        self._act_wifi.setChecked(self._config.mode == "wifi")
        self._act_autostart.setChecked(app_config_mod.is_autostart_enabled())
        self._window.update_config_ref(self._config)
        # 仅当活动链路参数实际变化时才触发重连（APP-05）
        need_reconnect = old_cfg is None or (old_cfg.active_link_key() != self._config.active_link_key())
        self._engine.apply_config(self._config, reconnect=need_reconnect)
        # 云端同步参数变化时独立重启 CloudSyncWorker，不打断局域网连接
        cloud_key = lambda c: (
            bool(c.cloud_sync_enabled),
            c.cloud_base_url,
            c.cloud_device_id,
            c.cloud_ca_file,
            float(c.cloud_poll_interval_sec),
            int(c.cloud_initial_days),
        )
        if old_cfg is None or cloud_key(old_cfg) != cloud_key(self._config):
            self._reconfigure_cloud_worker(start_now=True)

    def _on_autostart_toggled(self, checked: bool) -> None:
        ok = app_config_mod.set_autostart_enabled(bool(checked))
        actual = app_config_mod.is_autostart_enabled()
        self._act_autostart.setChecked(actual)
        if not ok or actual != bool(checked):
            self._tray.showMessage(
                "开机自启设置未生效",
                f"写入 Windows 启动项失败，当前实际状态：{'已启用' if actual else '未启用'}。",
                QSystemTrayIcon.MessageIcon.Warning,
                3000,
            )

    def quit_app(self, *, timeout: float = 3.0, exit_event_loop: bool = True) -> bool:
        """幂等有序退出：先停任务与通信/写线程，确认使用者均已退出后再关闭数据库与单实例。"""
        if self._quitting:
            return self._cleaned_up
        self._quitting = True

        self._tray_timer.stop()
        self._window.set_force_quit(True)
        self._tray.hide()

        jobs_ok = self._window.shutdown_jobs(timeout=timeout) and self._jobs.shutdown(timeout=timeout)
        if self._cloud_worker is not None:
            try:
                self._cloud_worker.shutdown(timeout=timeout)
            except Exception:
                pass
            self._cloud_worker = None
        engine_ok = self._engine.stop(timeout=timeout)

        # 仅确认读/写线程全部退出后才关闭 SQLite，避免关库后并发读写异常
        if jobs_ok and engine_ok:
            self._store.close()
        if self._server is not None:
            self._server.close()
            self._server = None
        self._window.close()
        self._cleaned_up = bool(jobs_ok and engine_ok)
        if exit_event_loop:
            self._app.quit()
        return self._cleaned_up

    def restart_app(
        self,
        *,
        timeout: float = 3.0,
        exit_event_loop: bool = True,
        spawn_fn: Optional[Callable[..., object]] = None,
    ) -> bool:
        """先有序释放单实例锁与资源，再拉起新进程并退出当前实例。"""
        if self._quitting:
            return False
        self.quit_app(timeout=timeout, exit_event_loop=False)
        cmd = build_restart_command()
        popen_kwargs: dict = {"close_fds": True}
        if os.name == "nt":
            popen_kwargs["creationflags"] = (
                getattr(subprocess, "DETACHED_PROCESS", 0)
                | getattr(subprocess, "CREATE_NEW_PROCESS_GROUP", 0)
            )
        launcher = spawn_fn or subprocess.Popen
        ok = True
        try:
            launcher(cmd, **popen_kwargs)
        except Exception:
            ok = False
        if exit_event_loop:
            self._app.quit()
        return ok

    def run(self) -> int:
        return self._app.exec()


def main(argv: Optional[list[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="桌面四季（Pocket Seasons）Windows 桌面伴侣")
    ap.add_argument("--minimized", action="store_true", help="启动后直接最小化到系统托盘")
    args = ap.parse_args(argv)
    app = PocketSeasonsApp(start_minimized=args.minimized)
    return app.run()


if __name__ == "__main__":
    sys.exit(main())
