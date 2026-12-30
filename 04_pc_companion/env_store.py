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
import threading
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Dict, List, Optional, Sequence, Tuple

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
    raw_count: int = 0
    bucket_sec: int = 0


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

    def _build_merged_points(self, start_ts: int, end_ts: int) -> List[_MergedPoint]:
        """
        顺序无关合并 env_samples 与 env_buckets，生成统一有效序列：
          - 对每个冷桶 [b_start, b_start + width)，按通道检查桶内是否存在有效原始点；
          - 某通道在桶内已有原始点时，该通道仅保留原始点（抑制冷桶该通道，杜绝重复计权）；
          - 若冷桶所有通道均已被原始点覆盖，则跳过该冷桶。
        """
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
        merged = self._build_merged_points(s_ts, e_ts)
        if not merged:
            return EnvSeries([], [], [], [], raw_count=0, bucket_sec=bucket_sec)

        if bucket_sec > 0:
            # 先按 60s 等长时间桶归并，保证每个时间片权重一致，再聚合到目标 bucket_sec
            norm_buckets: Dict[int, Tuple[List[float], List[float], List[float]]] = {}
            for pt in merged:
                b_key = (pt.ts // bucket_sec) * bucket_sec
                if b_key not in norm_buckets:
                    norm_buckets[b_key] = ([], [], [])
                tl, hl, cl = norm_buckets[b_key]
                if pt.temp_c is not None:
                    tl.append(pt.temp_c)
                if pt.humi_rh is not None:
                    hl.append(pt.humi_rh)
                if pt.co2_ppm is not None:
                    cl.append(pt.co2_ppm)

            keys = sorted(norm_buckets.keys())
            gap_sec = gap_threshold_sec if gap_threshold_sec is not None else bucket_sec
            timestamps: List[float] = []
            temps: List[float] = []
            humis: List[float] = []
            co2s: List[float] = []
            prev_ts: Optional[int] = None
            for k in keys:
                if prev_ts is not None and (k - prev_ts) > gap_sec:
                    timestamps.append(prev_ts + (k - prev_ts) * 0.5)
                    temps.append(NAN)
                    humis.append(NAN)
                    co2s.append(NAN)
                tl, hl, cl = norm_buckets[k]
                timestamps.append(float(k))
                temps.append(sum(tl) / len(tl) if tl else NAN)
                humis.append(sum(hl) / len(hl) if hl else NAN)
                co2s.append(sum(cl) / len(cl) if cl else NAN)
                prev_ts = k

            return EnvSeries(
                timestamps=timestamps,
                temp_c=temps,
                humi_rh=humis,
                co2_ppm=co2s,
                raw_count=len(keys),
                bucket_sec=bucket_sec,
            )

        raw_gap = gap_threshold_sec if gap_threshold_sec is not None else 30
        timestamps = []
        temps = []
        humis = []
        co2s = []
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

            timestamps.append(float(pt.ts))
            temps.append(pt.temp_c if pt.temp_c is not None else NAN)
            humis.append(pt.humi_rh if pt.humi_rh is not None else NAN)
            co2s.append(pt.co2_ppm if pt.co2_ppm is not None else NAN)
            prev_pt = pt

        return EnvSeries(
            timestamps=timestamps,
            temp_c=temps,
            humi_rh=humis,
            co2_ppm=co2s,
            raw_count=len(merged),
            bucket_sec=0,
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

    def export_csv(self, output_path: Path | str, start_ts: Optional[int] = None, end_ts: Optional[int] = None) -> int:
        s_ts = 0 if start_ts is None else int(start_ts)
        e_ts = int(time.time()) + MAX_CLOCK_SKEW_SEC if end_ts is None else int(end_ts)
        merged = self._build_merged_points(s_ts, e_ts)

        out_p = Path(output_path)
        out_p.parent.mkdir(parents=True, exist_ok=True)
        with out_p.open("w", newline="", encoding="utf-8-sig") as f:
            writer = csv.writer(f)
            writer.writerow(
                ["timestamp", "local_time", "co2_ppm", "temp_c", "humi_rh", "pm25", "pm10", "status_mask", "kind"]
            )
            for pt in merged:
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
        return len(merged)

    def close(self) -> None:
        with self._lock:
            try:
                self._conn.close()
            except Exception:
                pass


def is_finite(val: float) -> bool:
    return not math.isnan(val) and not math.isinf(val)
