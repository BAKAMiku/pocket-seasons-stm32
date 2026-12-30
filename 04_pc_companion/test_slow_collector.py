"""
P2 系统监控慢采集解耦自动化测试（覆盖 SlowSysCollector、SysPushSession、CompanionEngine 与 CLI pc_monitor）。
"""

from __future__ import annotations

import argparse
import datetime
import struct
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))

import companion_engine
import pc_monitor
from app_config import AppConfig
from companion_engine import CompanionEngine
from env_store import EnvStore
from protocol import Cmd, DevEventType, DevInfo, FrameParser, encode_frame
from sys_slow_collector import SlowSysCollector, SlowSysSnapshot, SysPushSession
from transport import TransportError


class FakeClock:
    """线程安全的可控单调时钟，支持确定性时间推进。"""

    def __init__(self, start: float = 100.0) -> None:
        self._lock = threading.Lock()
        self._now = float(start)

    def __call__(self) -> float:
        with self._lock:
            return self._now

    def advance(self, delta: float) -> float:
        with self._lock:
            self._now += float(delta)
            return self._now


class FakeLink:
    """模拟串口/TCP 链路，记录每帧写入的伪时钟时刻并支持注入开发板上行帧与模拟断线。"""

    def __init__(self, clock: FakeClock) -> None:
        self._clock = clock
        self._lock = threading.Lock()
        self._rx_buf = bytearray()
        self._parser = FrameParser()
        self.tx_frames: list[tuple[float, int, int, bytes]] = []  # (mono, cmd, seq, payload)
        self.fail_on_cmd: set[int] = set()
        self.fail_next_write: bool = False
        self.closed = False

    def __enter__(self) -> "FakeLink":
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        self.closed = True

    def close(self) -> None:
        self.closed = True

    @property
    def in_waiting(self) -> int:
        with self._lock:
            return len(self._rx_buf)

    def push_rx(self, data: bytes) -> None:
        with self._lock:
            self._rx_buf.extend(data)

    def read_available(self, max_bytes: int = 4096) -> bytes:
        with self._lock:
            if not self._rx_buf:
                return b""
            out = bytes(self._rx_buf[:max_bytes])
            del self._rx_buf[:max_bytes]
            return out

    def write(self, data: bytes) -> int:
        with self._lock:
            if self.fail_next_write:
                self.fail_next_write = False
                raise TransportError("simulated link disconnect")
            now = self._clock()
            for frame in self._parser.feed(data):
                if frame.cmd in self.fail_on_cmd:
                    self.fail_on_cmd.discard(frame.cmd)
                    raise TransportError(f"simulated write error on cmd=0x{frame.cmd:02X}")
                self.tx_frames.append((now, frame.cmd, frame.seq, frame.payload))
            return len(data)


def _decode_sys_stats_cpu_mhz(payload: bytes) -> int:
    # payload: cpuPct(B), ramPct(B), cpuMhz(H), ...
    return int(struct.unpack_from("<H", payload, 2)[0])


def _decode_ram_top5(payload: bytes) -> list[tuple[str, int]]:
    cnt = payload[0]
    off = 1
    out: list[tuple[str, int]] = []
    for _ in range(cnt):
        mb = struct.unpack_from("<I", payload, off)[0]
        nlen = payload[off + 4]
        off += 5
        name = payload[off : off + nlen].decode("ascii", errors="replace")
        off += nlen
        out.append((name, int(mb)))
    return out


class _StubNetIo:
    def __init__(self, rx: int = 1000, tx: int = 500) -> None:
        self.bytes_recv = rx
        self.bytes_sent = tx


class _StubVm:
    percent = 42.0
    used = 8 * 1024 * 1024 * 1024
    total = 16 * 1024 * 1024 * 1024


