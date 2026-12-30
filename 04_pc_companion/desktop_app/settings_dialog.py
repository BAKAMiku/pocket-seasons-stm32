"""
桌面四季（Pocket Seasons）设置对话框：连接模式（Wi-Fi / 串口）、天气城市、开机自启与数据目录。
"""

from __future__ import annotations

import os
from PySide6.QtCore import Qt
from PySide6.QtWidgets import (
    QCheckBox,
    QComboBox,
    QDialog,
    QDialogButtonBox,
    QFormLayout,
    QHBoxLayout,
    QLabel,
    QLineEdit,
    QPushButton,
    QVBoxLayout,
)
from serial.tools import list_ports

from app_config import AppConfig, is_autostart_enabled, set_autostart_enabled
from env_store import default_app_data_dir


class SettingsDialog(QDialog):
    def __init__(self, config: AppConfig, parent=None) -> None:
        super().__init__(parent)
        self.setWindowTitle("桌面四季 · 连接与偏好设置")
        self.setMinimumWidth(440)
        self._config = AppConfig(**config.__dict__)

        self.setStyleSheet(
            """
            QDialog { background: #0F172A; color: #E2E8F0; }
            QLabel { color: #CBD5E1; font-size: 13px; }
            QLineEdit, QComboBox {
                background: #1E293B; color: #F8FAFC; border: 1px solid #334155;
                border-radius: 6px; padding: 5px 8px; font-size: 13px;
            }
            QLineEdit:focus, QComboBox:focus { border-color: #3B82F6; }
            QCheckBox { color: #E2E8F0; font-size: 13px; spacing: 6px; }
            QPushButton {
                background: #1E293B; color: #E2E8F0; border: 1px solid #334155;
                border-radius: 6px; padding: 5px 14px; font-size: 12px;
            }
            QPushButton:hover { background: #263449; border-color: #64748B; }
            """
        )

        root = QVBoxLayout(self)
        root.setSpacing(14)

        form = QFormLayout()
        form.setSpacing(10)

        self._mode_combo = QComboBox()
        self._mode_combo.addItem("Wi-Fi 无线串口桥 (TCP / mTLS)", "wifi")
        self._mode_combo.addItem("有线串口 (USB / CH340)", "serial")
        idx = 0 if self._config.mode == "wifi" else 1
        self._mode_combo.setCurrentIndex(idx)
        form.addRow("连接模式：", self._mode_combo)

        self._tcp_edit = QLineEdit(self._config.tcp_address)
        self._tcp_edit.setPlaceholderText("例如 192.168.31.137:9527")
        form.addRow("Wi-Fi 桥地址：", self._tcp_edit)

        port_row = QHBoxLayout()
        self._port_combo = QComboBox()
        self._port_combo.setEditable(True)
        self._refresh_ports()
        port_row.addWidget(self._port_combo, 1)
        btn_refresh = QPushButton("刷新")
        btn_refresh.clicked.connect(self._refresh_ports)
        port_row.addWidget(btn_refresh)
        form.addRow("有线串口：", port_row)

        self._city_edit = QLineEdit(self._config.city)
        self._city_edit.setPlaceholderText("留空自动 IP 定位；支持城市名或 30.67,104.07")
        form.addRow("天气城市：", self._city_edit)

        self._autostart_chk = QCheckBox("开机自动启动并静默最小化到系统托盘")
        self._autostart_chk.setChecked(is_autostart_enabled())
        form.addRow("", self._autostart_chk)

        self._close_tray_chk = QCheckBox("点击窗口关闭按钮 (×) 时最小化到托盘")
        self._close_tray_chk.setChecked(self._config.minimize_to_tray_on_close)
        form.addRow("", self._close_tray_chk)

        root.addLayout(form)

        # 数据目录快捷入口
        data_row = QHBoxLayout()
        data_dir = str(default_app_data_dir())
        lbl_dir = QLabel(f"数据目录：{data_dir}")
        lbl_dir.setStyleSheet("color: #94A3B8; font-size: 11px;")
        lbl_dir.setTextInteractionFlags(Qt.TextInteractionFlag.TextSelectableByMouse)
        data_row.addWidget(lbl_dir, 1)
        btn_open_dir = QPushButton("打开目录")
        btn_open_dir.clicked.connect(lambda: os.startfile(data_dir) if os.name == "nt" else None)
        data_row.addWidget(btn_open_dir)
        root.addLayout(data_row)

        buttons = QDialogButtonBox(
            QDialogButtonBox.StandardButton.Ok | QDialogButtonBox.StandardButton.Cancel
        )
        buttons.button(QDialogButtonBox.StandardButton.Ok).setText("保存并应用")
        buttons.button(QDialogButtonBox.StandardButton.Cancel).setText("取消")
        buttons.accepted.connect(self._on_accept)
        buttons.rejected.connect(self.reject)
        root.addWidget(buttons)

    def _refresh_ports(self) -> None:
        current = self._config.serial_port
        self._port_combo.clear()
        self._port_combo.addItem("自动探测", "")
        for p in list_ports.comports():
            self._port_combo.addItem(f"{p.device} ({p.description})", p.device)
        if current:
            idx = self._port_combo.findData(current)
            if idx >= 0:
                self._port_combo.setCurrentIndex(idx)
            else:
                self._port_combo.setEditText(current)
        else:
            self._port_combo.setCurrentIndex(0)

    def _on_accept(self) -> None:
        self._config.mode = str(self._mode_combo.currentData() or "wifi")
        tcp = self._tcp_edit.text().strip()
        if tcp:
            self._config.tcp_address = tcp

        port_data = self._port_combo.currentData()
        if port_data is not None:
            self._config.serial_port = str(port_data)
        else:
            txt = self._port_combo.currentText().strip()
            self._config.serial_port = "" if txt in ("", "自动探测") else txt.split()[0]

        self._config.city = self._city_edit.text().strip()
        self._config.minimize_to_tray_on_close = self._close_tray_chk.isChecked()
        set_autostart_enabled(self._autostart_chk.isChecked())
        self.accept()

    def result_config(self) -> AppConfig:
        return self._config
