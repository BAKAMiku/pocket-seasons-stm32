"""
桌面四季（Pocket Seasons）设置对话框（APP-05 / APP-06 / APP-10）：
  - 修正手填串口被保存为自动探测的问题，刷新保留草稿；
  - 在 Wi-Fi 高级设置中区分明文 TCP / TLS / mTLS，仅保存证书文件路径引用，不复制私钥内容；
  - 保存前按活动模式校验字段，原子保存配置，自启仅在变更时写入并回读验证；
  - 明确关闭窗口偏好为“关闭到托盘 / 完全退出”，并在设置页展示数据库路径。
"""

from __future__ import annotations

import os
from pathlib import Path
from typing import Callable, Optional

from PySide6.QtCore import Qt
from PySide6.QtWidgets import (
    QCheckBox,
    QComboBox,
    QDialog,
    QDialogButtonBox,
    QFileDialog,
    QFormLayout,
    QGroupBox,
    QHBoxLayout,
    QLabel,
    QLineEdit,
    QMessageBox,
    QPushButton,
    QVBoxLayout,
)
from serial.tools import list_ports

import app_config as app_config_mod
from app_config import AppConfig, validate_serial_port_text
from cloud_credentials import load_cloud_read_token, save_cloud_read_token
from env_store import default_app_data_dir, default_db_path

AUTO_PROBE_LABEL = "自动探测"