class TestSlowSysCollector(unittest.TestCase):
    def test_sequence_2s1_4s3_exception_empty_recover_and_concurrency(self) -> None:
        clock = FakeClock(0.0)
        wait_records: list[float] = []
        errors: list[str] = []

        active = 0
        max_active = 0
        active_lock = threading.Lock()
        step_idx = 0
        first_scan_started = threading.Event()
        first_scan_release = threading.Event()
        all_steps_done = threading.Event()

        # 依次模拟：2.1s 成功 -> 4.3s 成功(跨周期跳过) -> 抛异常 -> 空榜单 -> 恢复
        steps = [
            ("ok", 2.1, 3600, [("chrome", 1200)]),
            ("ok", 4.3, 3800, [("code", 900)]),
            ("err", 0.2, 0, []),
            ("ok", 0.1, 3900, []),
            ("ok", 0.1, 4000, [("python", 256)]),
        ]

        def fake_sample():
            nonlocal active, max_active, step_idx
            with active_lock:
                active += 1
                max_active = max(max_active, active)
            try:
                idx = step_idx
                step_idx += 1
                kind, dur, mhz, top5 = steps[idx]
                if idx == 0:
                    first_scan_started.set()
                    first_scan_release.wait(timeout=2.0)
                clock.advance(dur)
                if kind == "err":
                    raise RuntimeError("psutil transient failure")
                return mhz, top5
            finally:
                with active_lock:
                    active -= 1

        def fake_wait(evt: threading.Event, sec: float) -> bool:
            wait_records.append(round(sec, 3))
            clock.advance(sec)
            if step_idx >= len(steps):
                all_steps_done.set()
                evt.set()
                return True
            return evt.is_set()

        collector = SlowSysCollector(
            interval_sec=4.0,
            sample_fn=fake_sample,
            on_error=errors.append,
            error_log_interval_sec=10.0,
            clock=clock,
            wait_fn=fake_wait,
        )
        collector.start()
        try:
            self.assertTrue(first_scan_started.wait(timeout=2.0))
            # 扫描进行期间，读者无阻塞立即可得初始空快照
            snap0 = collector.get_snapshot()
            self.assertEqual(snap0.version, 0)
            self.assertEqual(snap0.cpu_mhz, 0)
            self.assertEqual(snap0.top5, ())

            # 放行完成后续全部 5 轮
            first_scan_release.set()
            self.assertTrue(all_steps_done.wait(timeout=2.0))
        finally:
            collector.stop(timeout=2.0)

        self.assertEqual(max_active, 1)
        # 检查时隙等待：
        # step0: 0 -> 2.1s, next_due=4.0 -> wait 1.9s
        # step1: 4.0 -> 8.3s (超 4.0s), 跳过 8.0s 时隙, next_due=12.0 -> wait 3.7s
        # step2: 12.0 -> 12.2s (异常), next_due=16.0 -> wait 3.8s
        # step3: 16.0 -> 16.1s (空榜单), next_due=20.0 -> wait 3.9s
        # step4: 20.0 -> 20.1s (恢复), next_due=24.0 -> wait 3.9s
        self.assertEqual(wait_records, [1.9, 3.7, 3.8, 3.9, 3.9])
        self.assertEqual(len(errors), 1)

        final_snap = collector.get_snapshot()
        # 5 轮中 1 轮异常，成功发布 4 个版本（含空榜单版本）
        self.assertEqual(final_snap.version, 4)
        self.assertEqual(final_snap.cpu_mhz, 4000)
        self.assertEqual(final_snap.top5, (("python", 256),))

    def test_exception_preserves_last_valid_and_empty_list_publishes(self) -> None:
        clock = FakeClock(10.0)
        errors: list[str] = []
        results = [
            (3500, [("appA", 500)]),
            RuntimeError("boom-1"),
            RuntimeError("boom-2"),
            (3600, []),
        ]
        idx = 0

        def sample_fn():
            nonlocal idx
            item = results[idx]
            idx += 1
            if isinstance(item, Exception):
                raise item
            return item

        collector = SlowSysCollector(
            interval_sec=4.0,
            sample_fn=sample_fn,
            on_error=errors.append,
            error_log_interval_sec=30.0,
            clock=clock,
        )

        self.assertTrue(collector.run_once())
        s1 = collector.get_snapshot()
        self.assertEqual((s1.version, s1.cpu_mhz, s1.top5), (1, 3500, (("appA", 500),)))

        # 连续异常：保留旧快照，错误日志受 30s 限频仅记录 1 次
        clock.advance(4.0)
        self.assertFalse(collector.run_once())
        clock.advance(4.0)
        self.assertFalse(collector.run_once())
        self.assertEqual(collector.get_snapshot(), s1)
        self.assertEqual(len(errors), 1)

        # 成功的空榜单仍须发布新版本
        clock.advance(4.0)
        self.assertTrue(collector.run_once())
        s2 = collector.get_snapshot()
        self.assertEqual(s2.version, 2)
        self.assertEqual(s2.cpu_mhz, 3600)
        self.assertEqual(s2.top5, ())


