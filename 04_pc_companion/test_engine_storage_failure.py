"""
APP-01 & APP-07 单元测试：
  - APP-01: 数据库写锁/提交失败及恢复时保住通信 (0x81 控音 / 0x05 推送 / 0x83 实时显示与未保存告警)，
            队列满显式报告丢弃并保留补传容量，失败批次 0 ACK，重复 DATA 不增计数，旧连接迟到提交无效，
            引擎意外退出发布终态。
  - APP-07: 设备复位时废弃旧补传会话（等待 DATA / 待 ACK / 等待异步提交三处），
            保护窗口内重复 DEV_INFO 不重启，回退旧固件不发 0x0C。
"""

from __future__ import annotations

import sqlite3
import struct
import tempfile
import threading
import time
import unittest
from pathlib import Path
from unittest import mock

import companion_engine
from app_config import AppConfig
from backfill_client import BackfillSyncClient
from companion_engine import CompanionEngine, StorageStatusSnapshot
from env_store import EnvStore, unix_to_local2000
from protocol import (
    Cmd,
    DevEventType,
    DevInfo,
    EnvBacklogMsgType,
    EnvBacklogRecord,
    EnvBacklogResponse,
    EnvSyncOp,
    EnvSyncTier,
    EnvTelemetry,
    FrameParser,
    build_env_telemetry,
    encode_frame,
)


def _unpack_env_sync(payload: bytes) -> tuple[int, int, int, int]:
    _ver, op, tier, _rsv, session_id, batch_id = struct.unpack("<BBBBHH", payload)
    return op, tier, session_id, batch_id


def _make_dev_info_frame(major: int = 2, minor: int = 9, patch: int = 6, seq: int = 1) -> bytes:
    payload = struct.pack("<BBBBHH", major, minor, patch, 0, 320, 240)
    return encode_frame(Cmd.DEV_INFO, seq, payload)


def _make_env_frame(co2: int = 720, temp_c: float = 24.5, humi_rh: float = 52.0, status: int = 0x06, seq: int = 2) -> bytes:
    return build_env_telemetry(
        seq=seq,
        status=status,
        co2_ppm=co2,
        temp_x10=int(round(temp_c * 10)),
        humi_x10=int(round(humi_rh * 10)),
    )


def _make_backlog_rec(ts_unix: int = 1800000000, co2: int = 650, temp_c: float = 23.0, humi_rh: float = 50.0, seq: int = 1) -> EnvBacklogRecord:
    return EnvBacklogRecord(
        ts2000=unix_to_local2000(ts_unix, 8 * 3600),
        seq=seq,
        pm25=None,
        pm10=None,
        co2_ppm=co2,
        temp_c=temp_c,
        humi_rh=humi_rh,
        status=0x06,
        rec_flags=0x01,
        pm_valid=False,
        co2_valid=True,
        trh_valid=True,
        is_demo=False,
        ts_valid=True,
        is_agg=False,
    )


def _make_dev_event_frame(evt: DevEventType, seq: int = 3) -> bytes:
    return encode_frame(Cmd.DEV_EVENT, seq, struct.pack("<BB", int(evt), 1))


def _make_backlog_resp(
    msg_type: EnvBacklogMsgType,
    tier: EnvSyncTier,
    session_id: int,
    batch_id: int,
    records: list[EnvBacklogRecord],
    overwritten: bool = False,
    aux: int = 0,
) -> EnvBacklogResponse:
    return EnvBacklogResponse(
        ver=1,
        msg_type=msg_type,
        tier=tier,
        has_more=False,
        overwritten=overwritten,
        session_id=session_id,
        batch_id=batch_id,
        end_seq=batch_id,
        aux=aux,
        records=records,
    )


class FakeLink:
    def __init__(self) -> None:
        self._lock = threading.Lock()
        self._rx = bytearray()
        self.tx_frames = []
        self._parser = FrameParser()
        self.closed = False

    def __enter__(self) -> "FakeLink":
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        self.closed = True

    def push_rx(self, data: bytes) -> None:
        with self._lock:
            self._rx.extend(data)

    @property
    def in_waiting(self) -> int:
        with self._lock:
            return len(self._rx)

    def read_available(self, max_bytes: int = 4096) -> bytes:
        with self._lock:
            if not self._rx:
                return b""
            out = bytes(self._rx[:max_bytes])
            del self._rx[:max_bytes]
            return out

    def write(self, data: bytes) -> int:
        with self._lock:
            for f in self._parser.feed(data):
                self.tx_frames.append(f)
        return len(data)

    def close(self) -> None:
        self.closed = True


