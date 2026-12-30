"""
离线环境补传全链路单元测试（覆盖评审验收矩阵 T01–T05、T08–T10）。
"""

from __future__ import annotations

import math
import sqlite3
import struct
import tempfile
import unittest
from pathlib import Path

from backfill_client import BackfillSyncClient
from env_store import EnvStore, local2000_to_unix, unix_to_local2000
from protocol import (
    Cmd,
    ENV_BFLAG_HAS_MORE,
    ENV_REC_FLAG_IS_AGG,
    ENV_REC_FLAG_TS_VALID,
    ENV_STATUS_CO2_VALID,
    ENV_STATUS_TRH_VALID,
    EnvBacklogMsgType,
    EnvBacklogRecord,
    EnvBacklogResponse,
    EnvSyncOp,
    EnvSyncTier,
    EnvTelemetry,
    FrameParser,
    build_env_sync,
    encode_env_backlog_record,
    encode_frame,
    parse_env_backlog,
)


def _mk_rec(
    ts2000: int,
    seq: int,
    co2: int | None = 600,
    temp: float | None = 22.0,
    humi: float | None = 50.0,
    is_agg: bool = False,
    ts_valid: bool = True,
) -> EnvBacklogRecord:
    status = 0
    if co2 is not None:
        status |= ENV_STATUS_CO2_VALID
    if temp is not None or humi is not None:
        status |= ENV_STATUS_TRH_VALID
    rec_flags = (ENV_REC_FLAG_TS_VALID if ts_valid else 0) | (ENV_REC_FLAG_IS_AGG if is_agg else 0)
    return EnvBacklogRecord(
        ts2000=ts2000,
        seq=seq,
        pm25=None,
        pm10=None,
        co2_ppm=co2,
        temp_c=temp,
        humi_rh=humi,
        status=status,
        rec_flags=rec_flags,
        pm_valid=False,
        co2_valid=co2 is not None,
        trh_valid=(temp is not None or humi is not None),
        is_demo=False,
        ts_valid=ts_valid,
        is_agg=is_agg,
    )