class TestSysPushSession(unittest.TestCase):
    def test_write_failure_does_not_mark_top5_sent(self) -> None:
        clock = FakeClock(10.0)
        link = FakeLink(clock)
        sess = SysPushSession(top5_stagger_sec=0.012)
        snap = SlowSysSnapshot(version=1, completed_mono=9.9, cpu_mhz=3700, top5=(("code", 800),))

        seq, sent = sess.maybe_push_sys_stats(
            link=link,
            seq=0,
            interval_sec=1.0,
            now_mono=clock(),
            slow_snap=snap,
            cpu_pct=20,
            ram_pct=50,
            ram_used_mb=8000,
            ram_total_mb=16000,
            rx_bps=100,
            tx_bps=50,
            now_dt=datetime.datetime(2026, 12, 30, 17, 0, 0),
            clock=clock,
        )
        self.assertTrue(sent)
        self.assertEqual(seq, 1)

        # 模拟 0x07 写失败：不得把版本号标记为已发
        clock.advance(0.015)
        link.fail_on_cmd.add(int(Cmd.RAM_TOP5))
        with self.assertRaises(TransportError):
            sess.poll_pending_top5(link, seq, clock())
        self.assertEqual(sess.last_sent_top5_version, 0)

        # 再次调用成功写入后才标记已发
        seq, sent_top5 = sess.poll_pending_top5(link, seq, clock())
        self.assertTrue(sent_top5)
        self.assertEqual(sess.last_sent_top5_version, 1)


