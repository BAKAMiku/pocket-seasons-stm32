"""Online SQLite backup and restore utility for Pocket Seasons GCP backend (v1.3)."""
from __future__ import annotations

import argparse
from datetime import datetime, timezone
import gzip
from pathlib import Path
import shutil
import sqlite3
import tempfile
import uuid


def _new_dataset_version() -> str:
    day = datetime.now(timezone.utc).strftime("%Y%m%d")
    return f"ds-{day}-restore-{uuid.uuid4().hex[:8]}"


def verify_sqlite_integrity(db_path: Path) -> tuple[bool, int, str]:
    conn = sqlite3.connect(str(db_path))
    try:
        row = conn.execute("PRAGMA integrity_check;").fetchone()
        count = conn.execute("SELECT COUNT(*) FROM env_samples;").fetchone()[0]
        ver_row = conn.execute(
            "SELECT value FROM dataset_meta WHERE key = 'dataset_version';"
        ).fetchone()
        ver = str(ver_row[0]) if ver_row else ""
        return (row is not None and row[0] == "ok"), int(count), ver
    finally:
        conn.close()


def backup_database(db_path: Path, backup_dir: Path, keep_days: int = 7) -> Path:
    backup_dir.mkdir(parents=True, exist_ok=True)
    stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ")
    out_gz = backup_dir / f"env_history_{stamp}.db.gz"

    with tempfile.TemporaryDirectory() as tmpdir:
        tmp_db = Path(tmpdir) / "snapshot.db"
        src = sqlite3.connect(str(db_path), timeout=30.0)
        dst = sqlite3.connect(str(tmp_db))
        try:
            src.backup(dst)
        finally:
            dst.close()
            src.close()

        ok, row_count, version = verify_sqlite_integrity(tmp_db)
        if not ok:
            raise RuntimeError("SQLite integrity_check failed on backup snapshot")

        with tmp_db.open("rb") as f_in, gzip.open(out_gz, "wb", compresslevel=6) as f_out:
            shutil.copyfileobj(f_in, f_out)

    # Prune old local backups beyond keep_days
    backups = sorted(backup_dir.glob("env_history_*.db.gz"), reverse=True)
    for old_file in backups[keep_days:]:
        old_file.unlink(missing_ok=True)

    print(f"BACKUP_OK path={out_gz} rows={row_count} dataset_version={version}")
    return out_gz


def restore_database(backup_gz: Path, target_db: Path, new_version: str | None = None) -> str:
    """
    Restore a gzipped SQLite backup to target_db, run integrity_check,
    and rotate dataset_version so Windows clients detect rollback and reconcile (CR07/CR20).
    """
    target_db.parent.mkdir(parents=True, exist_ok=True)
    rotated = new_version or _new_dataset_version()

    with tempfile.TemporaryDirectory() as tmpdir:
        tmp_db = Path(tmpdir) / "restored.db"
        with gzip.open(backup_gz, "rb") as f_in, tmp_db.open("wb") as f_out:
            shutil.copyfileobj(f_in, f_out)

        ok, row_count, _ = verify_sqlite_integrity(tmp_db)
        if not ok:
            raise RuntimeError("SQLite integrity_check failed on restored archive")

        conn = sqlite3.connect(str(tmp_db))
        try:
            conn.execute("PRAGMA journal_mode=WAL;")
            conn.execute("PRAGMA synchronous=FULL;")
            conn.execute(
                "INSERT INTO dataset_meta(key, value) VALUES('dataset_version', ?) "
                "ON CONFLICT(key) DO UPDATE SET value = excluded.value;",
                (rotated,),
            )
            conn.commit()
        finally:
            conn.close()

        # Remove stale WAL/SHM sidecars at target before swapping
        for suffix in ("-wal", "-shm"):
            sidecar = Path(str(target_db) + suffix)
            sidecar.unlink(missing_ok=True)
        shutil.copy2(tmp_db, target_db)

    print(f"RESTORE_OK target={target_db} rows={row_count} new_dataset_version={rotated}")
    return rotated


def main() -> None:
    parser = argparse.ArgumentParser(description="Pocket Seasons SQLite online backup/restore")
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_bak = sub.add_parser("backup", help="Run online sqlite3.backup() and gzip archive")
    p_bak.add_argument("--db", type=Path, required=True)
    p_bak.add_argument("--out-dir", type=Path, required=True)
    p_bak.add_argument("--keep", type=int, default=7)

    p_res = sub.add_parser("restore", help="Restore backup and rotate dataset_version")
    p_res.add_argument("--archive", type=Path, required=True)
    p_res.add_argument("--target-db", type=Path, required=True)
    p_res.add_argument("--version", type=str, default=None)

    args = parser.parse_args()
    if args.cmd == "backup":
        backup_database(args.db, args.out_dir, keep_days=args.keep)
    elif args.cmd == "restore":
        restore_database(args.archive, args.target_db, new_version=args.version)


if __name__ == "__main__":
    main()