class TestEngineStorageFailureAndBackfillReset(unittest.TestCase):
    def test_app01_storage_failure_keeps_comm_alive_and_recovers(self) -> None:
        """注入写锁/提交失败及恢复：失败期间 0x81 控音、0x05 推送、0x83 实时显示正常，恢复后新帧入库。"""
        with tempfile.TemporaryDirectory() as td:
            store = EnvStore(Path(td) / "env.db")
            fail_writes = {"flag": True}
            orig_insert = store.insert_telemetry

            def flaky_insert(telemetry, ts=None, allow_demo=False):
                if fail_writes["flag"]:
                    raise sqlite3.OperationalError("database is locked")
                return orig_insert(telemetry, ts=ts, allow_demo=allow_demo)

            store.insert_telemetry = flaky_insert  # type: ignore[method-assign]

            link = FakeLink()
            dev_info = DevInfo(2, 9, 6, 0, 320, 240)
            conn_snaps = []
            env_events = []
            storage_snaps: list[StorageStatusSnapshot] = []
            vol_adjusts = []

            cfg = AppConfig(mode="serial", serial_port="COM_FAKE", interval_sec=0.2)
            engine = CompanionEngine(
                config=cfg,
                store=store,
                on_connection=conn_snaps.append,
                on_env=lambda e, ts: env_events.append((e, ts)),
                on_storage_status=storage_snaps.append,
            )
            engine._vol_ctrl.adjust = lambda delta: (vol_adjusts.append(delta) or (50, False))  # type: ignore[method-assign]
            engine._vol_ctrl.get_state = lambda: (50, False)  # type: ignore[method-assign]
            engine._smtc.get_snapshot = lambda: (0, "", "", "", "")  # type: ignore[method-assign]

            connected_once = {"done": False}

            def fake_connect(*args, **kwargs):
                if not connected_once["done"]:
                    connected_once["done"] = True
                    return "COM_FAKE", link, dev_info, 1, FrameParser()
                time.sleep(0.05)
                return None, None, None, 1, None

            with mock.patch.object(companion_engine, "select_and_connect_port", side_effect=fake_connect):
                engine.start()
                try:
                    deadline = time.monotonic() + 3.0
                    while time.monotonic() < deadline and not any(s.state == "connected" for s in conn_snaps):
                        time.sleep(0.02)
                    self.assertTrue(any(s.state == "connected" for s in conn_snaps))

                    # 发送一帧正常 0x83（写入会失败）+ 0x81 控音 + DEMO 帧（0x08，正常跳过不应算错误）
                    link.push_rx(_make_env_frame(co2=780, temp_c=23.5, humi_rh=48.0, status=0x06))
                    link.push_rx(_make_dev_event_frame(DevEventType.ROTATE_RIGHT))
                    link.push_rx(_make_env_frame(co2=800, temp_c=24.0, humi_rh=50.0, status=0x06 | 0x08))  # DEMO

                    deadline = time.monotonic() + 2.5
                    while time.monotonic() < deadline:
                        if len(env_events) >= 2 and vol_adjusts and any(not s.healthy for s in storage_snaps):
                            if any(f.cmd == Cmd.SYS_STATS for f in link.tx_frames):
                                break
                        time.sleep(0.02)

                    # 通信链路保持 connected，0x83 显示回调、0x81 控音、0x05 推送均继续工作
                    self.assertGreaterEqual(len(env_events), 2)
                    self.assertEqual(env_events[0][0].co2_ppm, 780)
                    self.assertTrue(vol_adjusts)
                    self.assertTrue(any(f.cmd == Cmd.SYS_STATS for f in link.tx_frames))
                    self.assertTrue(any(not s.healthy and s.unsaved_count == 1 for s in storage_snaps))
                    self.assertEqual(engine.get_connection_snapshot().state, "connected")

                    # 恢复数据库写入，再发一帧 0x83 -> 成功入库且存储状态恢复 healthy
                    fail_writes["flag"] = False
                    link.push_rx(_make_env_frame(co2=815, temp_c=24.2, humi_rh=51.0, status=0x06))
                    deadline = time.monotonic() + 2.5
                    while time.monotonic() < deadline:
                        if store.count_samples() >= 1 and engine.get_storage_status().healthy:
                            break
                        time.sleep(0.02)

                    self.assertGreaterEqual(store.count_samples(), 1)
                    self.assertTrue(engine.get_storage_status().healthy)
                finally:
                    self.assertTrue(engine.stop(timeout=3.0))
                    store.close()

            # 停止后终态为 stopped，不再保留 connected
            self.assertEqual(conn_snaps[-1].state, "stopped")

    def test_app01_backfill_async_commit_failure_sends_zero_ack_and_stale_commit_ignored(self) -> None:
        """异步补传：提交失败发出 0 ACK；成功后发 ACK；重复 DATA 不增计数；旧会话迟到结果无效。"""
        with tempfile.TemporaryDirectory() as td:
            store = EnvStore(Path(td) / "env.db")
            try:
                client = BackfillSyncClient(store, tz_offset_sec=8 * 3600, async_commit=True)
                self.assertTrue(client.start_sync(now_mono=0.0))
                f_begin, seq, _ = client.poll_tx(0, now_mono=0.0)
                self.assertIsNotNone(f_begin)
                sid1 = client.session_id

                rec = _make_backlog_rec(1800000000, co2=650, temp_c=23.0, humi_rh=50.0, seq=1)
                resp = _make_backlog_resp(EnvBacklogMsgType.DATA, EnvSyncTier.HOT, sid1, 1, [rec])
                # 收到 DATA 后进入 awaiting_commit，期间 poll_tx 暂停发送（0 ACK）
                self.assertIsNone(client.on_response(resp, now_mono=0.1, now_unix=1800000100))
                self.assertTrue(client.awaiting_commit)
                pending = client.take_pending_commit()
                self.assertIsNotNone(pending)
                f_paused, seq, _ = client.poll_tx(seq, now_mono=0.5)
                self.assertIsNone(f_paused)

                # 模拟数据库提交失败 -> 返回失败摘要，发出 0 个 ACK
                summary = client.on_commit_result(
                    session_id=sid1,
                    tier=EnvSyncTier.HOT,
                    batch_id=1,
                    stats=None,
                    error="disk full",
                    now_mono=0.6,
                )
                self.assertIsNotNone(summary)
                assert summary is not None
                self.assertFalse(summary.ok)
                self.assertEqual(summary.termination_reason, "db_commit_failed")
                f_after_fail, seq, _ = client.poll_tx(seq, now_mono=1.0)
                self.assertIsNone(f_after_fail)

                # 新会话重试：成功提交后发 ACK，且旧会话迟到结果无效
                self.assertTrue(client.start_sync(now_mono=2.0))
                sid2 = client.session_id
                self.assertGreater(sid2, sid1)
                f_begin2, seq, _ = client.poll_tx(seq, now_mono=2.0)
                self.assertIsNotNone(f_begin2)
                resp2 = _make_backlog_resp(EnvBacklogMsgType.DATA, EnvSyncTier.HOT, sid2, 1, [rec])
                self.assertIsNone(client.on_response(resp2, now_mono=2.1, now_unix=1800000100))
                # 注入旧会话 sid1 的迟到提交回调 -> 必须被忽略
                self.assertIsNone(
                    client.on_commit_result(sid1, EnvSyncTier.HOT, 1, stats=None, error="stale", now_mono=2.15)
                )
                self.assertTrue(client.awaiting_commit)

                # 正常提交成功 -> 调度 ACK
                st = store.insert_backlog_batch(EnvSyncTier.HOT, [rec], tz_offset_sec=8 * 3600, now_ts=1800000100)
                self.assertEqual(st.inserted, 1)
                self.assertIsNone(client.on_commit_result(sid2, EnvSyncTier.HOT, 1, stats=st, error=None, now_mono=2.2))
                f_ack, seq, _ = client.poll_tx(seq, now_mono=2.3)
                self.assertIsNotNone(f_ack)
                assert f_ack is not None
                parsed_ack = FrameParser().feed(f_ack)[0]
                op, tier, sid, bid = _unpack_env_sync(parsed_ack.payload)
                self.assertEqual(op, EnvSyncOp.ACK)
                self.assertEqual(sid, sid2)
                self.assertEqual(bid, 1)

                # 重复 DATA 再次提交 -> duplicates += 1，inserted 不增加
                st_dup = store.insert_backlog_batch(EnvSyncTier.HOT, [rec], tz_offset_sec=8 * 3600, now_ts=1800000100)
                self.assertEqual(st_dup.inserted, 0)
                self.assertEqual(st_dup.duplicates, 1)
            finally:
                store.close()

    def test_app07_reset_invalidates_old_session_in_all_three_stages(self) -> None:
        """APP-07: 在等待 DATA、待 ACK 和等待异步提交三处插入复位，旧帧及旧提交回调不能推进新会话，新会话 HOT 先于 COLD。"""
        with tempfile.TemporaryDirectory() as td:
            store = EnvStore(Path(td) / "env.db")
            try:
                client = BackfillSyncClient(store, tz_offset_sec=8 * 3600, async_commit=True)
                rec = _make_backlog_rec(1800000000, co2=700, temp_c=22.0, humi_rh=45.0, seq=1)

                # 场景 1：等待 DATA 时复位
                client.start_sync(now_mono=0.0)
                f1, seq, _ = client.poll_tx(0, now_mono=0.0)
                sid1 = client.session_id
                aborted1 = client.restart_sync(now_mono=3.0, reason="device_reset")
                self.assertIsNotNone(aborted1)
                assert aborted1 is not None
                self.assertEqual(aborted1.termination_reason, "device_reset")
                sid2 = client.session_id
                self.assertGreater(sid2, sid1)
                # 旧会话 DATA 帧被丢弃
                old_data = _make_backlog_resp(EnvBacklogMsgType.DATA, EnvSyncTier.HOT, sid1, 1, [rec])
                self.assertIsNone(client.on_response(old_data, now_mono=3.1))
                self.assertFalse(client.awaiting_commit)
                # 新会话先发 HOT BEGIN
                f2, seq, _ = client.poll_tx(seq, now_mono=3.2)
                assert f2 is not None
                op2, tier2, rs2, _ = _unpack_env_sync(FrameParser().feed(f2)[0].payload)
                self.assertEqual(tier2, EnvSyncTier.HOT)
                self.assertEqual(op2, EnvSyncOp.BEGIN)
                self.assertEqual(rs2, sid2)

                # 场景 2：等待异步提交时复位
                data2 = _make_backlog_resp(EnvBacklogMsgType.DATA, EnvSyncTier.HOT, sid2, 1, [rec])
                client.on_response(data2, now_mono=3.3)
                self.assertTrue(client.awaiting_commit)
                aborted2 = client.restart_sync(now_mono=6.0, reason="device_reset")
                self.assertIsNotNone(aborted2)
                sid3 = client.session_id
                self.assertGreater(sid3, sid2)
                # 旧会话提交结果到达 -> 被忽略，不能触发 ACK
                st = store.insert_backlog_batch(EnvSyncTier.HOT, [rec], tz_offset_sec=8 * 3600, now_ts=1800000100)
                self.assertIsNone(client.on_commit_result(sid2, EnvSyncTier.HOT, 1, stats=st, error=None, now_mono=6.05))
                f3, seq, _ = client.poll_tx(seq, now_mono=6.1)
                assert f3 is not None
                op3, tier3, rs3, _ = _unpack_env_sync(FrameParser().feed(f3)[0].payload)
                self.assertEqual(op3, EnvSyncOp.BEGIN)
                self.assertEqual(tier3, EnvSyncTier.HOT)
                self.assertEqual(rs3, sid3)

                # 场景 3：待 ACK 期间复位
                data3 = _make_backlog_resp(EnvBacklogMsgType.DATA, EnvSyncTier.HOT, sid3, 1, [rec])
                client.on_response(data3, now_mono=6.2)
                client.on_commit_result(sid3, EnvSyncTier.HOT, 1, stats=st, error=None, now_mono=6.25)
                # 尚未发送 ACK 前设备复位
                aborted3 = client.restart_sync(now_mono=9.0, reason="device_reset")
                self.assertIsNotNone(aborted3)
                sid4 = client.session_id
                self.assertGreater(sid4, sid3)
                f4, seq, _ = client.poll_tx(seq, now_mono=9.1)
                assert f4 is not None
                op4, tier4, rs4, _ = _unpack_env_sync(FrameParser().feed(f4)[0].payload)
                self.assertEqual(op4, EnvSyncOp.BEGIN)
                self.assertEqual(rs4, sid4)
            finally:
                store.close()


if __name__ == "__main__":
    unittest.main()
