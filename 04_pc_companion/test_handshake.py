"""P1-2 PC 端握手门禁与端口探测单元测试。"""

import struct
import unittest
from types import SimpleNamespace
from unittest import mock

import pc_monitor
from protocol import (
    Cmd,
    DevEventType,
    FrameParser,
    encode_frame,
    parse_dev_info,
)


def make_dev_info_frame(
    seq: int = 0,
    fw: tuple[int, int, int] = (2, 9, 0),
    proto_ver: int = 1,
    width: int = 320,
    height: int = 240,
    extra: bytes = b"",
) -> bytes:
    payload = struct.pack("<BBBBHH", fw[0], fw[1], fw[2], proto_ver, width, height) + extra
    return encode_frame(Cmd.DEV_INFO, seq, payload)


class FakeSerial:
    """可编程虚拟串口：记录 DTR/RTS、写入帧及关闭状态。"""

    def __init__(self, rx_map: dict[str, bytes]):
        self._rx_map = rx_map
        self.port = None
        self.baudrate = 115200
        self.timeout = 0.02
        self.write_timeout = 0.2
        self.dtr = True
        self.rts = True
        self.dtr_on_open = None
        self.rts_on_open = None
        self.is_open = False
        self.closed = False
        self.tx_buf = bytearray()
        self.rx_buf = bytearray()

    def open(self) -> None:
        self.dtr_on_open = self.dtr
        self.rts_on_open = self.rts
        self.is_open = True
        self.rx_buf = bytearray(self._rx_map.get(self.port, b""))

    def close(self) -> None:
        self.is_open = False
        self.closed = True

    @property
    def in_waiting(self) -> int:
        return len(self.rx_buf)

    def read(self, size: int = 1) -> bytes:
        out = bytes(self.rx_buf[:size])
        del self.rx_buf[:size]
        return out

    def write(self, data: bytes) -> int:
        self.tx_buf.extend(data)
        return len(data)


class FakeClock:
    def __init__(self) -> None:
        self.now = 0.0

    def __call__(self) -> float:
        return self.now

    def sleep(self, dt: float) -> None:
        self.now += dt


