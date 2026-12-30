"""
桌面四季（Pocket Seasons）Windows 桌面伴侣配置持久化与开机自启管理。
"""

from __future__ import annotations

import json
import os
import sys
from dataclasses import asdict, dataclass
from pathlib import Path
from typing import Optional

from env_store import default_app_data_dir

AUTOSTART_APP_NAME = "PocketSeasonsCompanion"
AUTOSTART_REG_PATH = r"Software\Microsoft\Windows\CurrentVersion\Run"


@dataclass
class AppConfig:
    mode: str = "wifi"                      # "wifi" | "serial"
    tcp_address: str = "192.168.31.137:9527"
    serial_port: str = ""                   # 空字符串表示自动探测 COM 口
    baudrate: int = 115200
    city: str = ""                          # 空字符串表示按 IP 自动定位
    interval_sec: float = 1.0
    tls_enabled: bool = False
    ca_file: str = ""
    cert_file: str = ""
    key_file: str = ""
    tls_server_name: str = ""
    chart_range_hours: float = 24.0
    chart_normalized: bool = False
    minimize_to_tray_on_close: bool = True

    @classmethod
    def config_path(cls) -> Path:
        return default_app_data_dir() / "config.json"

    @classmethod
    def load(cls, path: Optional[Path] = None) -> "AppConfig":
        cfg_path = path or cls.config_path()
        if not cfg_path.exists():
            return cls()
        try:
            raw = json.loads(cfg_path.read_text(encoding="utf-8"))
            if not isinstance(raw, dict):
                return cls()
            valid_keys = {f.name for f in cls.__dataclass_fields__.values()}
            filtered = {k: v for k, v in raw.items() if k in valid_keys}
            cfg = cls(**filtered)
            if cfg.mode not in ("wifi", "serial"):
                cfg.mode = "wifi"
            if not cfg.tcp_address:
                cfg.tcp_address = "192.168.31.137:9527"
            return cfg
        except Exception:
            return cls()

    def save(self, path: Optional[Path] = None) -> None:
        cfg_path = path or self.config_path()
        cfg_path.parent.mkdir(parents=True, exist_ok=True)
        cfg_path.write_text(
            json.dumps(asdict(self), ensure_ascii=False, indent=2),
            encoding="utf-8",
        )


def _resolve_pythonw_executable() -> str:
    exe = Path(sys.executable)
    if exe.name.lower() == "python.exe":
        pyw = exe.with_name("pythonw.exe")
        if pyw.exists():
            return str(pyw)
    return str(exe)


def build_autostart_command(launcher_path: Optional[Path] = None) -> str:
    """构造写入 Windows HKCU Run 的无黑框托盘静默启动命令。"""
    if getattr(sys, "frozen", False):
        return f'"{sys.executable}" --minimized'
    script = launcher_path or (Path(__file__).resolve().parent / "launch_companion.pyw")
    pyw = _resolve_pythonw_executable()
    return f'"{pyw}" "{script}" --minimized'


def is_autostart_enabled() -> bool:
    if os.name != "nt":
        return False
    try:
        import winreg

        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, AUTOSTART_REG_PATH, 0, winreg.KEY_READ) as key:
            val, _ = winreg.QueryValueEx(key, AUTOSTART_APP_NAME)
            return bool(str(val).strip())
    except FileNotFoundError:
        return False
    except Exception:
        return False


def set_autostart_enabled(enabled: bool, launcher_path: Optional[Path] = None) -> bool:
    if os.name != "nt":
        return False
    try:
        import winreg

        with winreg.OpenKey(
            winreg.HKEY_CURRENT_USER,
            AUTOSTART_REG_PATH,
            0,
            winreg.KEY_SET_VALUE,
        ) as key:
            if enabled:
                cmd = build_autostart_command(launcher_path)
                winreg.SetValueEx(key, AUTOSTART_APP_NAME, 0, winreg.REG_SZ, cmd)
            else:
                try:
                    winreg.DeleteValue(key, AUTOSTART_APP_NAME)
                except FileNotFoundError:
                    pass
        return True
    except Exception:
        return False
