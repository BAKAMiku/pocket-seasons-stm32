from __future__ import annotations

import json
from pathlib import Path
import sys
import tempfile
import unittest

from fastapi.testclient import TestClient

BACKEND_ROOT = Path(__file__).resolve().parents[1]
if str(BACKEND_ROOT) not in sys.path:
    sys.path.insert(0, str(BACKEND_ROOT))

from app.config import Settings  # noqa: E402
from app.main import create_app  # noqa: E402
from scripts.backup_sqlite import backup_database, restore_database  # noqa: E402

CONTRACTS_DIR = BACKEND_ROOT / "contracts"


def evaluate_c3_prefix_dequeue(batch_seqs: list[int], resp: dict) -> int | None:
    """
    Reference implementation of the ESP32-C3 continuous-prefix dequeue rule (v1.3 P0-1).
    Returns the highest seq that may be popped, or None if response is malformed / 0 items popped.
    """
    if not resp.get("ok"):
        return None
    batch_set = set(batch_seqs)
    acked = resp.get("acked_seqs", [])
    rejected = resp.get("rejected", [])
    if not isinstance(acked, list) or not isinstance(rejected, list):
        return None

    acked_set: set[int] = set()
    for s in acked:
        if not isinstance(s, int) or s not in batch_set or s in acked_set:
            return None
        acked_set.add(s)

    rejected_set: set[int] = set()
    for item in rejected:
        if not isinstance(item, dict):
            return None
        idx = item.get("idx")
        seq = item.get("seq")
        if not isinstance(idx, int) or not isinstance(seq, int):
            return None
        if idx < 0 or idx >= len(batch_seqs) or batch_seqs[idx] != seq:
            return None
        if seq in rejected_set or seq in acked_set:
            return None  # Overlap between acked and rejected -> discard whole response
        rejected_set.add(seq)

    terminal = acked_set | rejected_set
    last_dequeued: int | None = None
    for seq in batch_seqs:
        if seq in terminal:
            last_dequeued = seq
        else:
            break
    return last_dequeued


