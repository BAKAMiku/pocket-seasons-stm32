"""
桌面四季（Pocket Seasons）室内环境历史数据 SQLite 持久化存储（WAL 模式）。

特性：
  - 默认存储在 %LOCALAPPDATA%\\PocketSeasons\\env_history.db，不污染项目工作区；
  - 启用 WAL 模式（journal_mode=WAL, synchronous=NORMAL），支持后台采集与 UI 并发读取且抗异常断电；
  - 按 0x83 有效位存 NULL（绝不填 0），DEMO 帧默认跳过不入库；
  - 支持 1H / 6H / 24H / 7D / 30D 查询、长区间自动分桶降采样，以及离线缺口自动插入 NaN 断点；
  - 支持导出 CSV。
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
from typing import List, Optional, Tuple

from protocol import EnvTelemetry

NAN = float("nan")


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


class EnvStore:
    """线程安全的 SQLite 环境历史数据库。"""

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
            self._conn.commit()

    def insert_telemetry(
        self,
        telemetry: EnvTelemetry,
        ts: Optional[int] = None,
        allow_demo: bool = False,
    ) -> bool:
        """写入一条 0x83 环境遥测记录；DEMO 帧或全通道无效帧默认跳过。"""
        if telemetry.is_demo and not allow_demo:
            return False
        if not (telemetry.co2_valid or telemetry.trh_valid or telemetry.pm_valid):
            return False

        sample_ts = int(time.time()) if ts is None else int(ts)
        with self._lock:
            self._conn.execute(
                """
                INSERT OR REPLACE INTO env_samples
                    (ts, co2_ppm, temp_c, humi_rh, pm25, pm10, status_mask)
                VALUES (?, ?, ?, ?, ?, ?, ?)
                """,
                (
                    sample_ts,
                    telemetry.co2_ppm if telemetry.co2_valid else None,
                    telemetry.temp_c if telemetry.trh_valid else None,
                    telemetry.humi_rh if telemetry.trh_valid else None,
                    telemetry.pm25 if telemetry.pm_valid else None,
                    telemetry.pm10 if telemetry.pm_valid else None,
                    int(telemetry.status),
                ),
            )
            self._conn.commit()
        return True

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
            row = self._conn.execute("SELECT COUNT(*) FROM env_samples").fetchone()
        return int(row[0]) if row else 0

    def query_range(
        self,
        start_ts: int,
        end_ts: int,
        bucket_sec: int = 0,
        gap_threshold_sec: Optional[int] = None,
    ) -> EnvSeries:
        """
        查询 [start_ts, end_ts] 区间的环境曲线，并在离线缺口处插入 NaN 断点。
        - bucket_sec == 0: 原始点直出（适合 1H / 6H / 24H），默认缺口阈值 30s；
        - bucket_sec > 0 : 按 bucket_sec 分桶求均值（适合 7D / 30D），默认缺口阈值 max(30, 2 * bucket_sec + 5)。
        """
        s_ts = int(start_ts)
        e_ts = int(end_ts)
        if bucket_sec > 0:
            gap_sec = gap_threshold_sec if gap_threshold_sec is not None else max(30, bucket_sec * 2 + 5)
            sql = """
                SELECT
                    (ts / ?) * ? AS bucket_ts,
                    AVG(temp_c),
                    AVG(humi_rh),
                    AVG(co2_ppm)
                FROM env_samples
                WHERE ts >= ? AND ts <= ?
                GROUP BY bucket_ts
                ORDER BY bucket_ts ASC
            """
            params: Tuple = (bucket_sec, bucket_sec, s_ts, e_ts)
        else:
            gap_sec = gap_threshold_sec if gap_threshold_sec is not None else 30
            sql = """
                SELECT ts, temp_c, humi_rh, co2_ppm
                FROM env_samples
                WHERE ts >= ? AND ts <= ?
                ORDER BY ts ASC
            """
            params = (s_ts, e_ts)

        with self._lock:
            rows = self._conn.execute(sql, params).fetchall()

        timestamps: List[float] = []
        temps: List[float] = []
        humis: List[float] = []
        co2s: List[float] = []

        prev_ts: Optional[float] = None
        for r_ts, r_temp, r_humi, r_co2 in rows:
            cur_ts = float(r_ts)
            if prev_ts is not None and (cur_ts - prev_ts) > gap_sec:
                # 在相邻离线缺口中间插入 NaN 断点，确保折线不跨缺口连直线、不补零
                timestamps.append(prev_ts + (cur_ts - prev_ts) * 0.5)
                temps.append(NAN)
                humis.append(NAN)
                co2s.append(NAN)
            timestamps.append(cur_ts)
            temps.append(float(r_temp) if r_temp is not None else NAN)
            humis.append(float(r_humi) if r_humi is not None else NAN)
            co2s.append(float(r_co2) if r_co2 is not None else NAN)
            prev_ts = cur_ts

        return EnvSeries(
            timestamps=timestamps,
            temp_c=temps,
            humi_rh=humis,
            co2_ppm=co2s,
            raw_count=len(rows),
            bucket_sec=bucket_sec,
        )

    def query_recent(self, hours: float, now_ts: Optional[int] = None) -> EnvSeries:
        end_ts = int(time.time()) if now_ts is None else int(now_ts)
        start_ts = end_ts - int(round(hours * 3600))
        if hours <= 24.0:
            bucket_sec = 0
        elif hours <= 24.0 * 7:
            bucket_sec = 60  # 7D -> 1 min buckets (~10,080 pts max)
        else:
            bucket_sec = 300  # 30D -> 5 min buckets (~8,640 pts max)
        return self.query_range(start_ts, end_ts, bucket_sec=bucket_sec)

    def export_csv(self, output_path: Path | str, start_ts: Optional[int] = None, end_ts: Optional[int] = None) -> int:
        where = []
        params: List[int] = []
        if start_ts is not None:
            where.append("ts >= ?")
            params.append(int(start_ts))
        if end_ts is not None:
            where.append("ts <= ?")
            params.append(int(end_ts))
        clause = f"WHERE {' AND '.join(where)}" if where else ""
        sql = f"""
            SELECT ts, co2_ppm, temp_c, humi_rh, pm25, pm10, status_mask
            FROM env_samples
            {clause}
            ORDER BY ts ASC
        """
        with self._lock:
            rows = self._conn.execute(sql, params).fetchall()

        out_p = Path(output_path)
        out_p.parent.mkdir(parents=True, exist_ok=True)
        with out_p.open("w", newline="", encoding="utf-8-sig") as f:
            writer = csv.writer(f)
            writer.writerow(["timestamp", "local_time", "co2_ppm", "temp_c", "humi_rh", "pm25", "pm10", "status_mask"])
            for ts, co2, temp, humi, pm25, pm10, mask in rows:
                dt_str = datetime.datetime.fromtimestamp(ts).strftime("%Y-%m-%d %H:%M:%S")
                writer.writerow([
                    ts,
                    dt_str,
                    "" if co2 is None else co2,
                    "" if temp is None else f"{temp:.1f}",
                    "" if humi is None else f"{humi:.1f}",
                    "" if pm25 is None else pm25,
                    "" if pm10 is None else pm10,
                    f"0x{int(mask):02X}",
                ])
        return len(rows)

    def close(self) -> None:
        with self._lock:
            try:
                self._conn.close()
            except Exception:
                pass


def is_finite(val: float) -> bool:
    return not math.isnan(val) and not math.isinf(val)