class TestDesktopAndCliIntegration(unittest.TestCase):
    def _make_dev_info(self) -> DevInfo:
        return DevInfo(fw_major=2, fw_minor=9, fw_patch=6, proto_ver=1, width=320, height=240)

    def _run_desktop_scenario(self, interval_sec: float) -> None:
        clock = FakeClock(100.0)
        links: list[FakeLink] = []
        scan_gate = threading.Event()
        scan_started = threading.Event()
        scan_count = 0
        dev_info = self._make_dev_info()

        def sample_fn():
            nonlocal scan_count
            scan_count += 1
            if scan_count == 1:
                scan_started.set()
                scan_gate.wait(timeout=2.0)
                return 3650, [("chrome", 1500)]
            return 3750, [("code", 900)]

        collector = SlowSysCollector(
            interval_sec=4.0,
            sample_fn=sample_fn,
            clock=clock,
            wait_fn=lambda evt, sec: evt.wait(0.05),
        )

        def fake_connect(*args, **kwargs):
            lnk = FakeLink(clock)
            links.append(lnk)
            return "tcp://fake:9527", lnk, dev_info, args[2], FrameParser()

        def fake_sleep(sec: float) -> None:
            clock.advance(sec)
            time.sleep(0.001)

        with tempfile.TemporaryDirectory() as tmpdir:
            store = EnvStore(Path(tmpdir) / "test.db")
            cfg = AppConfig(mode="wifi", tcp_address="127.0.0.1:9527", interval_sec=interval_sec)

            with (
                mock.patch.object(companion_engine, "connect_tcp_transport", side_effect=fake_connect),
                mock.patch.object(companion_engine, "WeatherFeed") as m_wf,
                mock.patch.object(companion_engine, "MarketFeed") as m_mf,
                mock.patch.object(companion_engine, "WindowsSmtcReader") as m_smtc,
                mock.patch.object(companion_engine, "WindowsVolumeController") as m_vol,
                mock.patch.object(companion_engine.psutil, "cpu_percent", return_value=25.0),
                mock.patch.object(companion_engine.psutil, "virtual_memory", return_value=_StubVm()),
                mock.patch.object(companion_engine.psutil, "net_io_counters", return_value=_StubNetIo()),
            ):
                m_wf.return_value.get_snapshot.return_value = mock.Mock(
                    valid=True,
                    weather_code=0,
                    temp_c=20,
                    feels_c=20,
                    temp_min_c=15,
                    temp_max_c=25,
                    humidity=50,
                    wind_kmh=5,
                    city="Test",
                    cond="Clear",
                )
                m_mf.return_value.get_snapshot.return_value = []
                m_mf.return_value.get_snapshot_1y.return_value = []
                m_smtc.return_value.get_snapshot.return_value = (0, "", "", "", "")
                m_vol.return_value.get_state.return_value = (50, False)
                m_vol.return_value.adjust.return_value = (54, False)

                engine = CompanionEngine(
                    config=cfg,
                    store=store,
                    slow_collector=collector,
                    clock=clock,
                    sleep_fn=fake_sleep,
                )
                engine.start()
                try:
                    self.assertTrue(scan_started.wait(timeout=2.0))
                    worker_thread_before = collector.thread

                    # 1. 慢扫描未完成时，首帧 0x05 无需等待且 cpu_mhz=0，不发 0x07；
                    #    同时能正常接收 0x81 控音事件
                    deadline = time.monotonic() + 2.0
                    while time.monotonic() < deadline:
                        if links and any(c == Cmd.SYS_STATS for _, c, _, _ in links[0].tx_frames):
                            break
                        time.sleep(0.005)

                    self.assertGreaterEqual(len(links), 1)
                    sys_before = [f for f in links[0].tx_frames if f[1] == Cmd.SYS_STATS]
                    top5_before = [f for f in links[0].tx_frames if f[1] == Cmd.RAM_TOP5]
                    self.assertGreaterEqual(len(sys_before), 1)
                    self.assertEqual(_decode_sys_stats_cpu_mhz(sys_before[0][3]), 0)
                    self.assertEqual(len(top5_before), 0)

                    # 注入 0x81 控音事件，确认通信线程在慢扫描阻塞期间仍持续收包
                    links[0].push_rx(encode_frame(Cmd.DEV_EVENT, 1, bytes([DevEventType.ROTATE_RIGHT, 2])))
                    deadline = time.monotonic() + 2.0
                    while time.monotonic() < deadline and m_vol.return_value.adjust.call_count == 0:
                        time.sleep(0.005)
                    self.assertGreaterEqual(m_vol.return_value.adjust.call_count, 1)

                    # 2. 放行慢扫描，等待 0x07 错峰发送，并确认同一版本不重复发
                    scan_gate.set()
                    deadline = time.monotonic() + 2.0
                    while time.monotonic() < deadline:
                        if any(c == Cmd.RAM_TOP5 for _, c, _, _ in links[0].tx_frames):
                            break
                        time.sleep(0.005)

                    # 再跑若干个 interval，验证 0x05 按 interval_sec 持续发送且同版本 0x07 不重复
                    t_mark = clock()
                    deadline = time.monotonic() + 2.0
                    while time.monotonic() < deadline and (clock() - t_mark) < (interval_sec * 3.2):
                        time.sleep(0.005)

                    sys_frames = [f for f in links[0].tx_frames if f[1] == Cmd.SYS_STATS]
                    self.assertGreaterEqual(len(sys_frames), 4)
                    # 相邻 0x05 间隔应接近 interval_sec（允许极小调度步进余量）
                    gaps = [sys_frames[i][0] - sys_frames[i - 1][0] for i in range(1, len(sys_frames))]
                    for g in gaps:
                        self.assertGreaterEqual(g, interval_sec - 0.005)
                        self.assertLessEqual(g, interval_sec + 0.08)

                    # 3. 模拟断线重连：应重发最新有效 Top5 且不重建慢采集线程
                    links[0].fail_next_write = True
                    deadline = time.monotonic() + 2.0
                    while time.monotonic() < deadline:
                        if len(links) >= 2 and any(c == Cmd.RAM_TOP5 for _, c, _, _ in links[1].tx_frames):
                            break
                        time.sleep(0.005)

                    self.assertGreaterEqual(len(links), 2)
                    top5_after_reconn = [f for f in links[1].tx_frames if f[1] == Cmd.RAM_TOP5]
                    self.assertGreaterEqual(len(top5_after_reconn), 1)
                    self.assertIs(collector.thread, worker_thread_before)
                finally:
                    engine.stop()
                    store.close()

    def test_desktop_engine_interval_1s(self) -> None:
        self._run_desktop_scenario(1.0)

    def test_desktop_engine_interval_0_2s(self) -> None:
        self._run_desktop_scenario(0.2)

    def test_cli_run_monitor_nonblocking_and_reconnect_resends_top5(self) -> None:
        clock = FakeClock(200.0)
        links: list[FakeLink] = []
        scan_gate = threading.Event()
        scan_started = threading.Event()
        stop_evt = threading.Event()
        dev_info = self._make_dev_info()

        def sample_fn():
            scan_started.set()
            scan_gate.wait(timeout=2.0)
            return 3550, [("edge", 777)]

        collector = SlowSysCollector(
            interval_sec=4.0,
            sample_fn=sample_fn,
            clock=clock,
            wait_fn=lambda evt, sec: evt.wait(0.05),
        )

        def fake_select(*args, **kwargs):
            lnk = FakeLink(clock)
            links.append(lnk)
            return "COM_FAKE", lnk, dev_info, args[2], FrameParser()

        def fake_sleep(sec: float) -> None:
            clock.advance(sec)
            time.sleep(0.001)

        args = argparse.Namespace(
            port="COM_FAKE",
            baud=115200,
            tcp=None,
            tls=False,
            ca=None,
            cert=None,
            key=None,
            tls_server_name=None,
            interval=1.0,
            city=None,
            verbose=False,
        )

        with (
            mock.patch.object(pc_monitor, "select_and_connect_port", side_effect=fake_select),
            mock.patch.object(pc_monitor, "WeatherFeed") as m_wf,
            mock.patch.object(pc_monitor, "MarketFeed") as m_mf,
            mock.patch.object(pc_monitor, "WindowsSmtcReader") as m_smtc,
            mock.patch.object(pc_monitor, "WindowsVolumeController") as m_vol,
            mock.patch.object(pc_monitor.psutil, "cpu_percent", return_value=30.0),
            mock.patch.object(pc_monitor.psutil, "virtual_memory", return_value=_StubVm()),
            mock.patch.object(pc_monitor.psutil, "net_io_counters", return_value=_StubNetIo()),
        ):
            m_wf.return_value.get_snapshot.return_value = mock.Mock(
                valid=True,
                weather_code=0,
                temp_c=22,
                feels_c=22,
                temp_min_c=16,
                temp_max_c=26,
                humidity=45,
                wind_kmh=4,
                city="Test",
                cond="Clear",
            )
            m_mf.return_value.get_snapshot.return_value = []
            m_mf.return_value.get_snapshot_1y.return_value = []
            m_smtc.return_value.get_snapshot.return_value = (0, "", "", "", "")
            m_vol.return_value.get_state.return_value = (40, False)

            cli_thread = threading.Thread(
                target=pc_monitor.run_monitor,
                args=(args,),
                kwargs={
                    "slow_collector": collector,
                    "clock": clock,
                    "sleep_fn": fake_sleep,
                    "stop_evt": stop_evt,
                },
                daemon=True,
            )
            cli_thread.start()
            try:
                self.assertTrue(scan_started.wait(timeout=2.0))
                worker_before = collector.thread

                # 首帧 0x05 不等待慢采集
                deadline = time.monotonic() + 2.0
                while time.monotonic() < deadline:
                    if links and any(c == Cmd.SYS_STATS for _, c, _, _ in links[0].tx_frames):
                        break
                    time.sleep(0.005)
                self.assertGreaterEqual(len(links), 1)
                first_sys = [f for f in links[0].tx_frames if f[1] == Cmd.SYS_STATS][0]
                self.assertEqual(_decode_sys_stats_cpu_mhz(first_sys[3]), 0)
                self.assertEqual(len([f for f in links[0].tx_frames if f[1] == Cmd.RAM_TOP5]), 0)

                # 放行慢采集，等待 0x07 发出
                scan_gate.set()
                deadline = time.monotonic() + 2.0
                while time.monotonic() < deadline:
                    if any(c == Cmd.RAM_TOP5 for _, c, _, _ in links[0].tx_frames):
                        break
                    time.sleep(0.005)
                top5_sent = [f for f in links[0].tx_frames if f[1] == Cmd.RAM_TOP5]
                self.assertEqual(len(top5_sent), 1)
                self.assertEqual(_decode_ram_top5(top5_sent[0][3]), [("edge", 777)])

                # 断线重连后应重发最新有效 Top5 且复用同一工作线程
                links[0].fail_next_write = True
                deadline = time.monotonic() + 2.0
                while time.monotonic() < deadline:
                    if len(links) >= 2 and any(c == Cmd.RAM_TOP5 for _, c, _, _ in links[1].tx_frames):
                        break
                    time.sleep(0.005)
                self.assertGreaterEqual(len(links), 2)
                self.assertIs(collector.thread, worker_before)
                reconn_top5 = [f for f in links[1].tx_frames if f[1] == Cmd.RAM_TOP5]
                self.assertEqual(_decode_ram_top5(reconn_top5[0][3]), [("edge", 777)])
            finally:
                stop_evt.set()
                cli_thread.join(timeout=2.0)


if __name__ == "__main__":
    unittest.main()
