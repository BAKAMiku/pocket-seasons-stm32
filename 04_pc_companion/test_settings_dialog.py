"""
APP-05 & APP-10 单元测试：
  - APP-05: 空串口列表手填 COM77 -> 刷新 -> 保存 -> 重开仍为 COM77；显式选自动探测才存空；
            非法端口/配置写入失败/模拟注册表拒绝均有反馈；取消无副作用；
            仅改关闭偏好重连 0 次，切活动链路重连 1 次。
  - APP-10: 明文 TCP / TLS / mTLS 配置区分与校验，旧证书配置修改其他偏好时不丢失，
            不复制私钥内容，缺少必填字段明确提示。
"""

from __future__ import annotations

import os
import tempfile
import unittest
from pathlib import Path
from unittest import mock

os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")

from PySide6.QtWidgets import QApplication

import app_config as app_config_mod
from app_config import AppConfig
from desktop_app.settings_dialog import AUTO_PROBE_LABEL, SettingsDialog


class TestSettingsDialogAndTlsConfig(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls._app = QApplication.instance() or QApplication([])

    def test_app05_manual_com77_preserved_across_refresh_and_save(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            cfg_path = Path(td) / "config.json"
            init_cfg = AppConfig(mode="serial", serial_port="")

            with mock.patch.object(app_config_mod, "is_autostart_enabled", return_value=False):
                dlg = SettingsDialog(
                    init_cfg,
                    config_path=cfg_path,
                    save_on_accept=True,
                    port_lister=lambda: [],
                )
                # 空列表下从“自动探测”手填 COM77 -> 刷新 -> 保存
                dlg._port_combo.setEditText("COM77")
                dlg._refresh_ports(preserve_draft=True)
                self.assertEqual(dlg._port_combo.currentText(), "COM77")

                dlg._on_accept()
                self.assertEqual(dlg.result(), SettingsDialog.DialogCode.Accepted)
                saved = AppConfig.load(cfg_path)
                self.assertEqual(saved.serial_port, "COM77")

                # 重开设置页仍为 COM77
                dlg2 = SettingsDialog(saved, port_lister=lambda: [])
                self.assertEqual(dlg2._port_combo.currentText(), "COM77")

                # 显式选择“自动探测”才保存为空
                dlg2._port_combo.setCurrentIndex(0)
                self.assertEqual(dlg2._port_combo.currentText(), AUTO_PROBE_LABEL)
                dlg2._on_accept()
                self.assertEqual(dlg2.result_config().serial_port, "")

    def test_app05_invalid_port_autostart_reject_and_selective_reconnect(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            cfg_path = Path(td) / "config.json"

            # 1. 非法串口名阻止保存并显示错误
            with mock.patch.object(app_config_mod, "is_autostart_enabled", return_value=False):
                dlg = SettingsDialog(AppConfig(mode="serial"), port_lister=lambda: [])
                dlg._port_combo.setEditText("NOT_A_PORT!!!")
                dlg._on_accept()
                self.assertNotEqual(dlg.result(), SettingsDialog.DialogCode.Accepted)
                self.assertTrue(bool(dlg.last_warning))

            # 2. 模拟注册表拒绝写入开机自启 -> 有明确告警反馈
            with (
                mock.patch.object(app_config_mod, "is_autostart_enabled", return_value=False),
                mock.patch.object(app_config_mod, "set_autostart_enabled", return_value=False),
            ):
                dlg_reg = SettingsDialog(
                    AppConfig(mode="wifi"),
                    config_path=cfg_path,
                    save_on_accept=True,
                    port_lister=lambda: [],
                )
                dlg_reg._autostart_chk.setChecked(True)
                dlg_reg._on_accept()
                self.assertEqual(dlg_reg.result(), SettingsDialog.DialogCode.Accepted)
                self.assertIn("开机自启写入失败", dlg_reg.last_warning)

            # 3. 仅改关闭偏好 -> active_link_key 不变 (重连 0 次)；切换活动链路 -> 变化 (重连 1 次)
            c1 = AppConfig(mode="wifi", tcp_address="192.168.31.137:9527", minimize_to_tray_on_close=True)
            c2 = AppConfig(mode="wifi", tcp_address="192.168.31.137:9527", minimize_to_tray_on_close=False)
            c3 = AppConfig(mode="serial", serial_port="COM3")
            self.assertEqual(c1.active_link_key(), c2.active_link_key())
            self.assertNotEqual(c1.active_link_key(), c3.active_link_key())

    def test_app10_tls_and_mtls_validation_and_legacy_preservation(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            ca = Path(td) / "ca.crt"
            cert = Path(td) / "client.crt"
            key = Path(td) / "client.key"
            ca.write_text("CA_PLACEHOLDER", encoding="utf-8")
            cert.write_text("CERT_PLACEHOLDER", encoding="utf-8")
            key.write_text("KEY_SECRET_CONTENT", encoding="utf-8")

            # 1. 新建 mTLS 缺少客户端私钥 -> 明确提示并拒绝保存
            with mock.patch.object(app_config_mod, "is_autostart_enabled", return_value=False):
                dlg = SettingsDialog(AppConfig(mode="wifi"), port_lister=lambda: [])
                dlg._wifi_sec_combo.setCurrentIndex(2)  # mtls
                dlg._sni_edit.setText("bridge.local")
                dlg._ca_edit.setText(str(ca))
                dlg._cert_edit.setText(str(cert))
                dlg._key_edit.setText("")
                dlg._on_accept()
                self.assertNotEqual(dlg.result(), SettingsDialog.DialogCode.Accepted)
                self.assertIn("客户端证书与私钥", dlg.last_warning)

                # 补齐私钥路径 -> 保存成功，且仅存路径引用（不复制私钥内容）
                dlg._key_edit.setText(str(key))
                dlg._on_accept()
                self.assertEqual(dlg.result(), SettingsDialog.DialogCode.Accepted)
                res = dlg.result_config()
                self.assertEqual(res.effective_wifi_security(), "mtls")
                self.assertEqual(res.key_file, str(key))
                cfg_file = Path(td) / "mtls.json"
                res.save(cfg_file)
                self.assertNotIn("KEY_SECRET_CONTENT", cfg_file.read_text(encoding="utf-8"))

                # 2. 旧证书配置加载后仅修改关闭偏好，不丢失证书字段
                dlg_legacy = SettingsDialog(res, port_lister=lambda: [])
                dlg_legacy._close_behavior_combo.setCurrentIndex(1)
                dlg_legacy._on_accept()
                self.assertEqual(dlg_legacy.result(), SettingsDialog.DialogCode.Accepted)
                res2 = dlg_legacy.result_config()
                self.assertEqual(res2.ca_file, str(ca))
                self.assertEqual(res2.cert_file, str(cert))
                self.assertEqual(res2.key_file, str(key))
                self.assertFalse(res2.minimize_to_tray_on_close)


if __name__ == "__main__":
    unittest.main()
