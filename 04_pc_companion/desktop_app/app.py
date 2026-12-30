"""
桌面四季（Pocket Seasons）Windows 桌面伴侣主入口：
  - 单实例锁（QLocalServer），重复打开自动唤起主窗
  - Win10 右下角系统托盘常驻 + 动态状态图标 + 右键菜单
  - 集成 CompanionEngine（Wi-Fi 桥 / 有线串口推送 + 0x81 控音 + 0x83 入库）
"""

from __future__ import annotations

import argparse
import sys
from typing import Optional

from PySide6.QtCore import QObject, Qt, Signal
from PySide6.QtGui import QAction, QActionGroup, QColor, QIcon, QPainter, QPen, QPixmap
from PySide6.QtNetwork import QLocalServer, QLocalSocket
from PySide6.QtWidgets import QApplication, QMenu, QSystemTrayIcon

from app_config import AppConfig, is_autostart_enabled, set_autostart_enabled
from companion_engine import CompanionEngine, ConnectionSnapshot, PcStatusSnapshot
from desktop_app.main_window import MainWindow
from env_store import EnvStore
from protocol import EnvTelemetry

SINGLETON_SERVER_NAME = "PocketSeasonsCompanion_SingleInstance_v1"


def create_tray_icon(state: str = "disconnected") -> QIcon:
    """绘制高对比度 Win10 系统托盘状态图标（绿=在线 / 黄=连接中 / 灰=离线）。"""
    size = 64
    pm = QPixmap(size, size)
    pm.fill(Qt.GlobalColor.transparent)

    painter = QPainter(pm)
    painter.setRenderHint(QPainter.RenderHint.Antialiasing)

    bg_color = QColor("#0F172A")
    if state == "connected":
        ring_color = QColor("#22C55E")
        accent = QColor("#38BDF8")
    elif state == "connecting":
        ring_color = QColor("#F59E0B")
        accent = QColor("#FBBF24")
    else:
        ring_color = QColor("#64748B")
        accent = QColor("#94A3B8")

    # 外圈底板
    painter.setBrush(bg_color)
    painter.setPen(QPen(ring_color, 5))
    painter.drawRoundedRect(5, 5, size - 10, size - 10, 14, 14)

    # 内部简易趋势折线图腾
    painter.setPen(QPen(accent, 4, Qt.PenStyle.SolidLine, Qt.PenCapStyle.RoundCap, Qt.PenJoinStyle.RoundJoin))
    painter.drawLine(15, 40, 26, 28)
    painter.drawLine(26, 28, 36, 35)
    painter.drawLine(36, 35, 49, 20)

    # 右上角状态点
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


