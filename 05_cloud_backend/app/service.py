from __future__ import annotations

import logging
import math
import time
from typing import Any, Dict, List, Optional, Sequence, Tuple

from .config import Settings
from .db import Database

logger = logging.getLogger("pocket_seasons.service")

BIT_PM = 0x01
BIT_CO2 = 0x02
BIT_TRH = 0x04
BIT_DEMO = 0x08

SERIES_PRESETS: Dict[str, Tuple[int, int, str]] = {
    # range_key: (span_sec, bucket_sec, source_mode)
    "1h": (3600, 15, "raw"),
    "8h": (28800, 60, "rollup"),
    "24h": (86400, 180, "rollup"),
    "7d": (604800, 900, "rollup"),
    "30d": (2592000, 3600, "rollup"),
}


class BatchValidationError(ValueError):
    """Raised when the batch envelope itself is invalid (HTTP 400)."""


def _round_opt(val: Optional[float], digits: int = 2) -> Optional[float]:
    if val is None or (isinstance(val, float) and not math.isfinite(val)):
        return None
    return round(float(val), digits)


def _float_eq(a: Optional[float], b: Optional[float], tol: float = 1e-6) -> bool:
    if a is None and b is None:
        return True
    if a is None or b is None:
        return False
    return abs(float(a) - float(b)) <= tol


def _gb_co2_level(ppm: int) -> int:
    # 6-level air quality scale aligned with Pocket Seasons companion
    if ppm <= 600:
        return 1
    if ppm <= 1000:
        return 2
    if ppm <= 1500:
        return 3
    if ppm <= 2000:
        return 4
    if ppm <= 3000:
        return 5
    return 6


def _gb_pm25_level(ug: int) -> int:
    if ug <= 35:
        return 1
    if ug <= 75:
        return 2
    if ug <= 115:
        return 3
    if ug <= 150:
        return 4
    if ug <= 250:
        return 5
    return 6


def _gb_pm10_level(ug: int) -> int:
    if ug <= 50:
        return 1
    if ug <= 150:
        return 2
    if ug <= 250:
        return 3
    if ug <= 350:
        return 4
    if ug <= 420:
        return 5
    return 6


def _normalize_point(
    raw: Dict[str, Any],
    now_ts: int,
    settings: Settings,
) -> Tuple[Optional[Dict[str, Any]], Optional[str]]:
    """Validate and normalize a single batch point; returns (normalized, reject_reason)."""
    try:
        seq = int(raw["seq"])
        ts = int(raw["ts"])
        st = int(raw["st"])
        est = int(raw.get("est", 0))
    except (KeyError, TypeError, ValueError):
        return None, "invalid_fields"

    if seq < 0:
        return None, "invalid_seq"
    if st < 0 or st > 255:
        return None, "invalid_status"
    if st & BIT_DEMO:
        return None, "demo_sample"
    if (st & 0x07) == 0:
        return None, "invalid_status"
    if ts < settings.min_valid_ts:
        return None, "ts_too_old"
    if ts > now_ts + settings.future_skew_sec:
        return None, "future_ts"

    co2_ppm: Optional[int] = None
    temp_c: Optional[float] = None
    humi_rh: Optional[float] = None
    pm25: Optional[int] = None
    pm10: Optional[int] = None

    try:
        if st & BIT_CO2:
            co2_ppm = int(raw["co2"])
            if co2_ppm < 0 or co2_ppm > 40000:
                return None, "co2_out_of_range"
        if st & BIT_TRH:
            temp_x10 = int(raw["temp_x10"])
            humi_x10 = int(raw["humi_x10"])
            if temp_x10 < -400 or temp_x10 > 850 or humi_x10 < 0 or humi_x10 > 1000:
                return None, "trh_out_of_range"
            temp_c = round(temp_x10 / 10.0, 1)
            humi_rh = round(humi_x10 / 10.0, 1)
        if st & BIT_PM:
            pm25 = int(raw["pm25"])
            pm10 = int(raw["pm10"])
            if pm25 < 0 or pm25 > 5000 or pm10 < 0 or pm10 > 5000:
                return None, "pm_out_of_range"
    except (KeyError, TypeError, ValueError):
        return None, "invalid_fields"

    return (
        {
            "seq": seq,
            "ts": ts,
            "co2_ppm": co2_ppm,
            "temp_c": temp_c,
            "humi_rh": humi_rh,
            "pm25": pm25,
            "pm10": pm10,
            "status_mask": st & 0x0F,
            "ts_estimated": 1 if est else 0,
        },
        None,
    )


