"""
桌面四季（Pocket Seasons）室内环境历史数据 SQLite 持久化存储（WAL 模式）。

特性（对齐评审修订 v1.1 R01/R04/R08/R09）：
  - 默认存储在 %LOCALAPPDATA%\\PocketSeasons\\env_history.db，不污染项目工作区；
  - 启用 WAL 模式（journal_mode=WAL, synchronous=NORMAL），提供事务提交保证；
  - 原始点表 env_samples（实时 0x83 与热环 5s 补传）与聚合桶表 env_buckets（冷环 60s 桶）分离存储；
  - 时区显式换算：local2000_to_unix(ts2000, tz_offset_sec) = ts2000 + 946684800 - tz_offset_sec；
  - 顺序无关合并：生成图表/统计/CSV 统一有效序列时，每通道在左闭右开桶 [start, start + width) 内
    优先采用原始点，仅在缺失通道回退至冷桶均值，彻底消除到达顺序依赖与重复计权；
  - 严格空桶与离线缺口检测：5s 点间隔 > 30s 断线，连续 60s 桶缺任意单个桶（间隔 > 60s）即断线，绝不补零；
  - 旧库迁移可重复执行，完全保留既有数据与 NULL。
"""

from __future__ import annotations

import csv
import datetime
import math
import os
import sqlite3
import tempfile
import threading
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Callable, Dict, List, Optional, Sequence, Tuple
from urllib.parse import quote

from protocol import (
    ENV_BACKLOG_COLD_BUCKET_SEC,
    EnvBacklogRecord,
    EnvSyncTier,
    EnvTelemetry,
)

NAN = float("nan")
EPOCH_2000_OFFSET = 946684800  # 2000-01-01 00:00:00 UTC - 1970-01-01 00:00:00 UTC
MAX_CLOCK_SKEW_SEC = 366 * 86400

SRC_LIVE = 0
SRC_HOT_BACKFILL = 1
SRC_CLOUD = 3


def default_local_tz_offset_sec() -> int:
    """获取当前本机固定时区偏移秒数（如 UTC+8 -> +28800）。"""
    off = datetime.datetime.now().astimezone().utcoffset()
    return int(off.total_seconds()) if off is not None else 0


def local2000_to_unix(ts2000: int, tz_offset_sec: Optional[int] = None) -> int:
    """将 STM32 本地日历 2000 纪元秒转换为 UTC Unix 秒（使用有符号宽整数避免偏移错误）。"""
    offset = default_local_tz_offset_sec() if tz_offset_sec is None else int(tz_offset_sec)
    return int(ts2000) + EPOCH_2000_OFFSET - offset


def unix_to_local2000(unix_ts: int, tz_offset_sec: Optional[int] = None) -> int:
    offset = default_local_tz_offset_sec() if tz_offset_sec is None else int(tz_offset_sec)
    return int(unix_ts) - EPOCH_2000_OFFSET + offset


def default_app_data_dir() -> Path:
    base = os.environ.get("LOCALAPPDATA") or os.path.expanduser("~")
    path = Path(base) / "PocketSeasons"
    path.mkdir(parents=True, exist_ok=True)
    return path


def default_db_path() -> Path:
    return default_app_data_dir() / "env_history.db"


@dataclass
class EnvSeries:
    """带离线缺口 NaN 断点的同轴时间序列，直接供 PyQtGraph 绘图与悬停查询。"""

    timestamps: List[float]
    temp_c: List[float]
    humi_rh: List[float]
    co2_ppm: List[float]
    pm25_ug: List[float] = field(default_factory=list)
    pm10_ug: List[float] = field(default_factory=list)
    raw_count: int = 0
    bucket_sec: int = 0
    bucket_widths: List[int] = field(default_factory=list)
    is_gap_marker: List[bool] = field(default_factory=list)
    valid_minutes_temp: List[int] = field(default_factory=list)
    valid_minutes_humi: List[int] = field(default_factory=list)
    valid_minutes_co2: List[int] = field(default_factory=list)
    valid_minutes_pm: List[int] = field(default_factory=list)
    expected_minutes: int = 0


@dataclass
class BackfillInsertStats:
    inserted: int = 0
    duplicates: int = 0
    skipped: int = 0


@dataclass
class _MergedPoint:
    ts: int
    temp_c: Optional[float]
    humi_rh: Optional[float]
    co2_ppm: Optional[float]
    pm25: Optional[int]
    pm10: Optional[int]
    status_mask: int
    is_bucket: bool
    bucket_width: int


class ExportCancelledError(Exception):
    """CSV 后台导出被用户取消。"""


