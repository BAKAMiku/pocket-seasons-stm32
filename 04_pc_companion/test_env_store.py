"""EnvStore (SQLite WAL) 单元测试：入库、无效位存 NULL、DEMO 跳过、离线缺口 NaN 断线、CSV 导出。"""

from __future__ import annotations

import math
import tempfile
import unittest
from pathlib import Path

from env_store import EnvStore
from protocol import (
    ENV_STATUS_CO2_VALID,
    ENV_STATUS_DEMO,
    ENV_STATUS_TRH_VALID,
    EnvTelemetry,
)


def _mk_env(
    co2: int | None = 650,
    temp: float | None = 23.5,
    humi: float | None = 48.0,
    is_demo: bool = False,
) -> EnvTelemetry:
    status = 0
    if co2 is not None:
        status |= ENV_STATUS_CO2_VALID
    if temp is not None or humi is not None:
        status |= ENV_STATUS_TRH_VALID
    if is_demo:
        status |= ENV_STATUS_DEMO
    return EnvTelemetry(
        ver=1,
        status=status,
        pm_valid=False,
        co2_valid=co2 is not None,
        trh_valid=(temp is not None or humi is not None),
        is_demo=is_demo,
        pm25=None,
        pm10=None,
        co2_ppm=co2,
        temp_c=temp,
        humi_rh=humi,
    )


class TestEnvStore(unittest.TestCase):
    def test_insert_query_gap_and_csv(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            db = Path(td) / "env.db"
            store = EnvStore(db)
            try:
                base = 1700000000
                # 连续 3 个点（间隔 5s）
                self.assertTrue(store.insert_telemetry(_mk_env(600, 22.0, 45.0), ts=base))
                self.assertTrue(store.insert_telemetry(_mk_env(620, 22.1, 45.5), ts=base + 5))
                self.assertTrue(store.insert_telemetry(_mk_env(None, 22.2, 46.0), ts=base + 10))
                # DEMO 帧应跳过不入库
                self.assertFalse(store.insert_telemetry(_mk_env(999, 30.0, 80.0, is_demo=True), ts=base + 15))
                # 离线缺口 120s 后恢复
                self.assertTrue(store.insert_telemetry(_mk_env(700, 23.0, 50.0), ts=base + 130))

                self.assertEqual(store.count_samples(), 4)
                latest = store.get_latest()
                assert latest is not None
                self.assertEqual(latest["co2_ppm"], 700)
                self.assertAlmostEqual(latest["temp_c"], 23.0)

                series = store.query_range(base - 10, base + 200, bucket_sec=0, gap_threshold_sec=30)
                # 4 个有效点 + 1 个离线缺口 NaN 断点 = 5 个点
                self.assertEqual(series.raw_count, 4)
                self.assertEqual(len(series.timestamps), 5)
                # 第 3 个点 CO2 无效 -> NaN（绝不是 0）
                self.assertTrue(math.isnan(series.co2_ppm[2]))
                self.assertAlmostEqual(series.temp_c[2], 22.2)
                # 第 4 个点为离线缺口插入的 NaN 断点
                self.assertTrue(math.isnan(series.temp_c[3]))
                self.assertTrue(math.isnan(series.humi_rh[3]))
                self.assertTrue(math.isnan(series.co2_ppm[3]))
                # 第 5 个点恢复
                self.assertEqual(series.co2_ppm[4], 700.0)

                csv_path = Path(td) / "export.csv"
                exported = store.export_csv(csv_path)
                self.assertEqual(exported, 4)
                content = csv_path.read_text(encoding="utf-8-sig")
                self.assertIn("timestamp,local_time,co2_ppm,temp_c,humi_rh", content)
                self.assertIn(",22.2,46.0,", content)
            finally:
                store.close()


if __name__ == "__main__":
    unittest.main()
