"""SSOT §7.2 二进制紧凑帧协议单元测试。"""

import unittest

from protocol import (
    Cmd,
    DevEventType,
    ENV_STATUS_CO2_VALID,
    ENV_STATUS_DEMO,
    ENV_STATUS_PM_VALID,
    ENV_STATUS_TRH_VALID,
    FrameParser,
    build_display_ctrl,
    build_env_telemetry,
    build_heartbeat,
    build_markets,
    build_media_meta,
    build_ram_top5,
    build_spectrum_fft,
    build_sys_stats,
    build_weather,
    crc16_ccitt_false,
    encode_frame,
    parse_dev_event,
    parse_dev_info,
    parse_env_telemetry,
    parse_mcu_status,
    parse_rtc_diag,
)


class TestSSOTProtocol(unittest.TestCase):
    def test_crc16_standard_vector(self) -> None:
        # CRC-16/CCITT-FALSE standard check value for b"123456789" is 0x29B1
        self.assertEqual(crc16_ccitt_false(b"123456789"), 0x29B1)

    def test_roundtrip_all_commands(self) -> None:
        parser = FrameParser()
        raw = b"".join(
            [
                build_heartbeat(1, uptime_ms=123456),
                build_media_meta(2, playing=True, volume=78, title="Pocket Seasons - 秋日"),
                build_spectrum_fft(3, [i * 15 for i in range(16)]),
                build_display_ctrl(4, brightness=80, mode=1),
                build_sys_stats(5, cpu_pct=42, ram_pct=65, cpu_mhz=3800, ram_used_mb=10485, ram_total_mb=16384, net_rx_bps=12582912, net_tx_bps=1048576, hour=19, minute=55, second=30),
                build_ram_top5(6, [("chrome", 3240), ("Code", 1420), ("python", 310)]),
                build_weather(7, 2026, 12, 26, 5, 0, 11, 10, 5, 14, 62, 12, "Chengdu", "Clear"),
                build_markets(8, [
                    ("A50", "12687.0", 85, True, [40, 45, 50, 55, 60, 62, 70, 68, 75, 80]),
                    ("BTC", "49442", -81, True, [80, 75, 70, 65, 60, 55, 50, 48, 45, 42]),
                ]),
                encode_frame(Cmd.DEV_EVENT, 9, bytes([DevEventType.ROTATE_RIGHT, 1])),
                encode_frame(Cmd.DEV_INFO, 10, bytes([1, 3, 0, 1, 0x40, 0x01, 0xF0, 0x00])),
            ]
        )
        frames = parser.feed(raw)
        self.assertEqual(len(frames), 10)
        self.assertEqual(parser.crc_errors, 0)
        self.assertEqual([f.cmd for f in frames], [
            Cmd.HEARTBEAT,
            Cmd.MEDIA_META,
            Cmd.SPECTRUM_FFT,
            Cmd.DISPLAY_CTRL,
            Cmd.SYS_STATS,
            Cmd.RAM_TOP5,
            Cmd.WEATHER,
            Cmd.MARKETS,
            Cmd.DEV_EVENT,
            Cmd.DEV_INFO,
        ])
        self.assertEqual(len(frames[4].payload), 24)
        self.assertEqual(frames[5].payload[0], 3)
        self.assertEqual(frames[7].payload[0], 2)
        self.assertEqual(len(frames[7].payload), 1 + 2 * 29)

        evt = parse_dev_event(frames[8].payload)
        self.assertIsNotNone(evt)
        self.assertEqual(evt.event_type, DevEventType.ROTATE_RIGHT)

        info = parse_dev_info(frames[9].payload)
        self.assertIsNotNone(info)
        self.assertEqual((info.fw_major, info.fw_minor, info.fw_patch), (1, 3, 0))
        self.assertEqual((info.width, info.height), (320, 240))

    def test_garbage_resync_and_corrupt_crc(self) -> None:
        parser = FrameParser()
        good = build_heartbeat(10, uptime_ms=42)
        bad = bytearray(good)
        bad[-1] ^= 0xFF  # corrupt CRC

        # 杂波 + 损坏帧 + 跨包拆分正常帧
        stream = b"\x00\xFF\xAA\x00noise" + bytes(bad) + good[:4]
        self.assertEqual(parser.feed(stream), [])
        self.assertEqual(parser.crc_errors, 1)

        frames = parser.feed(good[4:])
        self.assertEqual(len(frames), 1)
        self.assertEqual(frames[0].seq, 10)

    def test_env_telemetry_golden_vector_and_invalid_mask(self) -> None:
        golden = bytes.fromhex("AA 55 01 83 2A 0C 00 01 07 0C 00 16 00 8A 02 DD FF C8 01 26 61")
        built = build_env_telemetry(
            seq=0x2A,
            status=ENV_STATUS_PM_VALID | ENV_STATUS_CO2_VALID | ENV_STATUS_TRH_VALID,
            pm25=12,
            pm10=22,
            co2_ppm=650,
            temp_x10=-35,
            humi_x10=456,
        )
        self.assertEqual(built, golden)

        parser = FrameParser()
        frames = parser.feed(golden)
        self.assertEqual(len(frames), 1)
        self.assertEqual(frames[0].cmd, Cmd.ENV_TELEMETRY)
        env = parse_env_telemetry(frames[0].payload)
        self.assertIsNotNone(env)
        assert env is not None
        self.assertTrue(env.pm_valid and env.co2_valid and env.trh_valid)
        self.assertFalse(env.is_demo)
        self.assertEqual((env.pm25, env.pm10, env.co2_ppm), (12, 22, 650))
        self.assertEqual((env.temp_c, env.humi_rh), (-3.5, 45.6))

        # Invalid channels return None, unknown ver or wrong length rejected
        partial_frame = build_env_telemetry(
            seq=3,
            status=ENV_STATUS_CO2_VALID | ENV_STATUS_DEMO,
            pm25=50,
            pm10=80,
            co2_ppm=900,
            temp_x10=250,
            humi_x10=500,
        )
        f2 = parser.feed(partial_frame)[0]
        env2 = parse_env_telemetry(f2.payload)
        assert env2 is not None
        self.assertTrue(env2.co2_valid and env2.is_demo)
        self.assertFalse(env2.pm_valid or env2.trh_valid)
        self.assertEqual(env2.co2_ppm, 900)
        self.assertIsNone(env2.pm25)
        self.assertIsNone(env2.temp_c)
        self.assertIsNone(env2.humi_rh)

        self.assertIsNone(parse_env_telemetry(b"\x02" + f2.payload[1:]))
        self.assertIsNone(parse_env_telemetry(f2.payload[:-1]))

    def test_rtc_diag_parse(self) -> None:
        import struct

        payload = struct.pack(
            "<BBBBHHIIHBBBBBB",
            1, 1, 1, 1,
            0xA55A, 0x5AA5, 0x00008103, 820415900,
            2026, 12, 30, 2, 13, 18, 20,
        )
        raw = encode_frame(Cmd.RTC_DIAG, 7, payload)
        parser = FrameParser()
        frames = parser.feed(raw)
        self.assertEqual(len(frames), 1)
        self.assertEqual(frames[0].cmd, Cmd.RTC_DIAG)
        diag = parse_rtc_diag(frames[0].payload)
        assert diag is not None
        self.assertEqual(diag.source_name, "LSE")
        self.assertTrue(diag.ready and diag.synced and diag.dt_valid)
        self.assertEqual((diag.dr1, diag.dr2), (0xA55A, 0x5AA5))
        self.assertEqual((diag.year, diag.month, diag.day, diag.hour, diag.minute, diag.second), (2026, 12, 30, 13, 18, 20))

    def test_mcu_status_parse(self) -> None:
        import struct

        payload = struct.pack("<BBBBBBHHIH", 1, 18, 63, 39, 5, 0x81, 12, 3, 3661, 0)
        raw = encode_frame(Cmd.MCU_STATUS, 9, payload)
        parser = FrameParser()
        f = parser.feed(raw)[0]
        st = parse_mcu_status(f.payload)
        assert st is not None
        self.assertEqual((st.cpu_pct, st.ram_pct, st.flash_pct), (18, 63, 39))
        self.assertEqual(st.page_name, "P6 室内空气")
        self.assertEqual(st.rtc_source_name, "LSE")
        self.assertTrue(st.rtc_synced)
        self.assertEqual((st.hot_count, st.cold_count, st.uptime_s), (12, 3, 3661))


if __name__ == "__main__":
    unittest.main()
