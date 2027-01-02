from __future__ import annotations

from datetime import datetime, timezone
import logging
from pathlib import Path
import sqlite3
import threading
from typing import Iterable, Tuple
import uuid

logger = logging.getLogger("pocket_seasons.db")

SYNC_LEVEL_NAMES = {
    0: "OFF",
    1: "NORMAL",
    2: "FULL",
    3: "EXTRA",
}

SCHEMA_SQL = """
CREATE TABLE IF NOT EXISTS dataset_meta (
    key   TEXT PRIMARY KEY,
    value TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS env_samples (
    id           INTEGER PRIMARY KEY AUTOINCREMENT,
    device_id    TEXT    NOT NULL,
    ts           INTEGER NOT NULL,
    co2_ppm      INTEGER NULL,
    temp_c       REAL    NULL,
    humi_rh      REAL    NULL,
    pm25         INTEGER NULL,
    pm10         INTEGER NULL,
    status_mask  INTEGER NOT NULL,
    ts_estimated INTEGER NOT NULL DEFAULT 0,
    received_at  INTEGER NOT NULL,
    UNIQUE (device_id, ts)
);

CREATE INDEX IF NOT EXISTS idx_env_samples_dev_id ON env_samples(device_id, id);

CREATE TABLE IF NOT EXISTS env_rollup_1m (
    device_id       TEXT    NOT NULL,
    bucket_ts       INTEGER NOT NULL,
    co2_avg         REAL    NULL,
    co2_max         INTEGER NULL,
    temp_avg        REAL    NULL,
    humi_avg        REAL    NULL,
    pm25_avg        REAL    NULL,
    pm25_max        INTEGER NULL,
    pm10_avg        REAL    NULL,
    co2_valid_cnt   INTEGER NOT NULL DEFAULT 0,
    trh_valid_cnt   INTEGER NOT NULL DEFAULT 0,
    pm_valid_cnt    INTEGER NOT NULL DEFAULT 0,
    expected_cnt    INTEGER NOT NULL DEFAULT 12,
    PRIMARY KEY (device_id, bucket_ts)
);

CREATE TABLE IF NOT EXISTS rollup_dirty_buckets (
    device_id  TEXT    NOT NULL,
    bucket_ts  INTEGER NOT NULL,
    PRIMARY KEY (device_id, bucket_ts)
);
"""


def generate_dataset_version() -> str:
    day = datetime.now(timezone.utc).strftime("%Y%m%d")
    return f"ds-{day}-{uuid.uuid4().hex[:8]}"