class SettingsDialog(QDialog):
    def __init__(
        self,
        config: AppConfig,
        parent=None,
        *,
        db_path: Optional[Path | str] = None,
        config_path: Optional[Path] = None,
        active_conn_summary: str = "",
        save_on_accept: bool = False,
        port_lister: Optional[Callable[[], list]] = None,
    ) -> None:
        super().__init__(parent)
        self.setWindowTitle("桌面四季 · 连接与偏好设置")
        self.setMinimumWidth(500)
        self._orig_config = AppConfig(**config.__dict__)
        self._config = AppConfig(**config.__dict__)
        self._config_path = config_path
        self._save_on_accept = save_on_accept
        self._port_lister = port_lister or list_ports.comports
        self._initial_autostart = bool(app_config_mod.is_autostart_enabled())
        self.last_warning: str = ""

        self.setStyleSheet(
            """
            QDialog { background: #0F172A; color: #E2E8F0; }
            QLabel { color: #CBD5E1; font-size: 13px; }
            QGroupBox {
                color: #94A3B8; font-size: 12px; font-weight: 600;
                border: 1px solid #334155; border-radius: 8px;
                margin-top: 8px; padding-top: 12px;
            }
            QGroupBox::title { subcontrol-origin: margin; left: 10px; padding: 0 4px; }
            QLineEdit, QComboBox {
                background: #1E293B; color: #F8FAFC; border: 1px solid #334155;
                border-radius: 6px; padding: 5px 8px; font-size: 13px;
            }
            QLineEdit:focus, QComboBox:focus { border-color: #3B82F6; }
            QCheckBox { color: #E2E8F0; font-size: 13px; spacing: 6px; }
            QPushButton {
                background: #1E293B; color: #E2E8F0; border: 1px solid #334155;
                border-radius: 6px; padding: 5px 12px; font-size: 12px;
            }
            QPushButton:hover { background: #263449; border-color: #64748B; }
            """
        )

        root = QVBoxLayout(self)
        root.setSpacing(12)

        # 当前生效连接方式提示
        eff_sec = self._config.effective_wifi_security()
        sec_cn = {"plain": "明文 TCP", "tls": "TLS 单向认证", "mtls": "mTLS 双向认证"}.get(eff_sec, eff_sec)
        mode_desc = (
            f"Wi-Fi ({sec_cn}) · {self._config.tcp_address}"
            if self._config.mode == "wifi"
            else f"有线串口 · {self._config.serial_port or AUTO_PROBE_LABEL}"
        )
        summary_text = active_conn_summary or f"当前配置方式：{mode_desc}"
        self._lbl_effective = QLabel(summary_text)
        self._lbl_effective.setStyleSheet(
            "background: #1E293B; color: #93C5FD; border: 1px solid #334155; "
            "border-radius: 6px; padding: 6px 10px; font-size: 12px;"
        )
        root.addWidget(self._lbl_effective)

        form = QFormLayout()
        form.setSpacing(10)

        self._mode_combo = QComboBox()
        self._mode_combo.addItem("Wi-Fi 无线串口桥（仅 PC 监控推送与控音）", "wifi")
        self._mode_combo.addItem("有线串口 (USB / CH340)", "serial")
        self._mode_combo.setCurrentIndex(0 if self._config.mode == "wifi" else 1)
        self._mode_combo.currentIndexChanged.connect(self._update_field_visibility)
        form.addRow("连接模式：", self._mode_combo)

        self._tcp_edit = QLineEdit(self._config.tcp_address)
        self._tcp_edit.setPlaceholderText("例如 192.168.31.137:9527")
        form.addRow("Wi-Fi 桥地址：", self._tcp_edit)

        self._wifi_sec_combo = QComboBox()
        self._wifi_sec_combo.addItem("明文 TCP（局域网联调）", "plain")
        self._wifi_sec_combo.addItem("TLS 单向认证（校验服务端证书）", "tls")
        self._wifi_sec_combo.addItem("mTLS 双向证书认证（校验服务端 + 客户端证书）", "mtls")
        sec_idx = {"plain": 0, "tls": 1, "mtls": 2}.get(eff_sec, 0)
        self._wifi_sec_combo.setCurrentIndex(sec_idx)
        self._wifi_sec_combo.currentIndexChanged.connect(self._update_field_visibility)
        form.addRow("Wi-Fi 传输安全：", self._wifi_sec_combo)

        port_row = QHBoxLayout()
        self._port_combo = QComboBox()
        self._port_combo.setEditable(True)
        self._refresh_ports(initial_port=self._config.serial_port)
        port_row.addWidget(self._port_combo, 1)
        btn_refresh = QPushButton("刷新")
        btn_refresh.clicked.connect(lambda: self._refresh_ports(preserve_draft=True))
        port_row.addWidget(btn_refresh)
        form.addRow("有线串口：", port_row)

        root.addLayout(form)

        # Wi-Fi TLS / mTLS 高级证书分组（仅保存文件路径引用，绝不复制私钥内容）
        self._tls_group = QGroupBox("Wi-Fi TLS / mTLS 认证配置（仅保存文件路径引用）")
        tls_form = QFormLayout(self._tls_group)
        tls_form.setSpacing(8)

        self._sni_edit = QLineEdit(self._config.tls_server_name)
        self._sni_edit.setPlaceholderText("例如 pocket-seasons-bridge.local")
        tls_form.addRow("服务端名称 (SNI)：", self._sni_edit)

        self._ca_edit, ca_row = self._make_file_picker(self._config.ca_file, "选择 CA 证书 (*.crt *.pem)")
        tls_form.addRow("CA 证书文件：", ca_row)

        self._cert_edit, cert_row = self._make_file_picker(self._config.cert_file, "选择客户端证书 (*.crt *.pem)")
        tls_form.addRow("客户端证书：", cert_row)

        self._key_edit, key_row = self._make_file_picker(self._config.key_file, "选择客户端私钥 (*.key *.pem)")
        tls_form.addRow("客户端私钥：", key_row)

        root.addWidget(self._tls_group)

        # 云端环境数据增量同步分组（GCP 后端 · 桌面端唯一环境数据来源，READ_TOKEN 经 DPAPI 单独加密存储）
        self._cloud_group = QGroupBox("云端环境数据同步 (GCP · 唯一环境数据源)")
        cloud_form = QFormLayout(self._cloud_group)
        cloud_form.setSpacing(8)

        self._cloud_enable_chk = QCheckBox("已启用云端同步（已移除 Wi-Fi 环境数据拉取）")
        self._cloud_enable_chk.setChecked(True)
        self._cloud_enable_chk.setEnabled(False)
        cloud_form.addRow("", self._cloud_enable_chk)

        self._cloud_url_edit = QLineEdit(self._config.cloud_base_url)
        self._cloud_url_edit.setPlaceholderText("例如 https://8.235.86.75")
        cloud_form.addRow("云端地址：", self._cloud_url_edit)

        self._cloud_dev_edit = QLineEdit(self._config.cloud_device_id)
        self._cloud_dev_edit.setPlaceholderText("例如 pocket-seasons-01")
        cloud_form.addRow("设备 ID：", self._cloud_dev_edit)

        self._cloud_ca_edit, cloud_ca_row = self._make_file_picker(
            self._config.cloud_ca_file, "选择云端 Root CA 证书 (*.crt *.pem)"
        )
        cloud_form.addRow("云端 Root CA：", cloud_ca_row)

        self._cloud_token_edit = QLineEdit()
        self._cloud_token_edit.setEchoMode(QLineEdit.EchoMode.Password)
        has_saved_token = bool(load_cloud_read_token())
        self._cloud_token_edit.setPlaceholderText(
            "已通过 Windows DPAPI 加密保存（留空保持不变）" if has_saved_token else "填入云端 READ_TOKEN（加密保存）"
        )
        cloud_form.addRow("只读令牌：", self._cloud_token_edit)

        root.addWidget(self._cloud_group)

        # 通用偏好
        pref_form = QFormLayout()
        pref_form.setSpacing(8)

        self._city_edit = QLineEdit(self._config.city)
        self._city_edit.setPlaceholderText("留空自动 IP 定位；支持城市名或 30.67,104.07")
        pref_form.addRow("天气城市：", self._city_edit)

        self._close_behavior_combo = QComboBox()
        self._close_behavior_combo.addItem("关闭到系统托盘（后台继续采集）", True)
        self._close_behavior_combo.addItem("完全退出程序（释放设备与端口）", False)
        self._close_behavior_combo.setCurrentIndex(0 if self._config.minimize_to_tray_on_close else 1)
        pref_form.addRow("关闭主窗口时：", self._close_behavior_combo)

        self._autostart_chk = QCheckBox("开机自动启动并静默最小化到系统托盘")
        self._autostart_chk.setChecked(self._initial_autostart)
        pref_form.addRow("", self._autostart_chk)

        root.addLayout(pref_form)

        # 数据文件与目录入口
        actual_db = str(db_path) if db_path is not None else str(default_db_path())
        data_dir = str(Path(actual_db).parent if db_path is not None else default_app_data_dir())
        data_row = QHBoxLayout()
        lbl_dir = QLabel(f"数据库文件：{actual_db}")
        lbl_dir.setStyleSheet("color: #94A3B8; font-size: 11px;")
        lbl_dir.setTextInteractionFlags(Qt.TextInteractionFlag.TextSelectableByMouse)
        lbl_dir.setWordWrap(True)
        data_row.addWidget(lbl_dir, 1)
        btn_open_dir = QPushButton("打开目录")
        btn_open_dir.clicked.connect(lambda: os.startfile(data_dir) if os.name == "nt" else None)
        data_row.addWidget(btn_open_dir)
        root.addLayout(data_row)

        self._lbl_error = QLabel("")
        self._lbl_error.setWordWrap(True)
        self._lbl_error.setStyleSheet("color: #F87171; font-size: 12px;")
        self._lbl_error.hide()
        root.addWidget(self._lbl_error)

        buttons = QDialogButtonBox(
            QDialogButtonBox.StandardButton.Ok | QDialogButtonBox.StandardButton.Cancel
        )
        buttons.button(QDialogButtonBox.StandardButton.Ok).setText("保存并应用")
        buttons.button(QDialogButtonBox.StandardButton.Cancel).setText("取消")
        buttons.accepted.connect(self._on_accept)
        buttons.rejected.connect(self.reject)
        root.addWidget(buttons)

        self._update_field_visibility()

    def _make_file_picker(self, initial: str, title: str) -> tuple[QLineEdit, QHBoxLayout]:
        row = QHBoxLayout()
        edit = QLineEdit(initial)
        btn = QPushButton("浏览...")
        btn.clicked.connect(lambda: self._browse_file(edit, title))
        row.addWidget(edit, 1)
        row.addWidget(btn)
        return edit, row

    def _browse_file(self, edit: QLineEdit, title: str) -> None:
        start_dir = str(Path(edit.text().strip()).parent) if edit.text().strip() else ""
        path, _ = QFileDialog.getOpenFileName(self, title, start_dir, "证书/密钥文件 (*.crt *.pem *.key);;所有文件 (*.*)")
        if path:
            edit.setText(path)

    def _update_field_visibility(self) -> None:
        is_wifi = str(self._mode_combo.currentData() or "wifi") == "wifi"
        sec = str(self._wifi_sec_combo.currentData() or "plain")
        self._tcp_edit.setEnabled(is_wifi)
        self._wifi_sec_combo.setEnabled(is_wifi)
        self._port_combo.setEnabled(not is_wifi)

        show_tls = is_wifi and sec in ("tls", "mtls")
        self._tls_group.setVisible(show_tls)
        is_mtls = sec == "mtls"
        self._cert_edit.setEnabled(is_mtls)
        self._key_edit.setEnabled(is_mtls)

        cloud_on = self._cloud_enable_chk.isChecked()
        self._cloud_url_edit.setEnabled(cloud_on)
        self._cloud_dev_edit.setEnabled(cloud_on)
        self._cloud_ca_edit.setEnabled(cloud_on)
        self._cloud_token_edit.setEnabled(cloud_on)

    def _extract_port_draft(self) -> str:
        """仅当当前编辑文本与所选项显示文本完全一致时取 itemData，否则按手填串口解析。"""
        txt = self._port_combo.currentText().strip()
        idx = self._port_combo.currentIndex()
        if idx >= 0 and txt == self._port_combo.itemText(idx).strip():
            data = self._port_combo.itemData(idx)
            if data is not None:
                return str(data).strip()
        if not txt or txt == AUTO_PROBE_LABEL:
            return ""
        return txt.split()[0]

    def _refresh_ports(self, *, initial_port: Optional[str] = None, preserve_draft: bool = False) -> None:
        if preserve_draft:
            draft = self._extract_port_draft()
        else:
            draft = initial_port if initial_port is not None else self._config.serial_port

        self._port_combo.blockSignals(True)
        try:
            self._port_combo.clear()
            self._port_combo.addItem(AUTO_PROBE_LABEL, "")
            for p in self._port_lister():
                self._port_combo.addItem(f"{p.device} ({p.description})", p.device)
            if draft:
                idx = self._port_combo.findData(draft)
                if idx >= 0:
                    self._port_combo.setCurrentIndex(idx)
                else:
                    self._port_combo.setCurrentIndex(-1)
                    self._port_combo.setEditText(draft)
            else:
                self._port_combo.setCurrentIndex(0)
        finally:
            self._port_combo.blockSignals(False)

    def _show_error(self, message: str) -> None:
        self.last_warning = message
        self._lbl_error.setText(message)
        self._lbl_error.show()

    def _on_accept(self) -> None:
        self._lbl_error.hide()
        self.last_warning = ""

        candidate = AppConfig(**self._orig_config.__dict__)
        candidate.mode = str(self._mode_combo.currentData() or "wifi")
        candidate.tcp_address = self._tcp_edit.text().strip()
        candidate.city = self._city_edit.text().strip()
        candidate.minimize_to_tray_on_close = bool(self._close_behavior_combo.currentData())
        candidate.cloud_sync_enabled = True
        candidate.cloud_base_url = self._cloud_url_edit.text().strip().rstrip("/")
        candidate.cloud_device_id = self._cloud_dev_edit.text().strip() or "pocket-seasons-01"
        candidate.cloud_ca_file = self._cloud_ca_edit.text().strip()

        if candidate.cloud_sync_enabled:
            if not candidate.cloud_base_url.startswith(("https://", "http://")):
                self._show_error("启用云端同步时，云端地址必须以 https:// 或 http:// 开头")
                return
            if candidate.cloud_ca_file and not Path(candidate.cloud_ca_file).is_file():
                self._show_error(f"云端 Root CA 文件不存在：{candidate.cloud_ca_file}")
                return

        # 处理串口字段（无论当前模式，均正确解析手填值；仅在串口模式或非空时校验）
        raw_port = self._extract_port_draft()
        if candidate.mode == "serial" or raw_port:
            try:
                candidate.serial_port = validate_serial_port_text(raw_port)
            except ValueError as exc:
                self._show_error(str(exc))
                return
        else:
            candidate.serial_port = ""

        # 处理 Wi-Fi 安全模式字段
        sec = str(self._wifi_sec_combo.currentData() or "plain")
        if candidate.mode == "wifi":
            if sec == "plain":
                candidate.tls_enabled = False
                # 若原本是明文则清空；若用户显式切回明文则关闭 TLS 并清空证书字段以防误触发 TLS
                candidate.ca_file = ""
                candidate.cert_file = ""
                candidate.key_file = ""
                candidate.tls_server_name = ""
            elif sec == "tls":
                candidate.tls_enabled = True
                candidate.tls_server_name = self._sni_edit.text().strip()
                candidate.ca_file = self._ca_edit.text().strip()
                candidate.cert_file = ""
                candidate.key_file = ""
            else:  # mtls
                candidate.tls_enabled = True
                candidate.tls_server_name = self._sni_edit.text().strip()
                candidate.ca_file = self._ca_edit.text().strip()
                candidate.cert_file = self._cert_edit.text().strip()
                candidate.key_file = self._key_edit.text().strip()

        # 仅对新建或修改的 TLS/mTLS 配置强制校验 SNI；若旧证书配置未改仅修改偏好则保留兼容
        tls_changed = (
            candidate.effective_wifi_security() != self._orig_config.effective_wifi_security()
            or candidate.ca_file != self._orig_config.ca_file
            or candidate.cert_file != self._orig_config.cert_file
            or candidate.key_file != self._orig_config.key_file
            or candidate.tls_server_name != self._orig_config.tls_server_name
        )
        try:
            candidate.validate(
                check_cert_files=(candidate.mode == "wifi" and sec in ("tls", "mtls")),
                strict_tls_fields=(candidate.mode == "wifi" and sec in ("tls", "mtls") and tls_changed),
            )
        except ValueError as exc:
            self._show_error(str(exc))
            return

        # 若需要立即原子落盘，先落盘再 accept，写失败时明确提示且不关闭对话框
        if self._save_on_accept:
            try:
                candidate.save(self._config_path)
            except Exception as exc:
                self._show_error(f"保存配置文件失败：{exc}")
                return

        # 开机自启仅在勾选状态变化时写入并回读验证
        want_autostart = self._autostart_chk.isChecked()
        if want_autostart != self._initial_autostart:
            ok = app_config_mod.set_autostart_enabled(want_autostart)
            actual = bool(app_config_mod.is_autostart_enabled())
            self._initial_autostart = actual
            self._autostart_chk.setChecked(actual)
            if not ok or actual != want_autostart:
                actual_cn = "已启用" if actual else "未启用"
                warn = f"开机自启写入失败（当前实际状态：{actual_cn}），其余设置已保留。"
                self.last_warning = warn
                self._lbl_error.setText(warn)
                self._lbl_error.show()

        # 若用户新填了只读令牌，使用 Windows DPAPI 单独加密保存（绝不写入 config.json）
        new_cloud_token = self._cloud_token_edit.text().strip()
        if new_cloud_token:
            try:
                save_cloud_read_token(new_cloud_token)
            except Exception as exc:
                self._show_error(f"加密保存云端只读令牌失败：{exc}")
                return

        self._config = candidate
        self.accept()

    def result_config(self) -> AppConfig:
        return self._config
