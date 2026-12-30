"""阶段 2 本机 TCP / mTLS 无线桥回环单元测试（拆包、粘包、603 B 突发、断线重连、双向认证拒绝）。"""

from __future__ import annotations

import pathlib
import socket
import ssl
import struct
import tempfile
import threading
import time
import unittest
from unittest import mock

import gen_mtls_certs
import pc_monitor
from protocol import (
    Cmd,
    DevEventType,
    FrameParser,
    build_markets,
    build_media_detail,
    build_ram_top5,
    build_sys_stats,
    build_weather,
    encode_frame,
)
from transport import TlsConfig, TransportError


def make_dev_info_frame(seq: int = 0) -> bytes:
    payload = struct.pack("<BBBBHH", 2, 9, 3, 1, 320, 240)
    return encode_frame(Cmd.DEV_INFO, seq, payload)


def make_603b_burst() -> bytes:
    """构造评审基线中的 5 帧 603 B 切页突发流（0x05 + 0x07 + 0x06 + 0x08 + 0x09）。"""
    f05 = build_sys_stats(
        1, 45, 62, 3800, 10240, 16384, 1024000, 512000, 10, 30, 0
    )
    f07 = build_ram_top5(
        2,
        [
            ("chrome_app_1234", 3200),
            ("vscode_editor_1", 1800),
            ("python_worker_1", 640),
            ("spotify_client1", 420),
            ("terminal_host_1", 210),
        ],
    )
    f06 = build_media_detail(
        3,
        play_state=1,
        vol_pct=50,
        muted=False,
        title="A" * 60,
        artist="B" * 40,
        album="C" * 40,
        source="D" * 24,
    )
    f08 = build_weather(
        4, 2026, 12, 30, 2, 1, 15, 14, 9, 19, 55, 12, "Shanghai", "Partly Cloudy"
    )
    f09 = build_markets(
        5,
        [
            ("A50", "12687.0", 85, True, [40, 45, 50, 55, 60, 62, 70, 68, 75, 80]),
            ("QQQ", "520.15", 112, True, [30, 35, 42, 48, 52, 58, 63, 66, 72, 78]),
            ("DJI", "43210", -45, True, [70, 68, 65, 60, 58, 55, 52, 50, 48, 45]),
            ("BTC", "94500", 230, True, [20, 25, 35, 45, 55, 65, 70, 75, 82, 90]),
            ("ETH", "3420.5", -12, True, [52, 50, 51, 49, 48, 50, 49, 48, 49, 48]),
            ("USDCNY", "7.2850", 5, True, [48, 49, 50, 50, 51, 50, 50, 51, 50, 51]),
        ],
    )
    return f05 + f07 + f06 + f08 + f09


class MockBridgeServer:
    """模拟 ESP32-C3 + MiniSTM32 无线桥服务端（单线程本机回环）。"""

    def __init__(self, ssl_ctx: ssl.SSLContext | None = None, send_vol_after_burst: bool = False):
        self._ssl_ctx = ssl_ctx
        self._send_vol_after_burst = send_vol_after_burst
        self._srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._srv.bind(("127.0.0.1", 0))
        self.port = self._srv.getsockname()[1]
        self._srv.listen(2)
        self._srv.settimeout(0.2)
        self._stop = threading.Event()
        self.received_cmds: list[int] = []
        self.crc_errors = 0
        self.handshake_errors = 0
        self.drop_after_handshake = False
        self._thread = threading.Thread(target=self._run, daemon=True)
        self._thread.start()

    def _run(self) -> None:
        while not self._stop.is_set():
            try:
                conn, _ = self._srv.accept()
            except socket.timeout:
                continue
            except OSError:
                break

            try:
                conn.settimeout(0.5)
                if self._ssl_ctx is not None:
                    try:
                        conn = self._ssl_ctx.wrap_socket(conn, server_side=True)
                    except ssl.SSLError:
                        self.handshake_errors += 1
                        conn.close()
                        continue

                parser = FrameParser()
                sent_info = False
                while not self._stop.is_set():
                    try:
                        data = conn.recv(4096)
                    except socket.timeout:
                        continue
                    except OSError:
                        break
                    if not data:
                        break
                    for fr in parser.feed(data):
                        self.received_cmds.append(fr.cmd)
                        if fr.cmd == Cmd.HEARTBEAT and not sent_info:
                            conn.sendall(make_dev_info_frame(seq=1))
                            sent_info = True
                            if self.drop_after_handshake:
                                conn.close()
                                break
                        elif fr.cmd == Cmd.MARKETS and self._send_vol_after_burst:
                            conn.sendall(
                                encode_frame(Cmd.DEV_EVENT, 2, bytes([DevEventType.ROTATE_RIGHT, 1]))
                            )
                self.crc_errors += parser.crc_errors
            finally:
                try:
                    conn.close()
                except Exception:
                    pass

    def close(self) -> None:
        self._stop.set()
        try:
            self._srv.close()
        except Exception:
            pass
        self._thread.join(timeout=1.5)