class TestCloudBackend(unittest.TestCase):
    def setUp(self) -> None:
        self._tmpdir = tempfile.TemporaryDirectory()
        self.tmp_path = Path(self._tmpdir.name)
        self.now_ts = 1767330060
        self.ingest_token = "test-ingest-secret-token"
        self.read_token = "test-read-secret-token"
        self.device_id = "pocket-seasons-01"
        self.settings = Settings(
            db_path=self.tmp_path / "env_history.db",
            ingest_tokens={self.ingest_token: self.device_id},
            read_tokens={self.read_token},
            sqlite_synchronous="FULL",
        )
        self.app = create_app(self.settings, clock_fn=lambda: self.now_ts)
        self.client = TestClient(self.app)
        self.client.__enter__()

    def tearDown(self) -> None:
        self.client.__exit__(None, None, None)
        self._tmpdir.cleanup()

    def _ingest_headers(self, token: str | None = None) -> dict[str, str]:
        return {"Authorization": f"Bearer {token or self.ingest_token}"}

    def _read_headers(self, token: str | None = None) -> dict[str, str]:
        return {"Authorization": f"Bearer {token or self.read_token}"}

    def test_schema_pragma_and_no_redundant_index(self) -> None:
        r = self.client.get("/healthz")
        self.assertEqual(r.status_code, 200)
        body = r.json()
        self.assertTrue(body["ok"])
        self.assertEqual(body["journal_mode"], "WAL")
        self.assertEqual(body["synchronous"], "FULL")
        self.assertTrue(body["dataset_version"].startswith("ds-"))

        conn = self.app.state.db.open_readonly()
        try:
            indexes = conn.execute("PRAGMA index_list(env_samples);").fetchall()
            idx_names = [str(row["name"]) for row in indexes]
            self.assertIn("idx_env_samples_dev_id", idx_names)
            self.assertNotIn("idx_env_samples_dev_ts", idx_names)
            self.assertTrue(any(name.startswith("sqlite_autoindex_env_samples_") for name in idx_names))
        finally:
            conn.close()

    def test_batch_contract_vectors_cr05_cr13(self) -> None:
        vectors = json.loads((CONTRACTS_DIR / "batch_test_vectors.json").read_text(encoding="utf-8"))
        self.now_ts = int(vectors["server_now_ts"])

        # Seed existing samples via direct batch ingest
        seed_pts = []
        for i, s in enumerate(vectors["seed_existing_samples"], start=1):
            seed_pts.append(
                {
                    "seq": i,
                    "ts": s["ts"],
                    "co2": s["co2_ppm"],
                    "temp_x10": int(round(s["temp_c"] * 10)),
                    "humi_x10": int(round(s["humi_rh"] * 10)),
                    "pm25": s["pm25"],
                    "pm10": s["pm10"],
                    "st": s["status_mask"],
                    "est": s["ts_estimated"],
                }
            )
        r_seed = self.client.post(
            "/api/v1/env/batch",
            headers=self._ingest_headers(),
            json={"device_id": self.device_id, "points": seed_pts},
        )
        self.assertEqual(r_seed.status_code, 200)
        self.assertEqual(r_seed.json()["inserted"], 2)

        # Case BV01: live server verification
        bv01 = vectors["cases"][0]
        r = self.client.post(
            "/api/v1/env/batch",
            headers=self._ingest_headers(),
            json=bv01["request"],
        )
        self.assertEqual(r.status_code, 200)
        actual = r.json()
        exp = bv01["expected_response"]
        for key in ("ok", "inserted", "duplicates", "conflicts", "acked_seqs", "rejected"):
            self.assertEqual(actual[key], exp[key], f"Mismatch on field {key}")

        batch_seqs = [p["seq"] for p in bv01["request"]["points"]]
        self.assertEqual(
            evaluate_c3_prefix_dequeue(batch_seqs, actual),
            bv01["expected_c3_dequeue_up_to_seq"],
        )

        # Confirm conflict did NOT overwrite original ts=1767330005 (co2=610)
        # and PM-only point (seq 108, ts=1767330025) stored NULL for CO2/TRH
        r_since = self.client.get(
            f"/api/v1/env/since?device_id={self.device_id}&after_id=0",
            headers=self._read_headers(),
        )
        pts_by_ts = {p["ts"]: p for p in r_since.json()["points"]}
        self.assertEqual(pts_by_ts[1767330005]["co2"], 610)
        pm_only = pts_by_ts[1767330025]
        self.assertIsNone(pm_only["co2"])
        self.assertIsNone(pm_only["temp_c"])
        self.assertIsNone(pm_only["humi_rh"])
        self.assertEqual(pm_only["pm25"], 14)
        self.assertEqual(pm_only["pm10"], 22)
        self.assertEqual(pm_only["est"], 1)

        # Case BV02 & BV03: client prefix evaluator safety rules
        bv02 = vectors["cases"][1]
        self.assertEqual(
            evaluate_c3_prefix_dequeue(bv02["batch_seqs"], bv02["simulated_response"]),
            bv02["expected_c3_dequeue_up_to_seq"],
        )
        bv03 = vectors["cases"][2]
        self.assertIsNone(
            evaluate_c3_prefix_dequeue(bv03["batch_seqs"], bv03["simulated_response"])
        )

    def test_auth_isolation_and_limits(self) -> None:
        # Missing auth
        self.assertEqual(self.client.post("/api/v1/env/batch", json={}).status_code, 401)
        self.assertEqual(
            self.client.get(f"/api/v1/env/since?device_id={self.device_id}").status_code, 401
        )
        # Wrong token type cross-use
        self.assertEqual(
            self.client.post(
                "/api/v1/env/batch",
                headers=self._read_headers(),
                json={"device_id": self.device_id, "points": []},
            ).status_code,
            401,
        )
        self.assertEqual(
            self.client.get(
                f"/api/v1/env/since?device_id={self.device_id}",
                headers=self._ingest_headers(),
            ).status_code,
            401,
        )
        # Device ID mismatch -> 403
        self.assertEqual(
            self.client.post(
                "/api/v1/env/batch",
                headers=self._ingest_headers(),
                json={"device_id": "other-device", "points": []},
            ).status_code,
            403,
        )
        # Payload > 32 KB -> 413
        huge = "x" * (self.settings.max_body_bytes + 100)
        self.assertEqual(
            self.client.post(
                "/api/v1/env/batch",
                headers=self._ingest_headers(),
                content=huge,
            ).status_code,
            413,
        )
        # Duplicate seq in batch -> 400
        dup_seq_batch = {
            "device_id": self.device_id,
            "points": [
                {"seq": 1, "ts": 1767330000, "co2": 500, "temp_x10": 230, "humi_x10": 450, "pm25": 10, "pm10": 15, "st": 7},
                {"seq": 1, "ts": 1767330005, "co2": 500, "temp_x10": 230, "humi_x10": 450, "pm25": 10, "pm10": 15, "st": 7},
            ],
        }
        self.assertEqual(
            self.client.post(
                "/api/v1/env/batch",
                headers=self._ingest_headers(),
                json=dup_seq_batch,
            ).status_code,
            400,
        )

    def test_stats_baseline_weighted_rollup_and_late_backfill_cr16(self) -> None:
        vec = json.loads((CONTRACTS_DIR / "stats_baseline_vectors.json").read_text(encoding="utf-8"))
        w_start = int(vec["window_start_ts"])
        w_end = int(vec["window_end_ts"])
        self.now_ts = w_end + 60  # Window completely finished

        initial_pts = [
            {**pt, "seq": i} for i, pt in enumerate(vec["initial_samples"], start=1)
        ]
        r1 = self.client.post(
            "/api/v1/env/batch",
            headers=self._ingest_headers(),
            json={"device_id": self.device_id, "points": initial_pts},
        )
        self.assertEqual(r1.status_code, 200)
        self.assertEqual(r1.json()["inserted"], 13)

        # 1) Raw summary over exact [w_start, w_end)
        r_sum = self.client.get(
            f"/api/v1/env/summary?device_id={self.device_id}&start_ts={w_start}&end_ts={w_end}",
            headers=self._read_headers(),
        )
        self.assertEqual(r_sum.status_code, 200)
        co2_stats = r_sum.json()["channels"]["co2"]
        exp_init = vec["expected_initial"]
        self.assertAlmostEqual(co2_stats["avg"], exp_init["co2_weighted_avg"], places=3)
        self.assertEqual(co2_stats["max"], exp_init["co2_max"])
        self.assertEqual(co2_stats["min"], exp_init["co2_min"])
        self.assertEqual(co2_stats["valid_cnt"], exp_init["co2_valid_cnt"])
        self.assertEqual(co2_stats["coverage_pct"], exp_init["co2_coverage_pct"])

        # 2) Rollup weighted average across a 180s bucket must equal 646.1538 (NOT naive 900.0)
        r_ser180 = self.client.get(
            f"/api/v1/env/series?device_id={self.device_id}&range=24h&start_ts={w_start}&end_ts={w_end}&bucket_sec=180",
            headers=self._read_headers(),
        )
        self.assertEqual(r_ser180.status_code, 200)
        pts180 = r_ser180.json()["points"]
        self.assertEqual(len(pts180), 1)
        self.assertAlmostEqual(pts180[0]["co2"], exp_init["co2_weighted_avg"], places=3)
        self.assertEqual(pts180[0]["valid_co2"], 13)
        self.assertEqual(pts180[0]["expected_cnt"], 36)

        # 3) 60s bucket series must return NULL for the missing 3rd minute
        r_ser60 = self.client.get(
            f"/api/v1/env/series?device_id={self.device_id}&range=8h&start_ts={w_start}&end_ts={w_end}&bucket_sec=60",
            headers=self._read_headers(),
        )
        self.assertEqual(r_ser60.status_code, 200)
        pts60 = r_ser60.json()["points"]
        self.assertEqual(len(pts60), 3)
        self.assertEqual(pts60[2]["ts"], exp_init["third_minute_bucket_ts"])
        self.assertIsNone(pts60[2]["co2"])
        self.assertEqual(pts60[2]["valid_co2"], 0)

        # 4) Late backfill (st=6 -> CO2/TRH valid, PM invalid) recalculates rollup accurately
        late_pts = [{**pt, "seq": 100 + i} for i, pt in enumerate(vec["late_backfill_samples"], start=1)]
        r2 = self.client.post(
            "/api/v1/env/batch",
            headers=self._ingest_headers(),
            json={"device_id": self.device_id, "points": late_pts},
        )
        self.assertEqual(r2.status_code, 200)
        self.assertEqual(r2.json()["inserted"], 1)

        # Re-submitting exact same late backfill must be idempotent (duplicate, no double-counting)
        r2_dup = self.client.post(
            "/api/v1/env/batch",
            headers=self._ingest_headers(),
            json={"device_id": self.device_id, "points": late_pts},
        )
        self.assertEqual(r2_dup.status_code, 200)
        self.assertEqual(r2_dup.json()["duplicates"], 1)

        exp_after = vec["expected_after_late_backfill"]
        r_ser180_after = self.client.get(
            f"/api/v1/env/series?device_id={self.device_id}&range=24h&start_ts={w_start}&end_ts={w_end}&bucket_sec=180",
            headers=self._read_headers(),
        )
        pt_after = r_ser180_after.json()["points"][0]
        self.assertAlmostEqual(pt_after["co2"], exp_after["co2_weighted_avg"], places=3)
        self.assertEqual(pt_after["valid_co2"], exp_after["co2_valid_cnt"])
        self.assertEqual(pt_after["valid_pm"], exp_after["pm25_valid_cnt"])

        r_sum_after = self.client.get(
            f"/api/v1/env/summary?device_id={self.device_id}&start_ts={w_start}&end_ts={w_end}",
            headers=self._read_headers(),
        )
        ch = r_sum_after.json()["channels"]
        self.assertEqual(ch["co2"]["coverage_pct"], exp_after["co2_coverage_pct"])
        self.assertEqual(ch["pm25"]["coverage_pct"], exp_after["pm25_coverage_pct"])

    def test_since_dual_boundary_late_data_and_empty_page_cr06_cr18(self) -> None:
        # Empty DB returns next_id=0, snapshot_max_id=0, has_more=False
        r_empty = self.client.get(
            f"/api/v1/env/since?device_id={self.device_id}&after_id=0&min_ts=1767330060",
            headers=self._read_headers(),
        )
        self.assertEqual(r_empty.status_code, 200)
        self.assertEqual(r_empty.json()["points"], [])
        self.assertEqual(r_empty.json()["next_id"], 0)
        self.assertEqual(r_empty.json()["snapshot_max_id"], 0)
        self.assertFalse(r_empty.json()["has_more"])

        # Insert ts=60, ts=65
        self.now_ts = 1767330100
        self.client.post(
            "/api/v1/env/batch",
            headers=self._ingest_headers(),
            json={
                "device_id": self.device_id,
                "points": [
                    {"seq": 1, "ts": 1767330060, "co2": 600, "temp_x10": 230, "humi_x10": 450, "pm25": 10, "pm10": 15, "st": 7, "est": 0},
                    {"seq": 2, "ts": 1767330065, "co2": 610, "temp_x10": 230, "humi_x10": 450, "pm25": 10, "pm10": 15, "st": 7, "est": 0},
                ],
            },
        )
        # First sync locked by min_ts=1767330060
        r_first = self.client.get(
            f"/api/v1/env/since?device_id={self.device_id}&after_id=0&min_ts=1767330060&limit=1",
            headers=self._read_headers(),
        ).json()
        self.assertTrue(r_first["has_more"])
        snap_max = r_first["snapshot_max_id"]
        self.assertEqual(snap_max, 2)

        r_second = self.client.get(
            f"/api/v1/env/since?device_id={self.device_id}&after_id={r_first['next_id']}&min_ts=1767330060&max_id={snap_max}",
            headers=self._read_headers(),
        ).json()
        self.assertFalse(r_second["has_more"])
        cursor_id = r_second["next_id"]

        # Late backfill arrives with older ts=1767330058 (< min_ts!) and est=1
        self.client.post(
            "/api/v1/env/batch",
            headers=self._ingest_headers(),
            json={
                "device_id": self.device_id,
                "points": [
                    {"seq": 3, "ts": 1767330058, "co2": 590, "temp_x10": 229, "humi_x10": 449, "pm25": 9, "pm10": 14, "st": 7, "est": 1},
                ],
            },
        )
        # Subsequent poll drops min_ts filter -> MUST retrieve the late ts=58 point!
        r_inc = self.client.get(
            f"/api/v1/env/since?device_id={self.device_id}&after_id={cursor_id}",
            headers=self._read_headers(),
        ).json()
        self.assertEqual(len(r_inc["points"]), 1)
        self.assertEqual(r_inc["points"][0]["ts"], 1767330058)
        self.assertEqual(r_inc["points"][0]["est"], 1)

    def test_latest_and_future_clock_anomaly(self) -> None:
        self.now_ts = 1767330060
        # ts is +60s ahead of server_now (within +300s ingest skew, but > server_now)
        self.client.post(
            "/api/v1/env/batch",
            headers=self._ingest_headers(),
            json={
                "device_id": self.device_id,
                "points": [
                    {"seq": 1, "ts": 1767330120, "co2": 600, "temp_x10": 230, "humi_x10": 450, "pm25": 10, "pm10": 15, "st": 7},
                ],
            },
        )
        r = self.client.get(
            f"/api/v1/env/latest?device_id={self.device_id}",
            headers=self._read_headers(),
        )
        self.assertEqual(r.status_code, 200)
        body = r.json()
        self.assertTrue(body["clock_anomaly"])
        self.assertEqual(body["age_sec"], -60)

    def test_backup_and_restore_rotates_dataset_version_cr07(self) -> None:
        self.client.post(
            "/api/v1/env/batch",
            headers=self._ingest_headers(),
            json={
                "device_id": self.device_id,
                "points": [
                    {"seq": 1, "ts": 1767330000, "co2": 600, "temp_x10": 230, "humi_x10": 450, "pm25": 10, "pm10": 15, "st": 7},
                ],
            },
        )
        orig_ver = self.app.state.db.get_dataset_version()
        bak_dir = self.tmp_path / "backups"
        archive = backup_database(self.settings.db_path, bak_dir, keep_days=7)
        self.assertTrue(archive.exists())

        restored_db = self.tmp_path / "restored.db"
        new_ver = restore_database(archive, restored_db)
        self.assertNotEqual(orig_ver, new_ver)

        # Open restored DB via a fresh app and verify version change & data intact
        restored_settings = Settings(
            db_path=restored_db,
            ingest_tokens={self.ingest_token: self.device_id},
            read_tokens={self.read_token},
        )
        restored_app = create_app(restored_settings, clock_fn=lambda: self.now_ts)
        with TestClient(restored_app) as c2:
            r = c2.get(
                f"/api/v1/env/since?device_id={self.device_id}&after_id=0",
                headers=self._read_headers(),
            )
            self.assertEqual(r.status_code, 200)
            self.assertEqual(r.json()["dataset_version"], new_ver)
            self.assertEqual(len(r.json()["points"]), 1)

    def test_gzip_response_on_since(self) -> None:
        pts = [
            {
                "seq": i,
                "ts": 1767330000 + i * 5,
                "co2": 600 + i,
                "temp_x10": 230,
                "humi_x10": 450,
                "pm25": 10,
                "pm10": 15,
                "st": 7,
            }
            for i in range(1, 26)
        ]
        self.now_ts = 1767330500
        self.client.post(
            "/api/v1/env/batch",
            headers=self._ingest_headers(),
            json={"device_id": self.device_id, "points": pts},
        )
        r = self.client.get(
            f"/api/v1/env/since?device_id={self.device_id}&after_id=0",
            headers={**self._read_headers(), "Accept-Encoding": "gzip"},
        )
        self.assertEqual(r.status_code, 200)
        self.assertEqual(r.headers.get("content-encoding"), "gzip")
        self.assertEqual(len(r.json()["points"]), 25)


if __name__ == "__main__":
    unittest.main()