class Database:
    """SQLite WAL database with serialized synchronous=FULL writer and isolated read-only connections."""

    def __init__(
        self,
        db_path: Path,
        synchronous: str = "FULL",
        busy_timeout_ms: int = 5000,
    ) -> None:
        self.db_path = Path(db_path)
        self.db_path.parent.mkdir(parents=True, exist_ok=True)
        self._synchronous_requested = synchronous.upper()
        if self._synchronous_requested not in ("NORMAL", "FULL", "EXTRA"):
            raise ValueError(f"Unsupported sqlite synchronous mode: {synchronous}")
        self._busy_timeout_ms = busy_timeout_ms
        self._write_lock = threading.Lock()

        self._write_conn = sqlite3.connect(
            str(self.db_path),
            timeout=busy_timeout_ms / 1000.0,
            isolation_level=None,  # Explicit BEGIN IMMEDIATE / COMMIT / ROLLBACK
            check_same_thread=False,
        )
        self._write_conn.row_factory = sqlite3.Row
        self.effective_journal_mode: str = ""
        self.effective_synchronous: str = ""
        self._init_schema()
        self.drain_dirty_rollups()

    def _init_schema(self) -> None:
        with self._write_lock:
            cur = self._write_conn.cursor()
            cur.execute("PRAGMA journal_mode=WAL;")
            self.effective_journal_mode = str(cur.fetchone()[0]).upper()

            cur.execute(f"PRAGMA synchronous={self._synchronous_requested};")
            cur.execute("PRAGMA synchronous;")
            sync_code = int(cur.fetchone()[0])
            self.effective_synchronous = SYNC_LEVEL_NAMES.get(sync_code, str(sync_code))

            cur.execute(f"PRAGMA busy_timeout={int(self._busy_timeout_ms)};")
            cur.execute("PRAGMA foreign_keys=ON;")

            logger.info(
                "SQLite write connection initialized: path=%s journal_mode=%s synchronous=%s",
                self.db_path,
                self.effective_journal_mode,
                self.effective_synchronous,
            )

            cur.executescript(SCHEMA_SQL)
            cur.execute("BEGIN IMMEDIATE;")
            try:
                cur.execute("SELECT value FROM dataset_meta WHERE key = 'dataset_version';")
                row = cur.fetchone()
                if row is None:
                    version = generate_dataset_version()
                    cur.execute(
                        "INSERT INTO dataset_meta(key, value) VALUES('dataset_version', ?);",
                        (version,),
                    )
                cur.execute("COMMIT;")
            except Exception:
                cur.execute("ROLLBACK;")
                raise

    @property
    def write_lock(self) -> threading.Lock:
        return self._write_lock

    @property
    def write_conn(self) -> sqlite3.Connection:
        return self._write_conn

    def open_readonly(self) -> sqlite3.Connection:
        uri = f"{self.db_path.resolve().as_uri()}?mode=ro"
        conn = sqlite3.connect(
            uri,
            uri=True,
            timeout=self._busy_timeout_ms / 1000.0,
            isolation_level=None,
            check_same_thread=False,
        )
        conn.row_factory = sqlite3.Row
        conn.execute(f"PRAGMA busy_timeout={int(self._busy_timeout_ms)};")
        conn.execute("PRAGMA query_only=ON;")
        return conn

    def get_dataset_version(self) -> str:
        conn = self.open_readonly()
        try:
            row = conn.execute(
                "SELECT value FROM dataset_meta WHERE key = 'dataset_version';"
            ).fetchone()
            return str(row["value"]) if row else ""
        finally:
            conn.close()

    def rotate_dataset_version(self, new_version: str | None = None) -> str:
        version = new_version or generate_dataset_version()
        with self._write_lock:
            cur = self._write_conn.cursor()
            cur.execute("BEGIN IMMEDIATE;")
            try:
                cur.execute(
                    "INSERT INTO dataset_meta(key, value) VALUES('dataset_version', ?) "
                    "ON CONFLICT(key) DO UPDATE SET value = excluded.value;",
                    (version,),
                )
                cur.execute("COMMIT;")
                return version
            except Exception:
                cur.execute("ROLLBACK;")
                raise

    def recompute_rollup_buckets_in_tx(
        self,
        cur: sqlite3.Cursor,
        buckets: Iterable[Tuple[str, int]],
    ) -> None:
        """Recalculate affected 1-minute rollup rows from raw env_samples within an open transaction."""
        unique_buckets = sorted(set(buckets))
        if not unique_buckets:
            return

        for device_id, bucket_ts in unique_buckets:
            bucket_end = bucket_ts + 60
            row = cur.execute(
                """
                SELECT
                    AVG(co2_ppm) AS co2_avg,
                    MAX(co2_ppm) AS co2_max,
                    AVG(temp_c)  AS temp_avg,
                    AVG(humi_rh) AS humi_avg,
                    AVG(pm25)    AS pm25_avg,
                    MAX(pm25)    AS pm25_max,
                    AVG(pm10)    AS pm10_avg,
                    COUNT(co2_ppm) AS co2_valid_cnt,
                    COUNT(temp_c)  AS trh_valid_cnt,
                    COUNT(pm25)    AS pm_valid_cnt,
                    COUNT(*)       AS total_rows
                FROM env_samples
                WHERE device_id = ? AND ts >= ? AND ts < ?;
                """,
                (device_id, bucket_ts, bucket_end),
            ).fetchone()

            if row is None or int(row["total_rows"]) == 0:
                cur.execute(
                    "DELETE FROM env_rollup_1m WHERE device_id = ? AND bucket_ts = ?;",
                    (device_id, bucket_ts),
                )
            else:
                cur.execute(
                    """
                    INSERT INTO env_rollup_1m (
                        device_id, bucket_ts,
                        co2_avg, co2_max, temp_avg, humi_avg, pm25_avg, pm25_max, pm10_avg,
                        co2_valid_cnt, trh_valid_cnt, pm_valid_cnt, expected_cnt
                    ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 12)
                    ON CONFLICT(device_id, bucket_ts) DO UPDATE SET
                        co2_avg       = excluded.co2_avg,
                        co2_max       = excluded.co2_max,
                        temp_avg      = excluded.temp_avg,
                        humi_avg      = excluded.humi_avg,
                        pm25_avg      = excluded.pm25_avg,
                        pm25_max      = excluded.pm25_max,
                        pm10_avg      = excluded.pm10_avg,
                        co2_valid_cnt = excluded.co2_valid_cnt,
                        trh_valid_cnt = excluded.trh_valid_cnt,
                        pm_valid_cnt  = excluded.pm_valid_cnt,
                        expected_cnt  = excluded.expected_cnt;
                    """,
                    (
                        device_id,
                        bucket_ts,
                        row["co2_avg"],
                        row["co2_max"],
                        row["temp_avg"],
                        row["humi_avg"],
                        row["pm25_avg"],
                        row["pm25_max"],
                        row["pm10_avg"],
                        int(row["co2_valid_cnt"]),
                        int(row["trh_valid_cnt"]),
                        int(row["pm_valid_cnt"]),
                    ),
                )
            cur.execute(
                "DELETE FROM rollup_dirty_buckets WHERE device_id = ? AND bucket_ts = ?;",
                (device_id, bucket_ts),
            )

    def drain_dirty_rollups(self) -> int:
        """Process any persisted dirty rollup markers left over from an interrupted run."""
        with self._write_lock:
            cur = self._write_conn.cursor()
            rows = cur.execute(
                "SELECT device_id, bucket_ts FROM rollup_dirty_buckets;"
            ).fetchall()
            if not rows:
                return 0
            buckets = [(str(r["device_id"]), int(r["bucket_ts"])) for r in rows]
            cur.execute("BEGIN IMMEDIATE;")
            try:
                self.recompute_rollup_buckets_in_tx(cur, buckets)
                cur.execute("COMMIT;")
                return len(buckets)
            except Exception:
                cur.execute("ROLLBACK;")
                raise

    def close(self) -> None:
        with self._write_lock:
            self._write_conn.close()