class PocketSeasonsApp:
    def __init__(self, start_minimized: bool = False) -> None:
        self._app = QApplication.instance() or QApplication(sys.argv)
        self._app.setQuitOnLastWindowClosed(False)
        self._app.setApplicationName("PocketSeasonsCompanion")
        self._app.setWindowIcon(create_tray_icon("connected"))

        self._server: Optional[QLocalServer] = None
        if not self._acquire_single_instance():
            sys.exit(0)

        self._config = AppConfig.load()
        self._store = EnvStore()
        self._signals = EngineSignals()
        self._latest_env: Optional[EnvTelemetry] = None
        self._latest_conn = ConnectionSnapshot()
        self._notified_tray_once = False

        self._window = MainWindow(self._config, self._store)
        self._window.setWindowIcon(create_tray_icon("connected"))

        self._engine = CompanionEngine(
            config=self._config,
            store=self._store,
            on_connection=self._signals.connection_changed.emit,
            on_env=self._signals.env_received.emit,
            on_mcu_status=self._signals.mcu_status_updated.emit,
            on_backfill=self._signals.backfill_completed.emit,
        )

        # 绑定信号
        self._signals.connection_changed.connect(self._on_connection_changed)
        self._signals.env_received.connect(self._on_env_received)
        self._signals.mcu_status_updated.connect(self._window.on_mcu_status_updated)
        self._signals.backfill_completed.connect(self._window.on_backfill_completed)

        self._window.config_updated.connect(self._on_config_updated)
        self._window.reconnect_requested.connect(self._engine.request_reconnect)
        self._window.toggle_mode_requested.connect(self._toggle_connection_mode)
        self._window.hidden_to_tray.connect(self._on_hidden_to_tray)

        # 系统托盘
        self._tray = QSystemTrayIcon(create_tray_icon("connecting"), self._app)
        self._tray.setToolTip("桌面四季 · Pocket Seasons（启动中...）")
        self._tray.activated.connect(self._on_tray_activated)
        self._build_tray_menu()
        self._tray.show()

        self._window.update_config_ref(self._config)
        self._engine.start()

        if not start_minimized:
            self.show_window()

    def _acquire_single_instance(self) -> bool:
        probe = QLocalSocket()
        probe.connectToServer(SINGLETON_SERVER_NAME)
        if probe.waitForConnected(250):
            probe.write(b"SHOW")
            probe.flush()
            probe.waitForBytesWritten(250)
            probe.disconnectFromServer()
            return False

        QLocalServer.removeServer(SINGLETON_SERVER_NAME)
        server = QLocalServer()
        if not server.listen(SINGLETON_SERVER_NAME):
            return True
        server.newConnection.connect(self._on_second_instance)
        self._server = server
        return True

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

        mode_group = QActionGroup(menu)
        mode_group.setExclusive(True)

        self._act_wifi = QAction(f"Wi-Fi 无线桥 ({self._config.tcp_address})", menu)
        self._act_wifi.setCheckable(True)
        self._act_wifi.setChecked(self._config.mode == "wifi")
        self._act_wifi.triggered.connect(lambda: self._switch_mode("wifi"))
        mode_group.addAction(self._act_wifi)
        menu.addAction(self._act_wifi)

        self._act_serial = QAction("有线串口 (USB / CH340)", menu)
        self._act_serial.setCheckable(True)
        self._act_serial.setChecked(self._config.mode == "serial")
        self._act_serial.triggered.connect(lambda: self._switch_mode("serial"))
        mode_group.addAction(self._act_serial)
        menu.addAction(self._act_serial)

        act_reconnect = QAction("立即重连", menu)
        act_reconnect.triggered.connect(self._engine.request_reconnect)
        menu.addAction(act_reconnect)

        menu.addSeparator()

        self._act_autostart = QAction("开机自动启动", menu)
        self._act_autostart.setCheckable(True)
        self._act_autostart.setChecked(is_autostart_enabled())
        self._act_autostart.triggered.connect(self._on_autostart_toggled)
        menu.addAction(self._act_autostart)

        menu.addSeparator()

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
        self._latest_conn = snap
        self._window.on_connection_changed(snap)
        self._tray.setIcon(create_tray_icon(snap.state))
        if snap.state == "connected":
            self._act_status.setText(f"● 已连接 {snap.endpoint} ({snap.fw_version})")
        elif snap.state == "connecting":
            self._act_status.setText(f"● 正在连接 {snap.endpoint}...")
        else:
            self._act_status.setText(f"● 未连接 ({snap.endpoint})")
        self._refresh_tray_tooltip()

    def _on_env_received(self, env: EnvTelemetry, ts: int) -> None:
        self._latest_env = env
        self._window.on_env_received(env, ts)
        self._refresh_tray_tooltip()

    def _refresh_tray_tooltip(self) -> None:
        state_cn = {"connected": "已连接", "connecting": "连接中", "disconnected": "未连接"}.get(
            self._latest_conn.state, "未知"
        )
        lines = [f"桌面四季 · {state_cn} ({self._latest_conn.endpoint})"]
        if self._latest_env is not None:
            e = self._latest_env
            t_s = f"{e.temp_c:.1f}°C" if (e.trh_valid and e.temp_c is not None) else "--"
            h_s = f"{e.humi_rh:.1f}%" if (e.trh_valid and e.humi_rh is not None) else "--"
            c_s = f"{e.co2_ppm} ppm" if (e.co2_valid and e.co2_ppm is not None) else "--"
            lines.append(f"温度 {t_s} | 湿度 {h_s} | CO₂ {c_s}")
        self._tray.setToolTip("\n".join(lines))

    def _switch_mode(self, mode: str) -> None:
        if mode == self._config.mode:
            return
        self._config.mode = mode
        self._config.save()
        self._sync_config_to_all()

    def _toggle_connection_mode(self) -> None:
        self._switch_mode("serial" if self._config.mode == "wifi" else "wifi")

    def _on_config_updated(self, new_cfg: AppConfig) -> None:
        self._config = new_cfg
        self._sync_config_to_all()

    def _sync_config_to_all(self) -> None:
        self._act_wifi.setText(f"Wi-Fi 无线桥 ({self._config.tcp_address})")
        self._act_wifi.setChecked(self._config.mode == "wifi")
        self._act_serial.setChecked(self._config.mode == "serial")
        self._act_autostart.setChecked(is_autostart_enabled())
        self._window.update_config_ref(self._config)
        self._engine.apply_config(self._config, reconnect=True)

    def _on_autostart_toggled(self, checked: bool) -> None:
        ok = set_autostart_enabled(bool(checked))
        if not ok:
            self._act_autostart.setChecked(is_autostart_enabled())

    def quit_app(self) -> None:
        self._window.set_force_quit(True)
        self._tray.hide()
        self._engine.stop()
        self._store.close()
        if self._server is not None:
            self._server.close()
        self._window.close()
        self._app.quit()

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
