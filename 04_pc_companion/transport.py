"""
桌面四季（Pocket Seasons）PC 伴侣端统一字节传输层（阶段 2：有线串口 + 局域网 TCP/TLS）。

设计原则（对齐《桌面四季_STM32整机指导手册》§05 与 SSOT §4.1）：
  1. SerialTransport 与 TcpTlsTransport 共用同一套非阻塞读写接口，均须先通过 0x01 -> 0x82 握手门禁。
  2. SerialTransport 打开前强制 DTR=False, RTS=False，防止 CH340 一键下载电路误复位。
  3. TcpTlsTransport 支持局域网明文 TCP（仅联调）与 TLS/mTLS 双向认证（推荐日常），
     正确处理 SSLSocket.pending() 避免内部解密缓冲饿死；连接失败绝不回退抢占串口。
"""

from __future__ import annotations

import select
import socket
import ssl
from dataclasses import dataclass
from typing import Optional

import serial


class TransportError(OSError):
    """传输层连接失败、读写错误或对端断开异常。"""


class ByteTransport:
    """串口与 TCP/TLS 共用的最小非阻塞字节流抽象。"""

    label: str = "transport"

    @property
    def is_open(self) -> bool:
        raise NotImplementedError

    def write(self, data: bytes) -> int:
        raise NotImplementedError

    def read_available(self, max_bytes: int = 4096) -> bytes:
        """非阻塞读取当前已到达字节；无数据返回 b''，对端断开抛出 TransportError。"""
        raise NotImplementedError

    def close(self) -> None:
        raise NotImplementedError

    def __enter__(self) -> "ByteTransport":
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        self.close()


class SerialTransport(ByteTransport):
    """有线串口传输（封装 pyserial，保留 DTR=False / RTS=False 防误复位铁律）。"""

    def __init__(
        self,
        port: str,
        baudrate: int = 115200,
        timeout: float = 0.02,
        write_timeout: float = 0.2,
        serial_factory=serial.Serial,
    ) -> None:
        self.label = f"serial:{port}"
        ser = serial_factory()
        ser.port = port
        ser.baudrate = baudrate
        ser.timeout = timeout
        ser.write_timeout = write_timeout
        # 正点原子 CH340 一键下载电路：DTR=False & RTS=False 保持 Q2 截止，绝不误复位
        ser.dtr = False
        ser.rts = False
        try:
            ser.open()
        except (serial.SerialException, OSError) as exc:
            raise TransportError(f"串口 {port} 打开失败: {exc}") from exc
        self._ser = ser

    @property
    def raw_serial(self):
        return self._ser

    @property
    def is_open(self) -> bool:
        return bool(getattr(self._ser, "is_open", False))

    def write(self, data: bytes) -> int:
        try:
            return int(self._ser.write(data))
        except (serial.SerialException, OSError) as exc:
            raise TransportError(f"{self.label} 写入失败: {exc}") from exc

    def read_available(self, max_bytes: int = 4096) -> bytes:
        try:
            avail = int(getattr(self._ser, "in_waiting", 0))
            if avail <= 0:
                return b""
            return bytes(self._ser.read(min(avail, max_bytes)))
        except (serial.SerialException, OSError) as exc:
            raise TransportError(f"{self.label} 读取失败: {exc}") from exc

    def close(self) -> None:
        try:
            self._ser.close()
        except Exception:
            pass


@dataclass
class TlsConfig:
    enabled: bool = False
    ca_file: Optional[str] = None
    cert_file: Optional[str] = None
    key_file: Optional[str] = None
    server_hostname: Optional[str] = None


def parse_host_port(spec: str, default_port: int = 9527) -> tuple[str, int]:
    """解析 'host:port' 或 'host'（支持 IPv4 / 域名）。"""
    text = spec.strip()
    if not text:
        raise ValueError("TCP 目标地址不能为空")
    if ":" in text:
        host, port_s = text.rsplit(":", 1)
        host = host.strip()
        port = int(port_s.strip())
    else:
        host = text
        port = default_port
    if not host or not (1 <= port <= 65535):
        raise ValueError(f"无效的 TCP 地址: {spec!r}")
    return host, port


def build_client_ssl_context(tls: TlsConfig) -> ssl.SSLContext:
    """构建严格校验服务端证书与可选客户端 mTLS 证书的 SSLContext（TLS 1.2+）。"""
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    ctx.minimum_version = ssl.TLSVersion.TLSv1_2
    ctx.verify_mode = ssl.CERT_REQUIRED
    ctx.check_hostname = bool(tls.server_hostname)

    if tls.ca_file:
        ctx.load_verify_locations(cafile=tls.ca_file)
    else:
        ctx.load_default_certs(ssl.Purpose.SERVER_AUTH)

    if tls.cert_file:
        ctx.load_cert_chain(certfile=tls.cert_file, keyfile=tls.key_file)
    return ctx


class TcpTlsTransport(ByteTransport):
    """局域网 TCP / mTLS 无线串口桥传输。"""

    def __init__(
        self,
        host: str,
        port: int,
        tls: Optional[TlsConfig] = None,
        connect_timeout: float = 3.0,
        write_timeout: float = 1.0,
    ) -> None:
        self._tls_enabled = bool(tls and tls.enabled)
        scheme = "tls" if self._tls_enabled else "tcp"
        self.label = f"{scheme}://{host}:{port}"
        self._sock: Optional[socket.socket] = None

        try:
            raw_sock = socket.create_connection((host, port), timeout=connect_timeout)
            raw_sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            raw_sock.setsockopt(socket.SOL_SOCKET, socket.SO_KEEPALIVE, 1)
            raw_sock.settimeout(write_timeout)

            if self._tls_enabled and tls is not None:
                ctx = build_client_ssl_context(tls)
                server_name = tls.server_hostname if tls.server_hostname else None
                sock: socket.socket = ctx.wrap_socket(raw_sock, server_hostname=server_name)
            else:
                sock = raw_sock
            self._sock = sock
        except (OSError, ssl.SSLError) as exc:
            try:
                raw_sock.close()  # type: ignore[possibly-undefined]
            except Exception:
                pass
            raise TransportError(f"{self.label} 连接失败: {exc}") from exc

    @property
    def is_open(self) -> bool:
        return self._sock is not None

    def write(self, data: bytes) -> int:
        if self._sock is None:
            raise TransportError(f"{self.label} 已关闭")
        try:
            self._sock.sendall(data)
            return len(data)
        except (OSError, ssl.SSLError) as exc:
            raise TransportError(f"{self.label} 写入失败: {exc}") from exc

    def read_available(self, max_bytes: int = 4096) -> bytes:
        if self._sock is None:
            raise TransportError(f"{self.label} 已关闭")
        try:
            # 对 SSLSocket 必须先检查 OpenSSL 内部已解密缓冲，避免 select 漏读
            has_ssl_pending = (
                isinstance(self._sock, ssl.SSLSocket) and self._sock.pending() > 0
            )
            if not has_ssl_pending:
                rlist, _, _ = select.select([self._sock], [], [], 0.0)
                if not rlist:
                    return b""
            chunk = self._sock.recv(max_bytes)
            if chunk == b"":
                raise TransportError(f"{self.label} 对端已断开连接")
            return chunk
        except ssl.SSLWantReadError:
            return b""
        except (OSError, ssl.SSLError) as exc:
            raise TransportError(f"{self.label} 读取失败: {exc}") from exc

    def close(self) -> None:
        if self._sock is not None:
            try:
                self._sock.close()
            except Exception:
                pass
            self._sock = None