class TestTransportLoopback(unittest.TestCase):
    def test_tcp_loopback_handshake_burst_chunking_and_reverse_event(self) -> None:
        srv = MockBridgeServer(ssl_ctx=None, send_vol_after_burst=True)
        try:
            label, link, info, seq, parser = pc_monitor.connect_tcp_transport(
                f"127.0.0.1:{srv.port}", tls=None, seq=0, timeout_s=1.0
            )
            self.assertIsNotNone(link)
            self.assertIsNotNone(info)
            self.assertEqual((info.fw_major, info.fw_minor, info.fw_patch), (2, 9, 3))
            self.assertIn("tcp://127.0.0.1", label)

            burst = make_603b_burst()
            self.assertGreaterEqual(len(burst), 500)

            # 分别以 1B 拆包、7B 拆包、整包粘包发送突发数据
            for chunk_size in (1, 7, len(burst)):
                for off in range(0, len(burst), chunk_size):
                    link.write(burst[off : off + chunk_size])

            # 等待对端发回 3 次 0x81 控音事件
            got_events = 0
            deadline = time.monotonic() + 2.0
            while time.monotonic() < deadline and got_events < 3:
                raw = link.read_available()
                if raw:
                    for fr in parser.feed(raw):
                        if fr.cmd == Cmd.DEV_EVENT:
                            got_events += 1
                else:
                    time.sleep(0.01)

            link.close()
            self.assertEqual(got_events, 3)
            self.assertEqual(srv.crc_errors, 0)
            self.assertEqual(srv.received_cmds.count(Cmd.SYS_STATS), 3)
            self.assertEqual(srv.received_cmds.count(Cmd.MARKETS), 3)
        finally:
            srv.close()

    def test_tcp_disconnect_detected_and_never_touches_serial_ports(self) -> None:
        srv = MockBridgeServer(ssl_ctx=None)
        srv.drop_after_handshake = True
        try:
            _, link, info, _, _ = pc_monitor.connect_tcp_transport(
                f"127.0.0.1:{srv.port}", tls=None, seq=0, timeout_s=1.0
            )
            self.assertIsNotNone(link)
            self.assertIsNotNone(info)
            with self.assertRaises(TransportError):
                deadline = time.monotonic() + 1.5
                while time.monotonic() < deadline:
                    link.read_available()
                    time.sleep(0.02)
            link.close()
        finally:
            srv.close()

        # 连接不可达 TCP 端口时，绝不扫描或抢占本地串口
        with mock.patch.object(pc_monitor.list_ports, "comports") as mock_comports:
            with self.assertRaises(TransportError):
                pc_monitor.connect_tcp_transport("127.0.0.1:1", tls=None, seq=0, connect_timeout=0.3)
            mock_comports.assert_not_called()

    def test_mtls_mutual_auth_accepts_valid_and_rejects_untrusted_or_missing_client_cert(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            p = pathlib.Path(tmp)
            good = gen_mtls_certs.generate_mtls_bundle(
                p / "good", bridge_ip="127.0.0.1", server_name="pocket-seasons-bridge.local"
            )
            rogue = gen_mtls_certs.generate_mtls_bundle(
                p / "rogue", bridge_ip="127.0.0.1", server_name="pocket-seasons-bridge.local"
            )

            # 服务端开启 mTLS (CERT_REQUIRED)
            srv_ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            srv_ctx.minimum_version = ssl.TLSVersion.TLSv1_2
            srv_ctx.load_cert_chain(certfile=str(good["server_cert"]), keyfile=str(good["server_key"]))
            srv_ctx.load_verify_locations(cafile=str(good["ca_cert"]))
            srv_ctx.verify_mode = ssl.CERT_REQUIRED

            srv = MockBridgeServer(ssl_ctx=srv_ctx, send_vol_after_burst=True)
            try:
                # 1) 合法 mTLS 双向证书 -> 握手并收发成功
                valid_tls = TlsConfig(
                    enabled=True,
                    ca_file=str(good["ca_cert"]),
                    cert_file=str(good["client_cert"]),
                    key_file=str(good["client_key"]),
                    server_hostname="pocket-seasons-bridge.local",
                )
                label, link, info, _, parser = pc_monitor.connect_tcp_transport(
                    f"127.0.0.1:{srv.port}", tls=valid_tls, seq=0, timeout_s=1.5
                )
                self.assertIsNotNone(link)
                self.assertIsNotNone(info)
                self.assertTrue(label.startswith("tls://"))
                link.write(make_603b_burst())

                got_evt = False
                deadline = time.monotonic() + 1.5
                while time.monotonic() < deadline and not got_evt:
                    raw = link.read_available()
                    for fr in parser.feed(raw):
                        if fr.cmd == Cmd.DEV_EVENT:
                            got_evt = True
                    time.sleep(0.01)
                link.close()
                self.assertTrue(got_evt)

                # 2) 客户端使用错误 CA（模拟未知伪造服务端）-> 客户端拒绝
                wrong_ca_tls = TlsConfig(
                    enabled=True,
                    ca_file=str(rogue["ca_cert"]),
                    cert_file=str(good["client_cert"]),
                    key_file=str(good["client_key"]),
                    server_hostname="pocket-seasons-bridge.local",
                )
                with self.assertRaises(TransportError):
                    pc_monitor.connect_tcp_transport(
                        f"127.0.0.1:{srv.port}", tls=wrong_ca_tls, seq=0, timeout_s=0.5
                    )

                # 3) 客户端缺少证书 -> 服务端 mTLS 拒绝
                no_client_cert_tls = TlsConfig(
                    enabled=True,
                    ca_file=str(good["ca_cert"]),
                    server_hostname="pocket-seasons-bridge.local",
                )
                with self.assertRaises(TransportError):
                    pc_monitor.connect_tcp_transport(
                        f"127.0.0.1:{srv.port}", tls=no_client_cert_tls, seq=0, timeout_s=0.5
                    )
            finally:
                srv.close()


if __name__ == "__main__":
    unittest.main()
