from __future__ import annotations

from dataclasses import dataclass, field
import json
import os
from pathlib import Path
from typing import Dict, Set


def _parse_ingest_tokens() -> Dict[str, str]:
    raw_json = os.getenv("INGEST_TOKENS_JSON", "").strip()
    if raw_json:
        parsed = json.loads(raw_json)
        if not isinstance(parsed, dict):
            raise ValueError("INGEST_TOKENS_JSON must be a JSON object mapping token -> device_id")
        return {str(k): str(v) for k, v in parsed.items() if str(k) and str(v)}

    single_token = os.getenv("INGEST_TOKEN", "").strip()
    default_dev = os.getenv("DEFAULT_DEVICE_ID", "pocket-seasons-01").strip()
    if single_token:
        return {single_token: default_dev}
    return {}


def _parse_read_tokens() -> Set[str]:
    tokens: Set[str] = set()
    multi = os.getenv("READ_TOKENS", "").strip()
    if multi:
        for item in multi.split(","):
            item = item.strip()
            if item:
                tokens.add(item)
    single = os.getenv("READ_TOKEN", "").strip()
    if single:
        tokens.add(single)
    return tokens


@dataclass
class Settings:
    db_path: Path = Path("data/env_history.db")
    ingest_tokens: Dict[str, str] = field(default_factory=dict)
    read_tokens: Set[str] = field(default_factory=set)
    max_batch_points: int = 60          # Device sends <=30, server accepts <=60
    max_body_bytes: int = 32768         # Sized for <=60 points JSON with margin
    max_since_limit: int = 2000
    max_series_points: int = 1000
    future_skew_sec: int = 300          # Reject samples > server_now + 5 min
    min_valid_ts: int = 1700000000      # 2023-11-14 UTC lower sanity bound
    sqlite_synchronous: str = "FULL"    # P0-2 default: WAL + synchronous=FULL
    read_busy_timeout_ms: int = 5000
    read_concurrency_limit: int = 4     # Protect single Uvicorn worker write path
    read_timeout_sec: float = 5.0
    summary_max_hours: int = 720        # 30 days bounded raw summary window

    @classmethod
    def from_env(cls) -> "Settings":
        return cls(
            db_path=Path(os.getenv("DB_PATH", "data/env_history.db")),
            ingest_tokens=_parse_ingest_tokens(),
            read_tokens=_parse_read_tokens(),
            max_batch_points=int(os.getenv("MAX_BATCH_POINTS", "60")),
            max_body_bytes=int(os.getenv("MAX_BODY_BYTES", "32768")),
            max_since_limit=int(os.getenv("MAX_SINCE_LIMIT", "2000")),
            max_series_points=int(os.getenv("MAX_SERIES_POINTS", "1000")),
            future_skew_sec=int(os.getenv("FUTURE_SKEW_SEC", "300")),
            min_valid_ts=int(os.getenv("MIN_VALID_TS", "1700000000")),
            sqlite_synchronous=os.getenv("SQLITE_SYNCHRONOUS", "FULL").strip().upper(),
            read_busy_timeout_ms=int(os.getenv("READ_BUSY_TIMEOUT_MS", "5000")),
            read_concurrency_limit=int(os.getenv("READ_CONCURRENCY_LIMIT", "4")),
            read_timeout_sec=float(os.getenv("READ_TIMEOUT_SEC", "5.0")),
            summary_max_hours=int(os.getenv("SUMMARY_MAX_HOURS", "720")),
        )