class EnvStore:
    """线程安全的 SQLite 环境历史数据库（原始点表 + 冷桶表分离存储）。"""

    def __init__(self, db_path: Optional[Path | str] = None) -> None:
        self.db_path = Path(db_path) if db_path is not None else default_db_path()
        self.db_path.parent.mkdir(parents=True, exist_ok=True)
        self._lock = threading.Lock()
        self._conn = sqlite3.connect(
            str(self.db_path),
            timeout=10.0,
            check_same_thread=False,
        )
        self._init_schema()

    def open_readonly_connection(self) -> sqlite3.Connection:
        """为后台读线程创建独立只读 WAL 连接（不与写线程共享连接或互斥锁）。"""
        abs_path = self.db_path.resolve().as_posix()
        uri = f"file:{quote(abs_path, safe='/:')}?mode=ro"
        conn = sqlite3.connect(
            uri,
            uri=True,
            timeout=5.0,
            isolation_level=None,
            check_same_thread=False,
        )
        conn.execute("PRAGMA query_only=ON;")
        conn.execute("PRAGMA temp_store=MEMORY;")
        return conn

    def _init_schema(self) -> None:
        with self._lock:
            cur = self._conn.cursor()
            cur.execute("PRAGMA journal_mode=WAL;")
            cur.execute("PRAGMA synchronous=NORMAL;")
            cur.execute("PRAGMA temp_store=MEMORY;")
            cur.execute(
                """
                CREATE TABLE IF NOT EXISTS env_samples (
                    ts          INTEGER PRIMARY KEY,
                    co2_ppm     INTEGER NULL,
                    temp_c      REAL    NULL,
                    humi_rh     REAL    NULL,
                    pm25        INTEGER NULL,
                    pm10        INTEGER NULL,
                    status_mask INTEGER NOT NULL
                )
                """
            )
            # 幂等迁移：旧库无损补充 source_type 列
            cols = {row[1] for row in cur.execute("PRAGMA table_info(env_samples)").fetchall()}
            if "source_type" not in cols:
                cur.execute(
                    "ALTER TABLE env_samples ADD COLUMN source_type INTEGER NOT NULL DEFAULT 0"
                )

            # 独立聚合桶表：左闭右开区间 [bucket_start_ts, bucket_start_ts + bucket_width_sec)
            cur.execute(
                """
                CREATE TABLE IF NOT EXISTS env_buckets (
                    bucket_start_ts  INTEGER NOT NULL,
                    bucket_width_sec INTEGER NOT NULL,
                    co2_ppm          INTEGER NULL,
                    temp_c           REAL    NULL,
                    humi_rh          REAL    NULL,
                    pm25             INTEGER NULL,
                    pm10             INTEGER NULL,
                    status_mask      INTEGER NOT NULL,
                    PRIMARY KEY (bucket_start_ts, bucket_width_sec)
                )
                """
            )
            # 云端增量同步游标表（按 base_url + device_id + dataset_version 隔离，v1.3 §6.1 / P1-4）
            cur.execute(
                """
                CREATE TABLE IF NOT EXISTS cloud_sync_state (
                    base_url        TEXT    NOT NULL,
                    device_id       TEXT    NOT NULL,
                    dataset_version TEXT    NOT NULL,
                    last_synced_id  INTEGER NOT NULL DEFAULT 0,
                    initial_min_ts  INTEGER NULL,
                    snapshot_max_id INTEGER NULL,
                    initial_done    INTEGER NOT NULL DEFAULT 0,
                    last_sync_ok_ts INTEGER NOT NULL DEFAULT 0,
                    PRIMARY KEY (base_url, device_id, dataset_version)
                )
                """
            )
            self._conn.commit()

    def insert_telemetry(
        self,
        telemetry: EnvTelemetry,
        ts: Optional[int] = None,
        allow_demo: bool = False,
    ) -> bool:
        """写入一条实时 0x83 环境遥测记录；DEMO 帧或全通道无效帧默认跳过。"""
        if telemetry.is_demo and not allow_demo:
            return False
        if not (telemetry.co2_valid or telemetry.trh_valid or telemetry.pm_valid):
            return False

        sample_ts = int(time.time()) if ts is None else int(ts)
        with self._lock:
            try:
                self._conn.execute("BEGIN")
                self._conn.execute(
                    """
                    INSERT OR REPLACE INTO env_samples
                        (ts, co2_ppm, temp_c, humi_rh, pm25, pm10, status_mask, source_type)
                    VALUES (?, ?, ?, ?, ?, ?, ?, ?)
                    """,
                    (
                        sample_ts,
                        telemetry.co2_ppm if telemetry.co2_valid else None,
                        telemetry.temp_c if telemetry.trh_valid else None,
                        telemetry.humi_rh if telemetry.trh_valid else None,
                        telemetry.pm25 if telemetry.pm_valid else None,
                        telemetry.pm10 if telemetry.pm_valid else None,
                        int(telemetry.status),
                        SRC_LIVE,
                    ),
                )
                self._conn.commit()
            except Exception:
                try:
                    self._conn.rollback()
                except Exception:
                    pass
                raise
        return True

    def insert_backlog_batch(
        self,
        tier: int,
        records: Sequence[EnvBacklogRecord],
        tz_offset_sec: Optional[int] = None,
        now_ts: Optional[int] = None,
        bucket_width_sec: int = ENV_BACKLOG_COLD_BUCKET_SEC,
    ) -> BackfillInsertStats:
        """
        单事务幂等写入一批补传记录（异常时完整回滚，供调用方决定不发 ACK）。
        - HOT (tier=0)  -> env_samples (source_type=1)，不覆盖同秒实时行 (source_type=0)
        - COLD (tier=1) -> env_buckets (bucket_start_ts, bucket_width_sec)
        """
        stats = BackfillInsertStats()
        ref_now = int(time.time()) if now_ts is None else int(now_ts)
        offset = default_local_tz_offset_sec() if tz_offset_sec is None else int(tz_offset_sec)

        with self._lock:
            cur = self._conn.cursor()
            try:
                cur.execute("BEGIN")
                for rec in records:
                    if not rec.ts_valid or rec.ts2000 == 0 or rec.is_demo:
                        stats.skipped += 1
                        continue
                    if not (rec.co2_valid or rec.trh_valid or rec.pm_valid):
                        stats.skipped += 1
                        continue

                    unix_ts = local2000_to_unix(rec.ts2000, offset)
                    if abs(unix_ts - ref_now) > MAX_CLOCK_SKEW_SEC:
                        stats.skipped += 1
                        continue

                    co2 = rec.co2_ppm if rec.co2_valid else None
                    temp = rec.temp_c if rec.trh_valid else None
                    humi = rec.humi_rh if rec.trh_valid else None
                    pm25 = rec.pm25 if rec.pm_valid else None
                    pm10 = rec.pm10 if rec.pm_valid else None

                    if tier == EnvSyncTier.HOT:
                        # 严格不覆盖同秒已有记录（无论是实时行还是已补传热行）
                        cur.execute(
                            """
                            INSERT OR IGNORE INTO env_samples
                                (ts, co2_ppm, temp_c, humi_rh, pm25, pm10, status_mask, source_type)
                            VALUES (?, ?, ?, ?, ?, ?, ?, ?)
                            """,
                            (unix_ts, co2, temp, humi, pm25, pm10, int(rec.status), SRC_HOT_BACKFILL),
                        )
                        if cur.rowcount > 0:
                            stats.inserted += 1
                        else:
                            stats.duplicates += 1
                    else:
                        cur.execute(
                            """
                            INSERT OR IGNORE INTO env_buckets
                                (bucket_start_ts, bucket_width_sec, co2_ppm, temp_c, humi_rh, pm25, pm10, status_mask)
                            VALUES (?, ?, ?, ?, ?, ?, ?, ?)
                            """,
                            (unix_ts, int(bucket_width_sec), co2, temp, humi, pm25, pm10, int(rec.status)),
                        )
                        if cur.rowcount > 0:
                            stats.inserted += 1
                        else:
                            stats.duplicates += 1

                self._conn.commit()
            except Exception:
                self._conn.rollback()
                raise
        return stats

    def get_latest(self) -> Optional[dict]:
        with self._lock:
            row = self._conn.execute(
                """
                SELECT ts, co2_ppm, temp_c, humi_rh, pm25, pm10, status_mask
                FROM env_samples
                ORDER BY ts DESC
                LIMIT 1
                """
            ).fetchone()
        if not row:
            return None
        return {
            "ts": int(row[0]),
            "co2_ppm": row[1],
            "temp_c": row[2],
            "humi_rh": row[3],
            "pm25": row[4],
            "pm10": row[5],
            "status_mask": int(row[6]),
        }

    def count_samples(self) -> int:
        with self._lock:
            r1 = self._conn.execute("SELECT COUNT(*) FROM env_samples").fetchone()
            r2 = self._conn.execute("SELECT COUNT(*) FROM env_buckets").fetchone()
        return (int(r1[0]) if r1 else 0) + (int(r2[0]) if r2 else 0)

    def _fetch_rows_snapshot(
        self,
        start_ts: int,
        end_ts: int,
        conn: Optional[sqlite3.Connection] = None,
    ) -> Tuple[List[tuple], List[tuple]]:
        if conn is not None:
            conn.execute("BEGIN")
            try:
                raw_rows = conn.execute(
                    """
                    SELECT ts, temp_c, humi_rh, co2_ppm, pm25, pm10, status_mask
                    FROM env_samples
                    WHERE ts >= ? AND ts <= ?
                    ORDER BY ts ASC
                    """,
                    (start_ts, end_ts),
                ).fetchall()
                bucket_rows = conn.execute(
                    """
                    SELECT bucket_start_ts, bucket_width_sec, temp_c, humi_rh, co2_ppm, pm25, pm10, status_mask
                    FROM env_buckets
                    WHERE bucket_start_ts >= ? AND bucket_start_ts <= ?
                    ORDER BY bucket_start_ts ASC, bucket_width_sec ASC
                    """,
                    (start_ts, end_ts),
                ).fetchall()
            finally:
                try:
                    conn.execute("COMMIT")
                except Exception:
                    pass
            return raw_rows, bucket_rows

        with self._lock:
            raw_rows = self._conn.execute(
                """
                SELECT ts, temp_c, humi_rh, co2_ppm, pm25, pm10, status_mask
                FROM env_samples
                WHERE ts >= ? AND ts <= ?
                ORDER BY ts ASC
                """,
                (start_ts, end_ts),
            ).fetchall()
            bucket_rows = self._conn.execute(
                """
                SELECT bucket_start_ts, bucket_width_sec, temp_c, humi_rh, co2_ppm, pm25, pm10, status_mask
                FROM env_buckets
                WHERE bucket_start_ts >= ? AND bucket_start_ts <= ?
                ORDER BY bucket_start_ts ASC, bucket_width_sec ASC
                """,
                (start_ts, end_ts),
            ).fetchall()
        return raw_rows, bucket_rows

    def _build_merged_points(
        self,
        start_ts: int,
        end_ts: int,
        conn: Optional[sqlite3.Connection] = None,
    ) -> List[_MergedPoint]:
        """
        顺序无关合并 env_samples 与 env_buckets，生成统一有效序列：
          - 对每个冷桶 [b_start, b_start + width)，按通道检查桶内是否存在有效原始点；
          - 某通道在桶内已有原始点时，该通道仅保留原始点（抑制冷桶该通道，杜绝重复计权）；
          - 若冷桶所有通道均已被原始点覆盖，则跳过该冷桶。
        """
        raw_rows, bucket_rows = self._fetch_rows_snapshot(start_ts, end_ts, conn=conn)

        merged: List[_MergedPoint] = []
        raw_pts: List[_MergedPoint] = []
        for ts, t, h, c, p25, p10, mask in raw_rows:
            pt = _MergedPoint(
                ts=int(ts),
                temp_c=float(t) if t is not None else None,
                humi_rh=float(h) if h is not None else None,
                co2_ppm=float(c) if c is not None else None,
                pm25=int(p25) if p25 is not None else None,
                pm10=int(p10) if p10 is not None else None,
                status_mask=int(mask),
                is_bucket=False,
                bucket_width=0,
            )
            raw_pts.append(pt)
            merged.append(pt)

        # 用指针扫描判断每个冷桶区间 [b_start, b_end) 内各通道是否已有原始点覆盖
        raw_idx = 0
        raw_len = len(raw_pts)
        for b_start, b_width, t, h, c, p25, p10, mask in bucket_rows:
            bs = int(b_start)
            bw = max(1, int(b_width))
            be = bs + bw
            while raw_idx < raw_len and raw_pts[raw_idx].ts < bs:
                raw_idx += 1

            has_t = False
            has_h = False
            has_c = False
            has_pm = False
            j = raw_idx
            while j < raw_len and raw_pts[j].ts < be:
                rp = raw_pts[j]
                if rp.temp_c is not None:
                    has_t = True
                if rp.humi_rh is not None:
                    has_h = True
                if rp.co2_ppm is not None:
                    has_c = True
                if rp.pm25 is not None or rp.pm10 is not None:
                    has_pm = True
                j += 1

            out_t = None if has_t else (float(t) if t is not None else None)
            out_h = None if has_h else (float(h) if h is not None else None)
            out_c = None if has_c else (float(c) if c is not None else None)
            out_p25 = None if has_pm else (int(p25) if p25 is not None else None)
            out_p10 = None if has_pm else (int(p10) if p10 is not None else None)

            if out_t is None and out_h is None and out_c is None and out_p25 is None and out_p10 is None:
                continue

            merged.append(
                _MergedPoint(
                    ts=bs,
                    temp_c=out_t,
                    humi_rh=out_h,
                    co2_ppm=out_c,
                    pm25=out_p25,
                    pm10=out_p10,
                    status_mask=int(mask),
                    is_bucket=True,
                    bucket_width=bw,
                )
            )

        merged.sort(key=lambda p: (p.ts, 1 if p.is_bucket else 0))
        return merged

    def query_range(
        self,
        start_ts: int,
        end_ts: int,
        bucket_sec: int = 0,
        gap_threshold_sec: Optional[int] = None,
        conn: Optional[sqlite3.Connection] = None,
    ) -> EnvSeries:
        """
        查询 [start_ts, end_ts] 的统一有效曲线，并严格在离线缺口/空桶处插入 NaN 断点。
        - bucket_sec == 0: 直接输出合并后的原始点 + 未被覆盖的冷桶点；
            * 原始点之间间隔 > 30s 断线；
            * 冷桶之间间隔 > prev_bucket_width（即缺任意一个整桶）断线；
            * 原始点与冷桶过渡间隔 > bucket_width + 10s 断线。
        - bucket_sec > 0 : 先按等长分钟桶归一（避免原始点与冷桶混算权重失衡），再聚合至 bucket_sec；
            * 相邻聚合桶间隔 > bucket_sec（缺桶）即断线。
        """
        s_ts = int(start_ts)
        e_ts = int(end_ts)
        merged = self._build_merged_points(s_ts, e_ts, conn=conn)
        if not merged:
            return EnvSeries([], [], [], [], raw_count=0, bucket_sec=bucket_sec)

        if bucket_sec > 0:
            # 第一步：先按 60s 等长分钟桶逐通道求均值，消除原始 5s 点与 60s 冷桶采样密度差异导致的加权失衡
            minute_buckets: Dict[
                int, Tuple[List[float], List[float], List[float], List[float], List[float]]
            ] = {}
            for pt in merged:
                m_key = (pt.ts // 60) * 60
                if m_key not in minute_buckets:
                    minute_buckets[m_key] = ([], [], [], [], [])
                tl, hl, cl, p25l, p10l = minute_buckets[m_key]
                if pt.temp_c is not None:
                    tl.append(pt.temp_c)
                if pt.humi_rh is not None:
                    hl.append(pt.humi_rh)
                if pt.co2_ppm is not None:
                    cl.append(pt.co2_ppm)
                if pt.pm25 is not None:
                    p25l.append(float(pt.pm25))
                if pt.pm10 is not None:
                    p10l.append(float(pt.pm10))

            # 第二步：将有效分钟均值等权汇总到目标 bucket_sec（空分钟不计分母，记录逐通道有效分钟数）
            agg_buckets: Dict[
                int, Tuple[List[float], List[float], List[float], List[float], List[float]]
            ] = {}
            for m_key in sorted(minute_buckets.keys()):
                tl, hl, cl, p25l, p10l = minute_buckets[m_key]
                b_key = (m_key // bucket_sec) * bucket_sec
                if b_key not in agg_buckets:
                    agg_buckets[b_key] = ([], [], [], [], [])
                atl, ahl, acl, ap25l, ap10l = agg_buckets[b_key]
                if tl:
                    atl.append(sum(tl) / len(tl))
                if hl:
                    ahl.append(sum(hl) / len(hl))
                if cl:
                    acl.append(sum(cl) / len(cl))
                if p25l:
                    ap25l.append(sum(p25l) / len(p25l))
                if p10l:
                    ap10l.append(sum(p10l) / len(p10l))

            keys = sorted(agg_buckets.keys())
            gap_sec = gap_threshold_sec if gap_threshold_sec is not None else bucket_sec
            expected_min = max(1, bucket_sec // 60) if bucket_sec >= 60 else 1
            timestamps: List[float] = []
            temps: List[float] = []
            humis: List[float] = []
            co2s: List[float] = []
            pm25s: List[float] = []
            pm10s: List[float] = []
            widths: List[int] = []
            gaps: List[bool] = []
            vm_t: List[int] = []
            vm_h: List[int] = []
            vm_c: List[int] = []
            vm_pm: List[int] = []
            prev_ts: Optional[int] = None
            for k in keys:
                if prev_ts is not None and (k - prev_ts) > gap_sec:
                    timestamps.append(prev_ts + (k - prev_ts) * 0.5)
                    temps.append(NAN)
                    humis.append(NAN)
                    co2s.append(NAN)
                    pm25s.append(NAN)
                    pm10s.append(NAN)
                    widths.append(-1)
                    gaps.append(True)
                    vm_t.append(0)
                    vm_h.append(0)
                    vm_c.append(0)
                    vm_pm.append(0)
                atl, ahl, acl, ap25l, ap10l = agg_buckets[k]
                timestamps.append(float(k))
                temps.append(sum(atl) / len(atl) if atl else NAN)
                humis.append(sum(ahl) / len(ahl) if ahl else NAN)
                co2s.append(sum(acl) / len(acl) if acl else NAN)
                pm25s.append(sum(ap25l) / len(ap25l) if ap25l else NAN)
                pm10s.append(sum(ap10l) / len(ap10l) if ap10l else NAN)
                widths.append(int(bucket_sec))
                gaps.append(False)
                vm_t.append(len(atl))
                vm_h.append(len(ahl))
                vm_c.append(len(acl))
                vm_pm.append(max(len(ap25l), len(ap10l)))
                prev_ts = k

            return EnvSeries(
                timestamps=timestamps,
                temp_c=temps,
                humi_rh=humis,
                co2_ppm=co2s,
                pm25_ug=pm25s,
                pm10_ug=pm10s,
                raw_count=len(keys),
                bucket_sec=bucket_sec,
                bucket_widths=widths,
                is_gap_marker=gaps,
                valid_minutes_temp=vm_t,
                valid_minutes_humi=vm_h,
                valid_minutes_co2=vm_c,
                valid_minutes_pm=vm_pm,
                expected_minutes=expected_min,
            )

        raw_gap = gap_threshold_sec if gap_threshold_sec is not None else 30
        timestamps = []
        temps = []
        humis = []
        co2s = []
        pm25s = []
        pm10s = []
        widths = []
        gaps = []
        prev_pt: Optional[_MergedPoint] = None
        for pt in merged:
            if prev_pt is not None:
                dt = pt.ts - prev_pt.ts
                if not prev_pt.is_bucket and not pt.is_bucket:
                    limit = raw_gap
                elif prev_pt.is_bucket and pt.is_bucket:
                    # 严格空桶判定：60s 连续桶差值 == 60s；缺一个桶为 120s > 60s -> 断线
                    limit = max(prev_pt.bucket_width, 1)
                else:
                    bw = prev_pt.bucket_width if prev_pt.is_bucket else pt.bucket_width
                    limit = bw + 10

                if dt > limit:
                    timestamps.append(prev_pt.ts + dt * 0.5)
                    temps.append(NAN)
                    humis.append(NAN)
                    co2s.append(NAN)
                    pm25s.append(NAN)
                    pm10s.append(NAN)
                    widths.append(-1)
                    gaps.append(True)

            timestamps.append(float(pt.ts))
            temps.append(pt.temp_c if pt.temp_c is not None else NAN)
            humis.append(pt.humi_rh if pt.humi_rh is not None else NAN)
            co2s.append(pt.co2_ppm if pt.co2_ppm is not None else NAN)
            pm25s.append(float(pt.pm25) if pt.pm25 is not None else NAN)
            pm10s.append(float(pt.pm10) if pt.pm10 is not None else NAN)
            widths.append(int(pt.bucket_width) if pt.is_bucket else 0)
            gaps.append(False)
            prev_pt = pt

        return EnvSeries(
            timestamps=timestamps,
            temp_c=temps,
            humi_rh=humis,
            co2_ppm=co2s,
            pm25_ug=pm25s,
            pm10_ug=pm10s,
            raw_count=len(merged),
            bucket_sec=0,
            bucket_widths=widths,
            is_gap_marker=gaps,
            expected_minutes=0,
        )

    def query_recent(self, hours: float, now_ts: Optional[int] = None) -> EnvSeries:
        end_ts = int(time.time()) if now_ts is None else int(now_ts)
        start_ts = end_ts - int(round(hours * 3600))
        if hours <= 24.0:
            bucket_sec = 0
        elif hours <= 24.0 * 7:
            bucket_sec = 60  # 7D -> 1 min buckets
        else:
            bucket_sec = 300  # 30D -> 5 min buckets
        return self.query_range(start_ts, end_ts, bucket_sec=bucket_sec)

    def query_recent_readonly(
        self,
        hours: float,
        now_ts: Optional[int] = None,
        include_counts: bool = False,
    ) -> Tuple[EnvSeries, Optional[Tuple[int, int]]]:
        """
        使用独立只读 WAL 连接查询区间曲线（不获取写入锁，避免阻塞通信写入线程）。
        返回 (EnvSeries, (raw_rows_count, bucket_rows_count) or None)。
        """
        end_ts = int(time.time()) if now_ts is None else int(now_ts)
        start_ts = end_ts - int(round(hours * 3600))
        if hours <= 24.0:
            bucket_sec = 0
        elif hours <= 24.0 * 7:
            bucket_sec = 60
        else:
            bucket_sec = 300

        ro = self.open_readonly_connection()
        try:
            series = self.query_range(start_ts, end_ts, bucket_sec=bucket_sec, conn=ro)
            counts: Optional[Tuple[int, int]] = None
            if include_counts:
                r1 = ro.execute("SELECT COUNT(*) FROM env_samples").fetchone()
                r2 = ro.execute("SELECT COUNT(*) FROM env_buckets").fetchone()
                counts = (int(r1[0]) if r1 else 0, int(r2[0]) if r2 else 0)
            return series, counts
        finally:
            try:
                ro.close()
            except Exception:
                pass

    def export_csv(self, output_path: Path | str, start_ts: Optional[int] = None, end_ts: Optional[int] = None) -> int:
        return self.export_csv_atomic(output_path, start_ts=start_ts, end_ts=end_ts, use_readonly=False)

    def export_csv_atomic(
        self,
        output_path: Path | str,
        start_ts: Optional[int] = None,
        end_ts: Optional[int] = None,
        *,
        use_readonly: bool = True,
        cancel_check: Optional[Callable[[], bool]] = None,
        chunk_size: int = 2000,
    ) -> int:
        """
        原子分块导出合并明细 CSV：
          - 冻结 [start_ts, end_ts] 与同一 WAL 只读快照，跨块保留左闭右开桶合并语义；
          - 先写入目标同目录临时文件，全部刷盘关闭后用 os.replace 原子替换；
          - 中途取消或发生 IO/权限错误时清理临时文件，目标原文件不受损。
        """
        s_ts = 0 if start_ts is None else int(start_ts)
        e_ts = int(time.time()) + MAX_CLOCK_SKEW_SEC if end_ts is None else int(end_ts)

        if cancel_check is not None and cancel_check():
            raise ExportCancelledError("导出已取消")

        if use_readonly:
            ro = self.open_readonly_connection()
            try:
                merged = self._build_merged_points(s_ts, e_ts, conn=ro)
            finally:
                try:
                    ro.close()
                except Exception:
                    pass
        else:
            merged = self._build_merged_points(s_ts, e_ts)

        if cancel_check is not None and cancel_check():
            raise ExportCancelledError("导出已取消")

        out_p = Path(output_path)
        out_p.parent.mkdir(parents=True, exist_ok=True)
        tmp_path: Optional[Path] = None
        try:
            fd, tmp_name = tempfile.mkstemp(
                prefix=".pocket_seasons_export_",
                suffix=".tmp",
                dir=str(out_p.parent),
            )
            tmp_path = Path(tmp_name)
            with os.fdopen(fd, "w", newline="", encoding="utf-8-sig") as f:
                writer = csv.writer(f)
                writer.writerow(
                    ["timestamp", "local_time", "co2_ppm", "temp_c", "humi_rh", "pm25", "pm10", "status_mask", "kind"]
                )
                step = max(1, int(chunk_size))
                for idx, pt in enumerate(merged):
                    if (idx % step) == 0 and cancel_check is not None and cancel_check():
                        raise ExportCancelledError("导出已取消")
                    dt_str = datetime.datetime.fromtimestamp(pt.ts).strftime("%Y-%m-%d %H:%M:%S")
                    writer.writerow(
                        [
                            pt.ts,
                            dt_str,
                            "" if pt.co2_ppm is None else int(round(pt.co2_ppm)),
                            "" if pt.temp_c is None else f"{pt.temp_c:.1f}",
                            "" if pt.humi_rh is None else f"{pt.humi_rh:.1f}",
                            "" if pt.pm25 is None else pt.pm25,
                            "" if pt.pm10 is None else pt.pm10,
                            f"0x{pt.status_mask:02X}",
                            f"bucket_{pt.bucket_width}s" if pt.is_bucket else "raw",
                        ]
                    )
                f.flush()
            if cancel_check is not None and cancel_check():
                raise ExportCancelledError("导出已取消")
            os.replace(str(tmp_path), str(out_p))
            tmp_path = None
            return len(merged)
        finally:
            if tmp_path is not None:
                try:
                    tmp_path.unlink(missing_ok=True)
                except Exception:
                    pass

    def backup_database_online(self, backup_path: Optional[Path | str] = None) -> Path:
        """首次启用云端模式前调用 SQLite 在线备份保留旧库（v1.3 P1-4）。"""
        if backup_path is None:
            stamp = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
            out_path = self.db_path.parent / f"{self.db_path.stem}_pre_cloud_{stamp}{self.db_path.suffix}"
        else:
            out_path = Path(backup_path)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        with self._lock:
            dst = sqlite3.connect(str(out_path))
            try:
                self._conn.backup(dst)
            finally:
                dst.close()
        return out_path

    def get_cloud_sync_state(
        self,
        base_url: str,
        device_id: str,
        dataset_version: str,
    ) -> Optional[dict]:
        with self._lock:
            row = self._conn.execute(
                """
                SELECT base_url, device_id, dataset_version, last_synced_id,
                       initial_min_ts, snapshot_max_id, initial_done, last_sync_ok_ts
                FROM cloud_sync_state
                WHERE base_url = ? AND device_id = ? AND dataset_version = ?
                """,
                (base_url, device_id, dataset_version),
            ).fetchone()
        if row is None:
            return None
        return {
            "base_url": row[0],
            "device_id": row[1],
            "dataset_version": row[2],
            "last_synced_id": int(row[3]),
            "initial_min_ts": None if row[4] is None else int(row[4]),
            "snapshot_max_id": None if row[5] is None else int(row[5]),
            "initial_done": bool(row[6]),
            "last_sync_ok_ts": int(row[7]),
        }

    def get_latest_cloud_sync_state(self, base_url: str, device_id: str) -> Optional[dict]:
        with self._lock:
            row = self._conn.execute(
                """
                SELECT base_url, device_id, dataset_version, last_synced_id,
                       initial_min_ts, snapshot_max_id, initial_done, last_sync_ok_ts
                FROM cloud_sync_state
                WHERE base_url = ? AND device_id = ?
                ORDER BY last_sync_ok_ts DESC, last_synced_id DESC
                LIMIT 1
                """,
                (base_url, device_id),
            ).fetchone()
        if row is None:
            return None
        return {
            "base_url": row[0],
            "device_id": row[1],
            "dataset_version": row[2],
            "last_synced_id": int(row[3]),
            "initial_min_ts": None if row[4] is None else int(row[4]),
            "snapshot_max_id": None if row[5] is None else int(row[5]),
            "initial_done": bool(row[6]),
            "last_sync_ok_ts": int(row[7]),
        }

    def commit_cloud_sync_page(
        self,
        *,
        base_url: str,
        device_id: str,
        dataset_version: str,
        points: Sequence[dict],
        next_id: int,
        initial_min_ts: Optional[int],
        snapshot_max_id: Optional[int],
        initial_done: bool,
        sync_ok_ts: int,
    ) -> int:
        """
        在同一个 SQLite 事务中原子写入本页云端样本与推进 last_synced_id 游标。
        任一步失败即整页回滚，绝不提前推进游标（v1.3 §6.1 / CR06）。
        """
        written = 0
        with self._lock:
            try:
                self._conn.execute("BEGIN IMMEDIATE")
                for pt in points:
                    ts = int(pt["ts"])
                    st = int(pt["st"])
                    co2 = None if pt.get("co2") is None else int(pt["co2"])
                    temp_c = None if pt.get("temp_c") is None else float(pt["temp_c"])
                    humi_rh = None if pt.get("humi_rh") is None else float(pt["humi_rh"])
                    pm25 = None if pt.get("pm25") is None else int(pt["pm25"])
                    pm10 = None if pt.get("pm10") is None else int(pt["pm10"])
                    self._conn.execute(
                        """
                        INSERT OR REPLACE INTO env_samples
                            (ts, co2_ppm, temp_c, humi_rh, pm25, pm10, status_mask, source_type)
                        VALUES (?, ?, ?, ?, ?, ?, ?, ?)
                        """,
                        (ts, co2, temp_c, humi_rh, pm25, pm10, st, SRC_CLOUD),
                    )
                    written += 1

                self._conn.execute(
                    """
                    INSERT INTO cloud_sync_state (
                        base_url, device_id, dataset_version, last_synced_id,
                        initial_min_ts, snapshot_max_id, initial_done, last_sync_ok_ts
                    ) VALUES (?, ?, ?, ?, ?, ?, ?, ?)
                    ON CONFLICT(base_url, device_id, dataset_version) DO UPDATE SET
                        last_synced_id  = excluded.last_synced_id,
                        initial_min_ts  = excluded.initial_min_ts,
                        snapshot_max_id = excluded.snapshot_max_id,
                        initial_done    = excluded.initial_done,
                        last_sync_ok_ts = excluded.last_sync_ok_ts
                    """,
                    (
                        base_url,
                        device_id,
                        dataset_version,
                        int(next_id),
                        None if initial_min_ts is None else int(initial_min_ts),
                        None if snapshot_max_id is None else int(snapshot_max_id),
                        1 if initial_done else 0,
                        int(sync_ok_ts),
                    ),
                )
                self._conn.execute("COMMIT")
            except Exception:
                try:
                    self._conn.execute("ROLLBACK")
                except Exception:
                    pass
                raise
        return written

    def audit_cloud_overlap(self, cloud_points: Sequence[dict]) -> List[dict]:
        """
        对旧本地库与云端重叠时段输出差异清单（不盲目按 ±2s 删除近邻样本，v1.3 P1-4）。
        """
        diffs: List[dict] = []
        with self._lock:
            for pt in cloud_points:
                ts = int(pt["ts"])
                row = self._conn.execute(
                    "SELECT co2_ppm, temp_c, humi_rh, pm25, pm10, status_mask, source_type "
                    "FROM env_samples WHERE ts = ?",
                    (ts,),
                ).fetchone()
                if row is None:
                    continue
                if (
                    row[0] != pt.get("co2")
                    or row[3] != pt.get("pm25")
                    or row[4] != pt.get("pm10")
                    or int(row[5]) != int(pt.get("st", 0))
                ):
                    diffs.append(
                        {
                            "ts": ts,
                            "local": {
                                "co2": row[0],
                                "temp_c": row[1],
                                "humi_rh": row[2],
                                "pm25": row[3],
                                "pm10": row[4],
                                "st": row[5],
                                "source_type": row[6],
                            },
                            "cloud": pt,
                        }
                    )
        return diffs

    def close(self) -> None:
        with self._lock:
            try:
                self._conn.close()
            except Exception:
                pass


def is_finite(val: float) -> bool:
    return not math.isnan(val) and not math.isinf(val)
