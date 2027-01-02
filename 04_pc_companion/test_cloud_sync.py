"""Tests for Windows companion cloud sync, DPAPI credentials, and 5-level freshness (CR06/CR07/CR10/CR18)."""
from __future__ import annotations

from pathlib import Path
import sys
import tempfile
import unittest

import httpx

COMPANION_DIR = Path(__file__).resolve().parent
BACKEND_DIR = COMPANION_DIR.parent / "05_cloud_backend"
if str(COMPANION_DIR) not in sys.path:
    sys.path.insert(0, str(COMPANION_DIR))
if str(BACKEND_DIR) not in sys.path:
    sys.path.insert(0, str(BACKEND_DIR))

from fastapi.testclient import TestClient  # noqa: E402
from app.config import Settings as CloudSettings  # noqa: E402
from app.main import create_app  # noqa: E402

from cloud_credentials import load_cloud_read_token, save_cloud_read_token  # noqa: E402
from cloud_sync import CloudSyncWorker  # noqa: E402
from companion_engine import ConnectionSnapshot  # noqa: E402
from desktop_app.display_state import DisplayStateModel  # noqa: E402
from env_store import EnvStore  # noqa: E402
from protocol import EnvTelemetry  # noqa: E402


class TestCompanionCloudSync(unittest.TestCase):
    def setUp(self) -> None:
        self._tmpdir = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmpdir.name)
        self.now_ts = 1767330100
        self.device_id = "pocket-seasons-01"
        self.ingest_token = "companion-test-ingest"
        self.read_token = "companion-test-read"

        self.cloud_settings = CloudSettings(
            db_path=self.tmp / "cloud.db",
            ingest_tokens={self.ingest_token: self.device_id},
            read_tokens={self.read_token},
        )
        self.cloud_app = create_app(self.cloud_settings, clock_fn=lambda: self.now_ts)
        self.cloud_client = TestClient(self.cloud_app)
        self.cloud_client.__enter__()

        self.local_store = EnvStore(self.tmp / "local.db")

    def tearDown(self) -> None:
        self.local_store.close()
        self.cloud_client.__exit__(None, None, None)
        self._tmpdir.cleanup()

    def _post_cloud_points(self, points: list[dict]) -> None:
        r = self.cloud_client.post(
            "/api/v1/env/batch",
            headers={"Authorization": f"Bearer {self.ingest_token}"},
            json={"device_id": self.device_id, "points": points},
        )
        self.assertEqual(r.status_code, 200)

    def test_dpapi_token_roundtrip(self) -> None:
        tok_file = self.tmp / "token.dpapi"
        save_cloud_read_token("super-secret-read-token-123", tok_file)
        self.assertTrue(tok_file.exists())
        raw_bytes = tok_file.read_bytes()
        self.assertNotIn(b"super-secret-read-token-123", raw_bytes)
        self.assertEqual(load_cloud_read_token(tok_file), "super-secret-read-token-123")

    def test_dual_boundary_late_backfill_and_version_rotation_cr06_cr07_cr18(self) -> None:
        # 1) Empty cloud DB initial sync completes cleanly without fabricating an ID
        worker = CloudSyncWorker(
            store=self.local_store,
            base_url="http://testserver",
            device_id=self.device_id,
            read_token=self.read_token,
            page_limit=1,
            http_client=self.cloud_client,
            clock_fn=lambda: self.now_ts,
        )
        st0 = worker.sync_once()
        self.assertTrue(st0.ok)
        self.assertEqual(st0.last_synced_id, 0)

        # 2) Seed 2 points on cloud (ts=60, ts=65) and sync
        self._post_cloud_points(
            [
                {"seq": 1, "ts": 1767330060, "co2": 600, "temp_x10": 230, "humi_x10": 450, "pm25": 10, "pm10": 15, "st": 7},
                {"seq": 2, "ts": 1767330065, "co2": 610, "temp_x10": 231, "humi_x10": 451, "pm25": 11, "pm10": 16, "st": 7},
            ]
        )
        st1 = worker.sync_once()
        self.assertTrue(st1.ok)
        self.assertEqual(st1.last_synced_id, 2)

        # 3) Late backfill arrives with older ts=1767330058 (< initial_min_ts if old) -> MUST be pulled!
        self._post_cloud_points(
            [
                {"seq": 3, "ts": 1767330058, "co2": 590, "temp_x10": 229, "humi_x10": 449, "pm25": 9, "pm10": 14, "st": 7, "est": 1},
            ]
        )
        st2 = worker.sync_once()
        self.assertTrue(st2.ok)
        self.assertEqual(st2.last_synced_id, 3)

        # 4) Rotate dataset_version on cloud -> worker reconciles without wiping local history
        self.local_store.insert_telemetry(
            EnvTelemetry(
                ver=1, status=0x07, pm25=8, pm10=12, co2_ppm=580, temp_c=22.5, humi_rh=44.0,
                pm_valid=True, co2_valid=True, trh_valid=True, is_demo=False,
            ),
            ts=1767329000,
        )
        old_ver = st2.dataset_version
        new_ver = self.cloud_app.state.db.rotate_dataset_version("ds-20270102-rotated")
        self.assertNotEqual(old_ver, new_ver)

        st3 = worker.sync_once()
        self.assertTrue(st3.ok)
        self.assertTrue(st3.version_rotated)
        self.assertEqual(st3.dataset_version, new_ver)
        # Local pre-existing historical record at ts=1767329000 MUST remain intact
        latest = self.local_store.get_latest()
        self.assertIsNotNone(latest)
        series = self.local_store.query_range(self.now_ts - 86400, self.now_ts)
        self.assertGreaterEqual(series.raw_count, 4)

        # 5) Online backup before cloud handoff works
        bak_path = self.local_store.backup_database_online()
        self.assertTrue(bak_path.is_file())
        worker.shutdown()

    def test_five_level_cloud_freshness_cr10(self) -> None:
        mono = [100.0]
        wall = [1767330200.0]
        model = DisplayStateModel(clock=lambda: mono[0], wall_clock=lambda: wall[0])
        model.set_cloud_mode(True)

        # Level 2: Cloud normal (age = 60s <= 120s)
        model.on_cloud_sync_update(
            ok=True,
            latest_sample={"ts": 1767330140, "co2": 620, "temp_c": 23.4, "humi_rh": 45.0, "pm25": 12, "pm10": 18},
        )
        self.assertEqual(model.env_freshness().state, "cloud_normal")
        self.assertEqual(model.get_env_view().co2_text, "620")

        # Level 3: Cloud delayed (age = 180s in (120, 300])
        wall[0] = 1767330320.0
        self.assertEqual(model.env_freshness().state, "cloud_delayed")

        # Level 4: Sampling interrupted (age = 360s > 300s)
        wall[0] = 1767330500.0
        self.assertEqual(model.env_freshness().state, "sampling_interrupted")

        # Level 5: Local history when cloud API fails
        model.on_cloud_sync_update(ok=False, last_error="connection refused")
        self.assertEqual(model.env_freshness().state, "historical")
        self.assertIn("本地历史", model.env_freshness().label)

        # Level 1: Fresh LAN frame takes priority; older cloud backfill MUST NOT overwrite it!
        model.on_connection_changed(ConnectionSnapshot(state="connected", conn_gen=1))
        model.on_env_received(
            EnvTelemetry(
                ver=1, status=0x07, pm25=15, pm10=20, co2_ppm=700, temp_c=24.0, humi_rh=46.0,
                pm_valid=True, co2_valid=True, trh_valid=True, is_demo=False,
            ),
            wall_ts=1767330500,
        )
        self.assertEqual(model.env_freshness().state, "live")
        self.assertEqual(model.get_env_view().co2_text, "700")

        # Old cloud batch arrives (ts=1767330100 < 1767330500) -> MUST NOT overwrite 700!
        model.on_cloud_sync_update(
            ok=True,
            latest_sample={"ts": 1767330100, "co2": 555, "temp_c": 21.0, "humi_rh": 40.0, "pm25": 5, "pm10": 8},
        )
        self.assertEqual(model.env_freshness().state, "live")
        self.assertEqual(model.get_env_view().co2_text, "700")

    def test_wifi_mode_disables_env_pull_and_backfill(self) -> None:
        """Wi-Fi 模式下桌面伴侣不再拉取 0x83 或发送 0x0C 补传，仅保留云端同步。"""
        from unittest import mock
        import companion_engine
        from app_config import AppConfig
        from protocol import Cmd, DevInfo, FrameParser, build_env_telemetry

        class _FakeWifiLink:
            def __init__(self) -> None:
                self.rx = bytearray(
                    build_env_telemetry(seq=1, status=0x07, pm25=12, pm10=18, co2_ppm=650, temp_x10=235, humi_x10=450)
                )
                self.tx_cmds: list[int] = []
                self._p = FrameParser()

            def __enter__(self):
                return self

            def __exit__(self, *a):
                return False

            @property
            def in_waiting(self) -> int:
                return len(self.rx)

            def read(self, n: int) -> bytes:
                out = bytes(self.rx[:n])
                del self.rx[:n]
                return out

            def write(self, data: bytes) -> int:
                for f in self._p.feed(data):
                    self.tx_cmds.append(int(f.cmd))
                return len(data)

            def close(self) -> None:
                pass

        link = _FakeWifiLink()
        env_cb_hits: list[object] = []
        cfg = AppConfig(mode="wifi", tcp_address="192.168.31.137:9527", cloud_sync_enabled=True)
        eng = companion_engine.CompanionEngine(
            config=cfg,
            store=self.local_store,
            on_env=lambda e, ts: env_cb_hits.append((e, ts)),
        )
        fake_info = DevInfo(fw_major=2, fw_minor=9, fw_patch=7, proto_ver=1, width=320, height=240)
        with mock.patch.object(
            companion_engine,
            "connect_tcp_transport",
            return_value=("tcp://192.168.31.137:9527", link, fake_info, 1, FrameParser()),
        ):
            eng.start()
            import time
            time.sleep(0.45)
            eng.stop(timeout=2.0)

        self.assertEqual(env_cb_hits, [])
        self.assertIsNone(self.local_store.get_latest())
        self.assertNotIn(int(Cmd.ENV_SYNC), link.tx_cmds)


if __name__ == "__main__":
    unittest.main()
