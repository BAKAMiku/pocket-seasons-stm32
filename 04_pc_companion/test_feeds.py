"""P2-2 城市坐标一致性与 P2-3 天气/行情有效性与过期判定单元测试。"""

import unittest
from unittest import mock

import data_feeds
from protocol import WEATHER_FLAG_INVALID, FrameParser, build_weather


class FakeClock:
    def __init__(self, t: float = 100.0) -> None:
        self.now = t

    def __call__(self) -> float:
        return self.now


class TestWeatherAndMarketFeeds(unittest.TestCase):
    # P2-2-01: --city Shanghai must query Shanghai coordinates, NOT default Chengdu 30.67,104.07
    def test_p2_2_01_city_override_uses_resolved_coords_in_wttr(self) -> None:
        seen_urls: list[str] = []

        def fake_get(url: str, timeout: float = 6.0) -> dict:
            seen_urls.append(url)
            if "geocoding-api.open-meteo.com" in url:
                return {"results": [{"name": "Shanghai", "latitude": 31.2304, "longitude": 121.4737}]}
            if "wttr.in" in url:
                return {
                    "current_condition": [
                        {"temp_C": "18", "FeelsLikeC": "17", "humidity": "60", "windspeedKmph": "12",
                         "weatherDesc": [{"value": "Sunny"}]}
                    ],
                    "weather": [{"mintempC": "12", "maxtempC": "21"}],
                }
            raise AssertionError(f"unexpected url: {url}")

        clk = FakeClock(100.0)
        with mock.patch.object(data_feeds, "_http_get_json", side_effect=fake_get):
            wf = data_feeds.WeatherFeed(city_override="Shanghai", clock=clk, start_worker=False)
            snap = wf.poll_once()

        self.assertIsNotNone(snap)
        self.assertTrue(snap.valid)
        self.assertEqual(snap.city, "Shanghai")
        wttr_urls = [u for u in seen_urls if "wttr.in" in u]
        self.assertEqual(len(wttr_urls), 1)
        self.assertIn("31.23,121.47", wttr_urls[0])
        self.assertNotIn("30.67,104.07", wttr_urls[0])

    # P2-2-02: Both primary & fallback receive matching coords; geocode failure surfaces error without wrong city data
    def test_p2_2_02_primary_fallback_coords_and_geocode_failure(self) -> None:
        seen_urls: list[str] = []

        def fake_get_tokyo_fallback(url: str, timeout: float = 6.0) -> dict:
            seen_urls.append(url)
            if "geocoding-api.open-meteo.com" in url:
                return {"results": [{"name": "Tokyo", "latitude": 35.6762, "longitude": 139.6503}]}
            if "wttr.in" in url:
                raise RuntimeError("wttr down")
            if "api.open-meteo.com" in url:
                return {
                    "current": {
                        "temperature_2m": 15.2,
                        "relative_humidity_2m": 55,
                        "apparent_temperature": 14.0,
                        "weather_code": 0,
                        "wind_speed_10m": 10.0,
                    },
                    "daily": {"temperature_2m_max": [18.0], "temperature_2m_min": [9.0]},
                }
            raise AssertionError(f"unexpected url: {url}")

        clk = FakeClock(200.0)
        with mock.patch.object(data_feeds, "_http_get_json", side_effect=fake_get_tokyo_fallback):
            wf = data_feeds.WeatherFeed(city_override="Tokyo", clock=clk, start_worker=False)
            snap = wf.poll_once()

        self.assertIsNotNone(snap)
        self.assertTrue(snap.valid)
        self.assertEqual(snap.city, "Tokyo")
        self.assertTrue(any("wttr.in/35.68,139.65" in u for u in seen_urls))
        self.assertTrue(any("latitude=35.6762&longitude=139.6503" in u for u in seen_urls))

        # Geocode failure must NOT fall back to Chengdu 30.67,104.07
        fail_urls: list[str] = []

        def fake_get_not_found(url: str, timeout: float = 6.0) -> dict:
            fail_urls.append(url)
            return {"results": []}

        with mock.patch.object(data_feeds, "_http_get_json", side_effect=fake_get_not_found):
            wf_bad = data_feeds.WeatherFeed(city_override="NoSuchCityXYZ", clock=clk, start_worker=False)
            res = wf_bad.poll_once()
            snap_bad = wf_bad.get_snapshot()

        self.assertIsNone(res)
        self.assertFalse(snap_bad.valid)
        self.assertEqual(snap_bad.cond, "City Err")
        self.assertFalse(any("30.67" in u for u in fail_urls))

    # P2-3-01: Invalid initial snapshot & empty JSON remain invalid; legitimate 0 C stays valid 0 C
    def test_p2_3_01_invalid_and_empty_json_vs_legit_zero_c(self) -> None:
        clk = FakeClock(300.0)
        wf = data_feeds.WeatherFeed(city_override="Beijing@39.90,116.40", clock=clk, start_worker=False)

        # Initial snapshot is invalid; protocol encodes WEATHER_FLAG_INVALID (0x80)
        init_snap = wf.get_snapshot()
        self.assertFalse(init_snap.valid)
        raw_inv = build_weather(
            1, 2026, 12, 30, 2, init_snap.weather_code, init_snap.temp_c, init_snap.feels_c,
            init_snap.temp_min_c, init_snap.temp_max_c, init_snap.humidity, init_snap.wind_kmh,
            init_snap.city, init_snap.cond, valid=init_snap.valid
        )
        fr_inv = FrameParser().feed(raw_inv)[0]
        self.assertTrue((fr_inv.payload[5] & WEATHER_FLAG_INVALID) != 0)

        # Empty JSON {} from both sources must NOT produce valid 0 C
        with mock.patch.object(data_feeds, "_http_get_json", return_value={}):
            self.assertIsNone(wf.poll_once())
            self.assertFalse(wf.get_snapshot().valid)

        # Legitimate 0 C from wttr MUST produce valid=True and temp_c=0
        zero_c_wttr = {
            "current_condition": [
                {"temp_C": "0", "FeelsLikeC": "-2", "humidity": "50", "windspeedKmph": "8",
                 "weatherDesc": [{"value": "Clear"}]}
            ],
            "weather": [{"mintempC": "-3", "maxtempC": "4"}],
        }
        with mock.patch.object(data_feeds, "_http_get_json", return_value=zero_c_wttr):
            snap0 = wf.poll_once()
        self.assertIsNotNone(snap0)
        self.assertTrue(snap0.valid)
        self.assertEqual(snap0.temp_c, 0)

        raw_ok = build_weather(
            2, 2026, 12, 30, 2, snap0.weather_code, snap0.temp_c, snap0.feels_c,
            snap0.temp_min_c, snap0.temp_max_c, snap0.humidity, snap0.wind_kmh,
            snap0.city, snap0.cond, valid=snap0.valid
        )
        fr_ok = FrameParser().feed(raw_ok)[0]
        self.assertEqual(fr_ok.payload[5] & WEATHER_FLAG_INVALID, 0)
        self.assertEqual(fr_ok.payload[6], 0)

    # P2-3-02 & P2-3-04: Failed refreshes do not renew timestamp; per-symbol staleness & recovery
    def test_p2_3_02_and_04_market_per_symbol_staleness_and_recovery(self) -> None:
        clk = FakeClock(1000.0)
        mf = data_feeds.MarketFeed(
            day_stale_after_sec=900.0,
            year_stale_after_sec=7200.0,
            clock=clk,
            start_worker=False,
        )

        # Seed BTC & ETH as valid at t=1000
        mf._items["BTC"] = data_feeds.MarketItem("BTC", "123.4", 150, True, [50] * 10, last_ok_mono=1000.0)
        mf._items["ETH"] = data_feeds.MarketItem("ETH", "2500.0", -50, True, [50] * 10, last_ok_mono=1000.0)

        # Advance to t=1500 (< 900s): both fresh
        clk.now = 1500.0
        snap = {row[0]: row for row in mf.get_snapshot()}
        self.assertTrue(snap["BTC"][3])
        self.assertTrue(snap["ETH"][3])

        # At t=1950 (> 900s since 1000): refresh ETH succeeds, BTC fails
        clk.now = 1950.0
        mf._items["ETH"] = data_feeds.MarketItem("ETH", "2550.0", 20, True, [55] * 10, last_ok_mono=clk.now)
        # BTC not updated -> still has last_ok_mono=1000.0
        snap2 = {row[0]: row for row in mf.get_snapshot()}
        self.assertFalse(snap2["BTC"][3])  # BTC expired
        self.assertTrue(snap2["ETH"][3])   # ETH continues updating

        # Recovery: BTC gets new quote at t=2000 -> becomes valid again
        clk.now = 2000.0
        mf._items["BTC"] = data_feeds.MarketItem("BTC", "130.0", 535, True, [60] * 10, last_ok_mono=clk.now)
        snap3 = {row[0]: row for row in mf.get_snapshot()}
        self.assertTrue(snap3["BTC"][3])
        self.assertEqual(snap3["BTC"][1], "130.0")

        # Weather stale after 1800s and recovery
        wf = data_feeds.WeatherFeed(city_override="Beijing@39.90,116.40", clock=clk, start_worker=False)
        wf._snap = data_feeds.WeatherSnapshot(valid=True, temp_c=10, city="Beijing", cond="Clear", last_ok_mono=2000.0)
        clk.now = 3801.0
        stale_ws = wf.get_snapshot()
        self.assertFalse(stale_ws.valid)
        self.assertTrue(stale_ws.stale)
        self.assertEqual(stale_ws.cond, "Stale")


if __name__ == "__main__":
    unittest.main()