def ingest_batch(
    db: Database,
    settings: Settings,
    device_id: str,
    points: Sequence[Dict[str, Any]],
    now_ts: Optional[int] = None,
) -> Dict[str, Any]:
    """
    Validate and atomically persist a batch of environment samples.
    Per v1.3 P0-1:
    - acked_seqs contains ONLY newly inserted or exact-duplicate seqs.
    - same_ts_conflict and invalid points go into rejected (mutually exclusive with acked_seqs).
    - conflicts is a sub-count of rejected.
    - Raw rows and affected 1-minute rollup recalculations commit in the same synchronous=FULL transaction.
    """
    if not isinstance(points, Sequence) or isinstance(points, (str, bytes)):
        raise BatchValidationError("points must be a list")
    if len(points) > settings.max_batch_points:
        raise BatchValidationError(
            f"batch exceeds max_batch_points={settings.max_batch_points}"
        )

    seen_seqs: set[int] = set()
    for pt in points:
        if not isinstance(pt, dict) or "seq" not in pt:
            raise BatchValidationError("every point must be an object with integer seq")
        try:
            s = int(pt["seq"])
        except (TypeError, ValueError) as exc:
            raise BatchValidationError("seq must be an integer") from exc
        if s in seen_seqs:
            raise BatchValidationError(f"duplicate seq in batch: {s}")
        seen_seqs.add(s)

    server_ts = int(now_ts if now_ts is not None else time.time())
    inserted = 0
    duplicates = 0
    conflicts = 0
    acked_seqs: List[int] = []
    rejected: List[Dict[str, Any]] = []
    affected_buckets: set[Tuple[str, int]] = set()

    with db.write_lock:
        cur = db.write_conn.cursor()
        cur.execute("BEGIN IMMEDIATE;")
        try:
            for idx, raw_pt in enumerate(points):
                seq = int(raw_pt["seq"])
                norm, reason = _normalize_point(raw_pt, server_ts, settings)
                if reason is not None or norm is None:
                    rejected.append({"idx": idx, "seq": seq, "reason": reason or "invalid_fields"})
                    continue

                existing = cur.execute(
                    """
                    SELECT co2_ppm, temp_c, humi_rh, pm25, pm10, status_mask
                    FROM env_samples
                    WHERE device_id = ? AND ts = ?;
                    """,
                    (device_id, norm["ts"]),
                ).fetchone()

                if existing is None:
                    cur.execute(
                        """
                        INSERT INTO env_samples (
                            device_id, ts, co2_ppm, temp_c, humi_rh, pm25, pm10,
                            status_mask, ts_estimated, received_at
                        ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?);
                        """,
                        (
                            device_id,
                            norm["ts"],
                            norm["co2_ppm"],
                            norm["temp_c"],
                            norm["humi_rh"],
                            norm["pm25"],
                            norm["pm10"],
                            norm["status_mask"],
                            norm["ts_estimated"],
                            server_ts,
                        ),
                    )
                    inserted += 1
                    acked_seqs.append(seq)
                    bucket_ts = (norm["ts"] // 60) * 60
                    affected_buckets.add((device_id, bucket_ts))
                    cur.execute(
                        "INSERT OR IGNORE INTO rollup_dirty_buckets(device_id, bucket_ts) VALUES(?, ?);",
                        (device_id, bucket_ts),
                    )
                else:
                    same = (
                        existing["co2_ppm"] == norm["co2_ppm"]
                        and _float_eq(existing["temp_c"], norm["temp_c"])
                        and _float_eq(existing["humi_rh"], norm["humi_rh"])
                        and existing["pm25"] == norm["pm25"]
                        and existing["pm10"] == norm["pm10"]
                        and int(existing["status_mask"]) == norm["status_mask"]
                    )
                    if same:
                        duplicates += 1
                        acked_seqs.append(seq)
                    else:
                        conflicts += 1
                        rejected.append({"idx": idx, "seq": seq, "reason": "same_ts_conflict"})
                        logger.warning(
                            "same_ts_conflict device=%s ts=%s seq=%s",
                            device_id,
                            norm["ts"],
                            seq,
                        )

            if affected_buckets:
                db.recompute_rollup_buckets_in_tx(cur, affected_buckets)

            cur.execute("COMMIT;")
        except Exception:
            cur.execute("ROLLBACK;")
            raise

    return {
        "ok": True,
        "inserted": inserted,
        "duplicates": duplicates,
        "conflicts": conflicts,
        "acked_seqs": acked_seqs,
        "rejected": rejected,
        "server_ts": server_ts,
    }


def query_since(
    db: Database,
    settings: Settings,
    device_id: str,
    after_id: int = 0,
    limit: int = 2000,
    min_ts: Optional[int] = None,
    max_id: Optional[int] = None,
    now_ts: Optional[int] = None,
) -> Dict[str, Any]:
    """Cursor-based incremental sync by monotonic ingest id."""
    eff_limit = max(1, min(int(limit), settings.max_since_limit))
    server_ts = int(now_ts if now_ts is not None else time.time())

    conn = db.open_readonly()
    try:
        conn.execute("BEGIN;")
        meta_row = conn.execute(
            "SELECT value FROM dataset_meta WHERE key = 'dataset_version';"
        ).fetchone()
        dataset_version = str(meta_row["value"]) if meta_row else ""

        max_row = conn.execute(
            "SELECT COALESCE(MAX(id), 0) AS max_id FROM env_samples WHERE device_id = ?;",
            (device_id,),
        ).fetchone()
        snapshot_max_id = int(max_row["max_id"]) if max_row else 0

        clauses = ["device_id = ?", "id > ?"]
        params: List[Any] = [device_id, int(after_id)]
        if min_ts is not None:
            clauses.append("ts >= ?")
            params.append(int(min_ts))
        if max_id is not None:
            clauses.append("id <= ?")
            params.append(int(max_id))

        sql = (
            "SELECT id, ts, co2_ppm, temp_c, humi_rh, pm25, pm10, status_mask, ts_estimated "
            f"FROM env_samples WHERE {' AND '.join(clauses)} "
            "ORDER BY id ASC LIMIT ?;"
        )
        params.append(eff_limit + 1)
        rows = conn.execute(sql, params).fetchall()
        conn.execute("COMMIT;")
    finally:
        conn.close()

    has_more = len(rows) > eff_limit
    page_rows = rows[:eff_limit]

    points = [
        {
            "id": int(r["id"]),
            "ts": int(r["ts"]),
            "co2": r["co2_ppm"],
            "temp_c": r["temp_c"],
            "humi_rh": r["humi_rh"],
            "pm25": r["pm25"],
            "pm10": r["pm10"],
            "st": int(r["status_mask"]),
            "est": int(r["ts_estimated"]),
        }
        for r in page_rows
    ]
    next_id = points[-1]["id"] if points else int(after_id)

    return {
        "device_id": device_id,
        "dataset_version": dataset_version,
        "snapshot_max_id": snapshot_max_id,
        "points": points,
        "next_id": next_id,
        "has_more": has_more,
        "server_ts": server_ts,
    }


def query_latest(
    db: Database,
    device_id: str,
    now_ts: Optional[int] = None,
) -> Dict[str, Any]:
    server_ts = int(now_ts if now_ts is not None else time.time())
    conn = db.open_readonly()
    try:
        meta_row = conn.execute(
            "SELECT value FROM dataset_meta WHERE key = 'dataset_version';"
        ).fetchone()
        dataset_version = str(meta_row["value"]) if meta_row else ""

        row = conn.execute(
            """
            SELECT id, ts, co2_ppm, temp_c, humi_rh, pm25, pm10, status_mask, ts_estimated, received_at
            FROM env_samples
            WHERE device_id = ?
            ORDER BY ts DESC
            LIMIT 1;
            """,
            (device_id,),
        ).fetchone()
    finally:
        conn.close()

    if row is None:
        return {
            "device_id": device_id,
            "dataset_version": dataset_version,
            "point": None,
            "age_sec": None,
            "clock_anomaly": False,
            "server_ts": server_ts,
        }

    sample_ts = int(row["ts"])
    age_sec = server_ts - sample_ts
    return {
        "device_id": device_id,
        "dataset_version": dataset_version,
        "point": {
            "id": int(row["id"]),
            "ts": sample_ts,
            "co2": row["co2_ppm"],
            "temp_c": row["temp_c"],
            "humi_rh": row["humi_rh"],
            "pm25": row["pm25"],
            "pm10": row["pm10"],
            "st": int(row["status_mask"]),
            "est": int(row["ts_estimated"]),
            "received_at": int(row["received_at"]),
        },
        "age_sec": age_sec,
        "clock_anomaly": sample_ts > server_ts,
        "server_ts": server_ts,
    }


def _channel_stats(
    rows: Sequence[Any],
    field_name: str,
    expected_cnt: int,
    level_fn: Any = None,
) -> Dict[str, Any]:
    vals: List[Tuple[int, float]] = []
    for r in rows:
        v = r[field_name]
        if v is not None:
            vals.append((int(r["ts"]), float(v)))

    valid_cnt = len(vals)
    coverage_pct = round((valid_cnt / expected_cnt) * 100.0, 2) if expected_cnt > 0 else 0.0
    if valid_cnt == 0:
        out: Dict[str, Any] = {
            "avg": None,
            "min": None,
            "max": None,
            "peak_ts": None,
            "valid_cnt": 0,
            "expected_cnt": expected_cnt,
            "coverage_pct": 0.0,
        }
        if level_fn is not None:
            out["gb_distribution"] = {str(k): 0 for k in range(1, 7)}
        return out

    avg_val = sum(v for _, v in vals) / valid_cnt
    min_val = min(v for _, v in vals)
    peak_ts, max_val = max(vals, key=lambda item: (item[1], -item[0]))
    out = {
        "avg": round(avg_val, 4),
        "min": round(min_val, 2),
        "max": round(max_val, 2),
        "peak_ts": peak_ts,
        "valid_cnt": valid_cnt,
        "expected_cnt": expected_cnt,
        "coverage_pct": coverage_pct,
    }
    if level_fn is not None:
        dist = {str(k): 0 for k in range(1, 7)}
        for _, v in vals:
            dist[str(level_fn(int(round(v))))] += 1
        out["gb_distribution"] = dist
    return out


def query_summary(
    db: Database,
    settings: Settings,
    device_id: str,
    hours: int = 24,
    tz_name: str = "Asia/Shanghai",
    now_ts: Optional[int] = None,
    start_ts: Optional[int] = None,
    end_ts: Optional[int] = None,
) -> Dict[str, Any]:
    """
    Bounded raw-sample summary using left-closed right-open [start_ts, end_ts).
    Coverage denominator is computed from full expected 5s grid (including empty buckets).
    """
    server_ts = int(now_ts if now_ts is not None else time.time())
    if start_ts is not None and end_ts is not None:
        if end_ts <= start_ts:
            raise ValueError("end_ts must be greater than start_ts")
        if (end_ts - start_ts) > settings.summary_max_hours * 3600:
            raise ValueError(f"summary window exceeds {settings.summary_max_hours} hours")
        win_start = int(start_ts)
        win_end = int(end_ts)
    else:
        eff_hours = max(1, min(int(hours), settings.summary_max_hours))
        win_end = server_ts
        win_start = win_end - eff_hours * 3600

    expected_cnt = max(1, (win_end - win_start) // 5)

    conn = db.open_readonly()
    try:
        rows = conn.execute(
            """
            SELECT ts, co2_ppm, temp_c, humi_rh, pm25, pm10
            FROM env_samples
            WHERE device_id = ? AND ts >= ? AND ts < ?
            ORDER BY ts ASC;
            """,
            (device_id, win_start, win_end),
        ).fetchall()
    finally:
        conn.close()

    return {
        "device_id": device_id,
        "tz": tz_name,
        "window_start_ts": win_start,
        "window_end_ts": win_end,
        "expected_cnt": expected_cnt,
        "channels": {
            "co2": _channel_stats(rows, "co2_ppm", expected_cnt, _gb_co2_level),
            "temp_c": _channel_stats(rows, "temp_c", expected_cnt),
            "humi_rh": _channel_stats(rows, "humi_rh", expected_cnt),
            "pm25": _channel_stats(rows, "pm25", expected_cnt, _gb_pm25_level),
            "pm10": _channel_stats(rows, "pm10", expected_cnt, _gb_pm10_level),
        },
        "server_ts": server_ts,
    }


def query_series(
    db: Database,
    settings: Settings,
    device_id: str,
    range_key: str = "24h",
    tz_name: str = "Asia/Shanghai",
    now_ts: Optional[int] = None,
    start_ts: Optional[int] = None,
    end_ts: Optional[int] = None,
    bucket_sec: Optional[int] = None,
) -> Dict[str, Any]:
    """
    Downsampled series query for web charts.
    - Fixed 5 presets (1h/8h/24h/7d/30d) for v1 web UI.
    - Rollup buckets use valid-point-weighted averages (P1-1).
    - Missing buckets return null channels with valid_* = 0 (never zero-filled).
    """
    server_ts = int(now_ts if now_ts is not None else time.time())
    if range_key not in SERIES_PRESETS:
        raise ValueError(f"Unsupported range: {range_key}; allowed: {', '.join(SERIES_PRESETS)}")

    preset_span, preset_bucket, source_mode = SERIES_PRESETS[range_key]
    eff_bucket = int(bucket_sec if bucket_sec is not None else preset_bucket)
    if eff_bucket < 5 or (eff_bucket >= 60 and eff_bucket % 60 != 0 and source_mode == "rollup"):
        raise ValueError("Invalid bucket_sec")

    if start_ts is not None and end_ts is not None:
        if end_ts <= start_ts:
            raise ValueError("end_ts must be greater than start_ts")
        win_start = (int(start_ts) // eff_bucket) * eff_bucket
        win_end = int(end_ts)
    else:
        win_end = (server_ts // eff_bucket) * eff_bucket + eff_bucket
        win_start = win_end - preset_span

    total_buckets = (win_end - win_start + eff_bucket - 1) // eff_bucket
    if total_buckets > settings.max_series_points:
        raise ValueError(
            f"Requested bucket count {total_buckets} exceeds max_series_points={settings.max_series_points}"
        )

    use_rollup = (eff_bucket >= 60 and eff_bucket % 60 == 0 and source_mode == "rollup")
    bucket_map: Dict[int, Dict[str, Any]] = {}

    conn = db.open_readonly()
    try:
        if use_rollup:
            rows = conn.execute(
                """
                SELECT
                    (CAST(bucket_ts / ? AS INTEGER) * ?) AS b_ts,
                    SUM(co2_avg * co2_valid_cnt)  / NULLIF(SUM(co2_valid_cnt), 0) AS co2_avg,
                    SUM(temp_avg * trh_valid_cnt) / NULLIF(SUM(trh_valid_cnt), 0) AS temp_avg,
                    SUM(humi_avg * trh_valid_cnt) / NULLIF(SUM(trh_valid_cnt), 0) AS humi_avg,
                    SUM(pm25_avg * pm_valid_cnt)  / NULLIF(SUM(pm_valid_cnt), 0)  AS pm25_avg,
                    SUM(pm10_avg * pm_valid_cnt)  / NULLIF(SUM(pm_valid_cnt), 0)  AS pm10_avg,
                    SUM(co2_valid_cnt) AS valid_co2,
                    SUM(trh_valid_cnt) AS valid_trh,
                    SUM(pm_valid_cnt)  AS valid_pm
                FROM env_rollup_1m
                WHERE device_id = ? AND bucket_ts >= ? AND bucket_ts < ?
                GROUP BY b_ts
                ORDER BY b_ts ASC;
                """,
                (eff_bucket, eff_bucket, device_id, win_start, win_end),
            ).fetchall()
        else:
            rows = conn.execute(
                """
                SELECT
                    (CAST(ts / ? AS INTEGER) * ?) AS b_ts,
                    AVG(co2_ppm)   AS co2_avg,
                    AVG(temp_c)    AS temp_avg,
                    AVG(humi_rh)   AS humi_avg,
                    AVG(pm25)      AS pm25_avg,
                    AVG(pm10)      AS pm10_avg,
                    COUNT(co2_ppm) AS valid_co2,
                    COUNT(temp_c)  AS valid_trh,
                    COUNT(pm25)    AS valid_pm
                FROM env_samples
                WHERE device_id = ? AND ts >= ? AND ts < ?
                GROUP BY b_ts
                ORDER BY b_ts ASC;
                """,
                (eff_bucket, eff_bucket, device_id, win_start, win_end),
            ).fetchall()
    finally:
        conn.close()

    for r in rows:
        bucket_map[int(r["b_ts"])] = {
            "co2": _round_opt(r["co2_avg"], 4),
            "temp_c": _round_opt(r["temp_avg"], 2),
            "humi_rh": _round_opt(r["humi_avg"], 2),
            "pm25": _round_opt(r["pm25_avg"], 2),
            "pm10": _round_opt(r["pm10_avg"], 2),
            "valid_co2": int(r["valid_co2"] or 0),
            "valid_trh": int(r["valid_trh"] or 0),
            "valid_pm": int(r["valid_pm"] or 0),
        }

    points: List[Dict[str, Any]] = []
    cur_ts = win_start
    while cur_ts < win_end:
        bucket_stop = min(cur_ts + eff_bucket, win_end)
        # For an unfinished trailing bucket, compute expected_cnt from elapsed seconds up to server_ts
        effective_end = min(bucket_stop, server_ts)
        expected_cnt = max(0, (effective_end - cur_ts) // 5) if effective_end > cur_ts else 0
        if bucket_stop <= server_ts:
            expected_cnt = (bucket_stop - cur_ts) // 5

        hit = bucket_map.get(cur_ts)
        if hit is not None:
            points.append(
                {
                    "ts": cur_ts,
                    "co2": hit["co2"] if hit["valid_co2"] > 0 else None,
                    "temp_c": hit["temp_c"] if hit["valid_trh"] > 0 else None,
                    "humi_rh": hit["humi_rh"] if hit["valid_trh"] > 0 else None,
                    "pm25": hit["pm25"] if hit["valid_pm"] > 0 else None,
                    "pm10": hit["pm10"] if hit["valid_pm"] > 0 else None,
                    "valid_co2": hit["valid_co2"],
                    "valid_trh": hit["valid_trh"],
                    "valid_pm": hit["valid_pm"],
                    "expected_cnt": expected_cnt,
                }
            )
        else:
            points.append(
                {
                    "ts": cur_ts,
                    "co2": None,
                    "temp_c": None,
                    "humi_rh": None,
                    "pm25": None,
                    "pm10": None,
                    "valid_co2": 0,
                    "valid_trh": 0,
                    "valid_pm": 0,
                    "expected_cnt": expected_cnt,
                }
            )
        cur_ts += eff_bucket

    return {
        "device_id": device_id,
        "range": range_key,
        "tz": tz_name,
        "bucket_sec": eff_bucket,
        "window_start_ts": win_start,
        "window_end_ts": win_end,
        "points": points,
        "server_ts": server_ts,
    }