class TestOfflineBackfill(unittest.TestCase):
    def test_t01_timezone_local2000_to_unix(self) -> None:
        # R01 反例向量：UTC+8 的 2026-12-30 12:00:00 -> ts2000=851947200 -> unix=1798603200
        self.assertEqual(local2000_to_unix(851947200, tz_offset_sec=8 * 3600), 1798603200)
        self.assertEqual(unix_to_local2000(1798603200, tz_offset_sec=8 * 3600), 851947200)
        # UTC+0
        self.assertEqual(local2000_to_unix(851947200, tz_offset_sec=0), 1798632000)

    def test_t08_golden_vector_and_malformed_frames(self) -> None:
        rec_bytes = encode_env_backlog_record(
            ts2000=0x01020304,
            seq=1,
            pm25=0,
            pm10=0,
            co2_ppm=600,
            temp_x10=-15,
            humi_x10=500,
            status=0x06,
            rec_flags=ENV_REC_FLAG_TS_VALID,
        )
        self.assertEqual(
            rec_bytes,
            bytes.fromhex("04 03 02 01 01 00 00 00 00 00 58 02 F1 FF F4 01 06 01"),
        )

        hdr = struct.pack("<BBBBHHHH", 1, EnvBacklogMsgType.DATA, EnvSyncTier.HOT, 1, 7, 0, 1, 0)
        frame = encode_frame(Cmd.ENV_BACKLOG, 1, hdr + rec_bytes)
        p = FrameParser()
        f = p.feed(frame)[0]
        resp = parse_env_backlog(f.payload)
        assert resp is not None
        self.assertEqual(resp.session_id, 7)
        self.assertEqual(len(resp.records), 1)
        self.assertEqual(resp.records[0].co2_ppm, 600)
        self.assertEqual(resp.records[0].temp_c, -1.5)
        self.assertEqual(resp.records[0].humi_rh, 50.0)

        # 错版本 / 保留位非 0 / 截断 / 层与聚合标志矛盾 均必须拒收
        self.assertIsNone(parse_env_backlog(b"\x02" + f.payload[1:]))
        bad_resv = bytearray(f.payload)
        bad_resv[3] |= 0x40
        self.assertIsNone(parse_env_backlog(bytes(bad_resv)))
        self.assertIsNone(parse_env_backlog(f.payload[:-1]))
        bad_tier = bytearray(f.payload)
        bad_tier[2] = EnvSyncTier.COLD  # COLD 却带非聚合记录
        self.assertIsNone(parse_env_backlog(bytes(bad_tier)))

    def test_t05_t09_order_independent_merge_and_empty_bucket_gap(self) -> None:
        # R04/R09: 冷点先到 vs 热点先到必须产生完全一致的有效序列，且缺单个 60s 桶必须断线
        tz = 8 * 3600
        base_local = 851947200  # 2026-12-30 12:00:00 UTC+8
        base_unix = local2000_to_unix(base_local, tz)

        hot_recs = [
            _mk_rec(base_local + 2, 1, co2=610, temp=22.1, humi=45.0, is_agg=False),
            _mk_rec(base_local + 7, 2, co2=620, temp=22.2, humi=45.2, is_agg=False),
        ]
        # 3 个冷桶：12:00 (被热点覆盖)、12:01 (独立)、12:03 (与 12:01 之间缺 12:02 空桶 -> 必须断线)
        cold_recs = [
            _mk_rec(base_local, 1, co2=999, temp=99.0, humi=99.0, is_agg=True),
            _mk_rec(base_local + 60, 2, co2=630, temp=22.5, humi=46.0, is_agg=True),
            _mk_rec(base_local + 180, 3, co2=650, temp=23.0, humi=47.0, is_agg=True),
        ]

        def run_order(cold_first: bool):
            with tempfile.TemporaryDirectory() as td:
                store = EnvStore(Path(td) / "env.db")
                try:
                    if cold_first:
                        store.insert_backlog_batch(EnvSyncTier.COLD, cold_recs, tz_offset_sec=tz, now_ts=base_unix + 300)
                        store.insert_backlog_batch(EnvSyncTier.HOT, hot_recs, tz_offset_sec=tz, now_ts=base_unix + 300)
                    else:
                        store.insert_backlog_batch(EnvSyncTier.HOT, hot_recs, tz_offset_sec=tz, now_ts=base_unix + 300)
                        store.insert_backlog_batch(EnvSyncTier.COLD, cold_recs, tz_offset_sec=tz, now_ts=base_unix + 300)
                    # 重复导入不影响结果
                    store.insert_backlog_batch(EnvSyncTier.COLD, cold_recs, tz_offset_sec=tz, now_ts=base_unix + 300)
                    return store.query_range(base_unix - 10, base_unix + 300, bucket_sec=0)
                finally:
                    store.close()

        s1 = run_order(cold_first=True)
        s2 = run_order(cold_first=False)
        self.assertEqual(s1.timestamps, s2.timestamps)
        # 12:00 冷桶(999/99.0)应完全被热点覆盖不出现
        self.assertNotIn(999.0, [v for v in s1.co2_ppm if not math.isnan(v)])
        # 2 个热点 + 12:01 冷桶 + NaN(缺12:02空桶) + 12:03 冷桶 = 5 点
        self.assertEqual(len(s1.timestamps), 5)
        self.assertTrue(math.isnan(s1.co2_ppm[3]))
        self.assertEqual(s1.co2_ppm[4], 650.0)

    def test_t09_legacy_db_idempotent_migration(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            db = Path(td) / "legacy.db"
            conn = sqlite3.connect(str(db))
            conn.execute(
                """
                CREATE TABLE env_samples (
                    ts INTEGER PRIMARY KEY, co2_ppm INTEGER NULL, temp_c REAL NULL,
                    humi_rh REAL NULL, pm25 INTEGER NULL, pm10 INTEGER NULL, status_mask INTEGER NOT NULL
                )
                """
            )
            conn.execute("INSERT INTO env_samples VALUES (1798603200, NULL, 21.5, 48.0, NULL, NULL, 4)")
            conn.commit()
            conn.close()

            # 连续初始化迁移两次，原有 NULL 与数据必须完整保留
            for _ in range(2):
                s = EnvStore(db)
                latest = s.get_latest()
                assert latest is not None
                self.assertIsNone(latest["co2_ppm"])
                self.assertAlmostEqual(latest["temp_c"], 21.5)
                s.close()

    def test_t02_t03_t10_backfill_client_hot_then_cold_and_dedup(self) -> None:
        tz = 8 * 3600
        base_local = 851947200
        base_unix = local2000_to_unix(base_local, tz)
        with tempfile.TemporaryDirectory() as td:
            store = EnvStore(Path(td) / "env.db")
            try:
                # 模拟重连瞬间实时 0x83 先入库（R02 场景）
                store.insert_telemetry(
                    EnvTelemetry(1, 6, False, True, True, False, None, None, 700, 23.0, 50.0),
                    ts=base_unix + 600,
                )
                client = BackfillSyncClient(store, timeout_s=0.5, min_gap_s=0.0, tz_offset_sec=tz)
                self.assertTrue(client.start_sync(now_mono=1.0))
                # 重复 start_sync (重复 DEV_INFO) 不并发启动新会话
                self.assertFalse(client.start_sync(now_mono=1.1))

                # 1. 发送 HOT BEGIN
                tx, seq, done = client.poll_tx(0, now_mono=1.0)
                self.assertIsNotNone(tx)
                self.assertIsNone(done)

                # 模拟收到 HOT DATA batch 0（两条 10 分钟前的离线点，必须不被实时行过滤！）
                hot_resp = EnvBacklogResponse(
                    ver=1,
                    msg_type=EnvBacklogMsgType.DATA,
                    tier=EnvSyncTier.HOT,
                    has_more=False,
                    overwritten=False,
                    session_id=1,
                    batch_id=0,
                    end_seq=2,
                    aux=0,
                    records=[
                        _mk_rec(base_local, 1, co2=601, temp=22.0, humi=45.0),
                        _mk_rec(base_local + 5, 2, co2=602, temp=22.1, humi=45.1),
                    ],
                )
                self.assertIsNone(client.on_response(hot_resp, now_mono=1.05, now_unix=base_unix + 600))
                # 重复 DATA 重发 ACK 但不重复累加 inserted
                self.assertIsNone(client.on_response(hot_resp, now_mono=1.06, now_unix=base_unix + 600))

                # 发送 HOT ACK
                tx2, seq, _ = client.poll_tx(seq, now_mono=1.1)
                self.assertIsNotNone(tx2)

                # HOT END -> 自动切换至 COLD (session_id=2)
                hot_end = EnvBacklogResponse(1, EnvBacklogMsgType.END, EnvSyncTier.HOT, False, False, 1, 1, 0, 0, [])
                self.assertIsNone(client.on_response(hot_end, now_mono=1.15, now_unix=base_unix + 600))

                # COLD BEGIN -> COLD END -> 返回最终 summary
                tx3, seq, _ = client.poll_tx(seq, now_mono=1.2)
                self.assertIsNotNone(tx3)
                cold_end = EnvBacklogResponse(1, EnvBacklogMsgType.END, EnvSyncTier.COLD, False, False, 2, 0, 0, 0, [])
                summary = client.on_response(cold_end, now_mono=1.25, now_unix=base_unix + 600)
                assert summary is not None
                self.assertTrue(summary.ok)
                self.assertEqual(summary.inserted, 2)
                self.assertEqual(summary.duplicates, 2)
                self.assertEqual(store.count_samples(), 3)
            finally:
                store.close()


if __name__ == "__main__":
    unittest.main()
