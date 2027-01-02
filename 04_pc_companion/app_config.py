"""
桌面四季（Pocket Seasons）Windows 桌面伴侣配置持久化与开机自启管理。
"""

from __future__ import annotations

import json
import os
import re
import sys
import tempfile
from dataclasses import asdict, dataclass
from pathlib import Path
from typing import Optional

from env_store import default_app_data_dir
from transport import parse_host_port

AUTOSTART_APP_NAME = "PocketSeasonsCompanion"
AUTOSTART_REG_PATH = r"Software\Microsoft\Windows\CurrentVersion\Run"

_VALID_SERIAL_RE = re.compile(r"^(COM\d{1,3}|/dev/[\w.\-/]+)$", re.IGNORECASE)


def validate_serial_port_text(text: str) -> str:
    """校验手填串口名（空串表示自动探测）；非法值抛出 ValueError。"""
    s = (text or "").strip()
    if not s:
        return ""
    if not _VALID_SERIAL_RE.match(s):
        raise ValueError(f"无效的串口名称：{s!r}（示例：COM3 或 /dev/ttyUSB0）")
    if s.upper().startswith("COM"):
        num = int(s[3:])
        if num < 1 or num > 256:
            raise ValueError(f"串口号超出范围：{s!r}")
        return f"COM{num}"
    return s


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
    chart_range_hours: float = 8.0
    chart_normalized: bool = False
    minimize_to_tray_on_close: bool = True
    # 云端增量同步配置（桌面端唯一环境数据来源；READ_TOKEN 由 Windows DPAPI 单独加密存储，不写入本 JSON）
    cloud_sync_enabled: bool = True
    cloud_base_url: str = "https://8.235.86.75"
    cloud_device_id: str = "pocket-seasons-01"
    cloud_ca_file: str = ""
    cloud_poll_interval_sec: float = 30.0
    cloud_initial_days: int = 30

    def effective_wifi_security(self) -> str:
        """返回当前 Wi-Fi 配置实际生效的安全模式：plain | tls | mtls。"""
        if self.cert_file or self.key_file:
            return "mtls"
        if self.tls_enabled or self.ca_file:
            return "tls"
        return "plain"

    def active_link_key(self) -> tuple:
        """返回影响当前活动链路的最小参数集，用于判断是否需要触发重连。"""
        if self.mode == "wifi":
            return (
                "wifi",
                self.tcp_address.strip(),
                bool(self.tls_enabled),
                self.ca_file.strip(),
                self.cert_file.strip(),
                self.key_file.strip(),
                self.tls_server_name.strip(),
            )
        return ("serial", self.serial_port.strip(), int(self.baudrate))

    def validate(self, *, check_cert_files: bool = True, strict_tls_fields: bool = False) -> None:
        """按当前模式校验活动链路参数；非法时抛出 ValueError。"""
        if self.mode not in ("wifi", "serial"):
            raise ValueError(f"不支持的连接模式：{self.mode!r}")

        if self.mode == "wifi":
            parse_host_port(self.tcp_address)
            sec = self.effective_wifi_security()
            if sec in ("tls", "mtls"):
                if strict_tls_fields and not self.tls_server_name.strip():
                    raise ValueError("启用 TLS/mTLS 时请填写服务端名称（SNI / 证书主机名）")
                if self.ca_file.strip() and check_cert_files and not Path(self.ca_file.strip()).is_file():
                    raise ValueError(f"CA 证书文件不存在：{self.ca_file}")
                if sec == "mtls":
                    if not self.cert_file.strip() or not self.key_file.strip():
                        raise ValueError("mTLS 双向认证必须同时指定客户端证书与私钥文件")
                    if check_cert_files:
                        if not Path(self.cert_file.strip()).is_file():
                            raise ValueError(f"客户端证书文件不存在：{self.cert_file}")
                        if not Path(self.key_file.strip()).is_file():
                            raise ValueError(f"客户端私钥文件不存在：{self.key_file}")
        else:
            self.serial_port = validate_serial_port_text(self.serial_port)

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
            if abs(float(cfg.chart_range_hours) - 6.0) < 1e-3:
                cfg.chart_range_hours = 8.0
            return cfg
        except Exception:
            return cls()

    def save(self, path: Optional[Path] = None) -> None:
        """原子写入配置 JSON（先写同目录临时文件再 os.replace，避免半写损坏）。"""
        cfg_path = path or self.config_path()
        cfg_path.parent.mkdir(parents=True, exist_ok=True)
        payload = json.dumps(asdict(self), ensure_ascii=False, indent=2)
        tmp_path: Optional[Path] = None
        try:
            fd, tmp_name = tempfile.mkstemp(
                prefix=".config_",
                suffix=".tmp",
                dir=str(cfg_path.parent),
            )
            tmp_path = Path(tmp_name)
            with os.fdopen(fd, "w", encoding="utf-8") as f:
                f.write(payload)
                f.flush()
            os.replace(str(tmp_path), str(cfg_path))
            tmp_path = None
        finally:
            if tmp_path is not None:
                try:
                    tmp_path.unlink(missing_ok=True)
                except Exception:
                    pass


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
        return is_autostart_enabled() == bool(enabled)
    except Exception:
        return False