class TestHandshakeGate(unittest.TestCase):
    def test_p1_2_01_auto_probe_skips_silent_port_with_zero_business_frames(self) -> None:
        created: dict[str, FakeSerial] = {}
        rx_map = {
            "COM_A": b"",
            "COM_B": make_dev_info_frame(seq=1),
        }

        def factory():
            s = FakeSerial(rx_map)
            orig_open = s.open

            def tracked_open():
                created[s.port] = s
                orig_open()

            s.open = tracked_open
            return s

        fake_ports = [
            SimpleNamespace(device="COM_A", vid=0x1A86, description="USB-SERIAL CH340"),
            SimpleNamespace(device="COM_B", vid=0x1A86, description="USB-SERIAL CH340"),
        ]
        clk = FakeClock()

        with mock.patch.object(pc_monitor.list_ports, "comports", return_value=fake_ports):
            port, ser, info, _, _ = pc_monitor.select_and_connect_port(
                explicit_port=None,
                baud=115200,
                seq=0,
                serial_factory=factory,
                timeout_s=0.3,
                retry_interval_s=0.2,
                clock=clk,
                sleep_fn=clk.sleep,
            )

        self.assertEqual(port, "COM_B")
        self.assertIsNotNone(ser)
        self.assertIsNotNone(info)
        self.assertTrue(created["COM_A"].closed)
        self.assertFalse(created["COM_A"].dtr_on_open)
        self.assertFalse(created["COM_A"].rts_on_open)

        # COM_A must have received ONLY heartbeat 0x01 frames, 0 business frames
        p = FrameParser()
        frames_a = p.feed(bytes(created["COM_A"].tx_buf))
        self.assertGreaterEqual(len(frames_a), 1)
        self.assertTrue(all(f.cmd == Cmd.HEARTBEAT for f in frames_a))

    def test_p1_2_02_drops_volume_event_before_handshake_and_never_replays(self) -> None:
        rot_right = encode_frame(Cmd.DEV_EVENT, 1, bytes([DevEventType.ROTATE_RIGHT, 1]))
        good_info = make_dev_info_frame(seq=2)

        ser = FakeSerial({"COM_X": rot_right + good_info})
        ser.port = "COM_X"
        ser.dtr = False
        ser.rts = False
        ser.open()

        clk = FakeClock()
        info, _, parser = pc_monitor.perform_handshake(
            ser, seq=0, timeout_s=0.5, retry_interval_s=0.2, clock=clk, sleep_fn=clk.sleep
        )
        self.assertIsNotNone(info)
        # Buffer must be drained (event discarded, never queued for post-handshake execution)
        self.assertEqual(ser.in_waiting, 0)
        self.assertEqual(parser.feed(b""), [])

    def test_p1_2_03_validation_explicit_port_duplicate_and_reconnect(self) -> None:
        # 1) Wrong dimensions / wrong proto / wrong payload length rejected
        for bad_rx in [
            make_dev_info_frame(width=240, height=240),
            make_dev_info_frame(proto_ver=2),
            make_dev_info_frame(extra=b"\x00"),
            make_dev_info_frame(fw=(0, 9, 0)),
        ]:
            ser = FakeSerial({"COM_BAD": bad_rx})
            ser.port = "COM_BAD"
            ser.open()
            clk = FakeClock()
            info, _, _ = pc_monitor.perform_handshake(
                ser, seq=0, timeout_s=0.1, retry_interval_s=0.1, clock=clk, sleep_fn=clk.sleep
            )
            self.assertIsNone(info)

        # Strict 8-byte check in parse_dev_info
        self.assertIsNone(parse_dev_info(bytes([2, 9, 0, 1, 0x40, 0x01, 0xF0, 0x00, 0x99])))

        # 2) Explicit port fails without falling back to COM_B
        fake_ports = [
            SimpleNamespace(device="COM_B", vid=0x1A86, description="USB-SERIAL CH340"),
        ]
        opened: list[str] = []

        def factory():
            s = FakeSerial({"COM_WRONG": b"", "COM_B": make_dev_info_frame()})
            orig_open = s.open

            def tracked_open():
                opened.append(s.port)
                orig_open()

            s.open = tracked_open
            return s

        clk = FakeClock()
        with mock.patch.object(pc_monitor.list_ports, "comports", return_value=fake_ports):
            port, ser, info, _, _ = pc_monitor.select_and_connect_port(
                explicit_port="COM_WRONG",
                baud=115200,
                seq=0,
                serial_factory=factory,
                timeout_s=0.1,
                retry_interval_s=0.1,
                clock=clk,
                sleep_fn=clk.sleep,
            )
        self.assertIsNone(port)
        self.assertIsNone(ser)
        self.assertIsNone(info)
        self.assertEqual(opened, ["COM_WRONG"])

        # 3) Duplicate DEV_INFO right after handshake does not trigger duplicate resync
        good = parse_dev_info(bytes([2, 9, 0, 1, 0x40, 0x01, 0xF0, 0x00]))
        self.assertIsNotNone(good)
        self.assertFalse(
            pc_monitor.should_resync_on_dev_info(
                good, good, handshake_time=10.0, now=10.5, last_resync_time=10.0
            )
        )
        # Later reboot (after guard window) DOES resync
        self.assertTrue(
            pc_monitor.should_resync_on_dev_info(
                good, good, handshake_time=10.0, now=15.0, last_resync_time=10.0
            )
        )

        # 4) Reconnect requires fresh handshake
        s1 = FakeSerial({"COM_B": make_dev_info_frame()})
        s1.port = "COM_B"
        s1.open()
        info1, seq, _ = pc_monitor.perform_handshake(
            s1, seq=0, timeout_s=0.2, retry_interval_s=0.1, clock=clk, sleep_fn=clk.sleep
        )
        self.assertIsNotNone(info1)
        s1.close()

        # Reconnect to silent port fails handshake
        s2 = FakeSerial({"COM_B": b""})
        s2.port = "COM_B"
        s2.open()
        info2, _, _ = pc_monitor.perform_handshake(
            s2, seq=seq, timeout_s=0.1, retry_interval_s=0.1, clock=clk, sleep_fn=clk.sleep
        )
        self.assertIsNone(info2)


if __name__ == "__main__":
    unittest.main()
