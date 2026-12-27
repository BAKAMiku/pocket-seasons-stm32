"""
桌面四季（Pocket Seasons）USB CDC 二进制紧凑帧协议（严格对齐 SSOT §7.2）

帧格式（Little-Endian）：
  SOF (2B: 0xAA 0x55) | VER (1B: 0x01) | CMD (1B) | SEQ (1B) |
  LEN (2B LE, <= 256) | PAYLOAD (LEN B) | CRC16 (2B LE, CCITT-FALSE 覆盖 VER..PAYLOAD)
"""

from __future__ import annotations

import struct
from dataclasses import dataclass
from enum import IntEnum
from typing import List, Optional

SOF = b"\xAA\x55"
PROTO_VER = 0x01
MAX_PAYLOAD = 256


class Cmd(IntEnum):
    HEARTBEAT = 0x01     # PC -> 设备
    MEDIA_META = 0x02    # PC -> 设备
    SPECTRUM_FFT = 0x03  # PC -> 设备
    DISPLAY_CTRL = 0x04  # PC -> 设备
    SYS_STATS = 0x05     # PC -> 设备（CPU/内存/网络/时钟 24B 遥测）
    MEDIA_DETAIL = 0x06  # PC -> 设备（音量/静音/播放态/歌名/歌手/专辑/来源）
    RAM_TOP5 = 0x07      # PC -> 设备（内存占用 Top5 进程名与 RSS MB）
    WEATHER = 0x08       # PC -> 设备（日期/星期/实时天气/温湿度/风速/城市）
    MARKETS = 0x09       # PC -> 设备（6 标的日内金融行情：代码/价格/涨跌幅/10点走势）
    MARKETS_1Y = 0x0A    # PC -> 设备（6 标的年线金融行情：代码/价格/近1年涨跌幅/10点年线）
    DEV_EVENT = 0x81     # 设备 -> PC
    DEV_INFO = 0x82      # 设备 -> PC


class DevEventType(IntEnum):
    SHORT_PRESS = 1
    LONG_PRESS = 2
    DOUBLE_CLICK = 3
    ROTATE_LEFT = 4
    ROTATE_RIGHT = 5


@dataclass
class Frame:
    ver: int
    cmd: int
    seq: int
    payload: bytes


@dataclass
class DevInfo:
    fw_major: int
    fw_minor: int
    fw_patch: int
    proto_ver: int
    width: int
    height: int


@dataclass
class DevEvent:
    event_type: int
    mode: int


def crc16_ccitt_false(data: bytes) -> int:
    """CRC-16/CCITT-FALSE: init=0xFFFF, poly=0x1021, no reflect, no xorout."""
    crc = 0xFFFF
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            if crc & 0x8000:
                crc = ((crc << 1) ^ 0x1021) & 0xFFFF
            else:
                crc = (crc << 1) & 0xFFFF
    return crc


def encode_frame(cmd: int, seq: int, payload: bytes = b"") -> bytes:
    if len(payload) > MAX_PAYLOAD:
        raise ValueError(f"Payload too large: {len(payload)} > {MAX_PAYLOAD}")
    body = struct.pack("<BBBH", PROTO_VER, int(cmd) & 0xFF, seq & 0xFF, len(payload)) + payload
    crc = crc16_ccitt_false(body)
    return SOF + body + struct.pack("<H", crc)


def build_heartbeat(seq: int, uptime_ms: Optional[int] = None) -> bytes:
    payload = b"" if uptime_ms is None else struct.pack("<I", uptime_ms & 0xFFFFFFFF)
    return encode_frame(Cmd.HEARTBEAT, seq, payload)


def build_media_meta(seq: int, playing: bool, volume: int, title: str) -> bytes:
    state = 1 if playing else 0
    vol = max(0, min(100, int(volume)))
    title_bytes = title.encode("utf-8")[:250]
    payload = struct.pack("<BBB", state, vol, len(title_bytes)) + title_bytes
    return encode_frame(Cmd.MEDIA_META, seq, payload)


def build_spectrum_fft(seq: int, levels: List[int]) -> bytes:
    n = max(16, min(24, len(levels)))
    clipped = bytes(max(0, min(255, int(v))) for v in levels[:n])
    if len(clipped) < n:
        clipped += b"\x00" * (n - len(clipped))
    return encode_frame(Cmd.SPECTRUM_FFT, seq, bytes([n]) + clipped)


def build_display_ctrl(seq: int, brightness: int, mode: int = 0) -> bytes:
    bri = max(0, min(100, int(brightness)))
    return encode_frame(Cmd.DISPLAY_CTRL, seq, struct.pack("<BB", bri, mode & 0xFF))


def build_sys_stats(
    seq: int,
    cpu_pct: int,
    ram_pct: int,
    cpu_mhz: int,
    ram_used_mb: int,
    ram_total_mb: int,
    net_rx_bps: int,
    net_tx_bps: int,
    hour: int,
    minute: int,
    second: int,
    flags: int = 0,
) -> bytes:
    payload = struct.pack(
        "<BBHIIIIBBBB",
        max(0, min(100, int(cpu_pct))),
        max(0, min(100, int(ram_pct))),
        max(0, min(65535, int(cpu_mhz))),
        max(0, int(ram_used_mb)) & 0xFFFFFFFF,
        max(0, int(ram_total_mb)) & 0xFFFFFFFF,
        max(0, int(net_rx_bps)) & 0xFFFFFFFF,
        max(0, int(net_tx_bps)) & 0xFFFFFFFF,
        int(hour) % 24,
        int(minute) % 60,
        int(second) % 60,
        int(flags) & 0xFF,
    )
    return encode_frame(Cmd.SYS_STATS, seq, payload)


def build_media_detail(
    seq: int,
    play_state: int,
    vol_pct: int,
    muted: bool,
    title: str,
    artist: str = "",
    album: str = "",
    source: str = "",
) -> bytes:
    tb = title.encode("utf-8")[:60]
    ab = artist.encode("utf-8")[:60]
    alb = album.encode("utf-8")[:60]
    sb = source.encode("utf-8")[:40]
    hdr = struct.pack(
        "<BBBBBBB",
        int(play_state) & 0xFF,
        max(0, min(100, int(vol_pct))),
        1 if muted else 0,
        len(tb),
        len(ab),
        len(alb),
        len(sb),
    )
    return encode_frame(Cmd.MEDIA_DETAIL, seq, hdr + tb + ab + alb + sb)


def build_ram_top5(seq: int, entries: List[tuple[str, int]]) -> bytes:
    """打包内存占用 Top5 进程：count(1B) + N * [mem_mb(4B LE) + name_len(1B) + ascii_name(<=12B)]。"""
    items = entries[:5]
    parts = [bytes([len(items)])]
    for raw_name, mem_mb in items:
        clean = "".join(ch if 32 <= ord(ch) <= 126 else "?" for ch in str(raw_name)).strip()[:12]
        nb = clean.encode("ascii", errors="replace")[:12]
        parts.append(struct.pack("<IB", max(0, int(mem_mb)) & 0xFFFFFFFF, len(nb)) + nb)
    return encode_frame(Cmd.RAM_TOP5, seq, b"".join(parts))


def _ascii_bytes(text: str, max_len: int) -> bytes:
    clean = "".join(ch if 32 <= ord(ch) <= 126 else "?" for ch in str(text)).strip()
    return clean.encode("ascii", errors="replace")[:max_len]


def build_weather(
    seq: int,
    year: int,
    month: int,
    day: int,
    weekday: int,
    weather_code: int,
    temp_c: int,
    feels_c: int,
    temp_min_c: int,
    temp_max_c: int,
    humidity: int,
    wind_kmh: int,
    city: str,
    cond: str,
) -> bytes:
    """打包日期与实时天气帧（CMD_WEATHER = 0x08）。"""
    cb = _ascii_bytes(city, 16)
    condb = _ascii_bytes(cond, 16)
    hdr = struct.pack(
        "<HBBBBbbbbBBBB",
        max(2000, min(2099, int(year))),
        max(1, min(12, int(month))),
        max(1, min(31, int(day))),
        int(weekday) % 7,
        int(weather_code) & 0xFF,
        max(-99, min(99, int(temp_c))),
        max(-99, min(99, int(feels_c))),
        max(-99, min(99, int(temp_min_c))),
        max(-99, min(99, int(temp_max_c))),
        max(0, min(100, int(humidity))),
        max(0, min(255, int(wind_kmh))),
        len(cb),
        len(condb),
    )
    return encode_frame(Cmd.WEATHER, seq, hdr + cb + condb)


def build_markets(
    seq: int,
    items: List[tuple[str, str, int, bool, List[int]]],
    cmd: Cmd = Cmd.MARKETS,
) -> bytes:
    """
    打包最多 6 个金融标的（CMD_MARKETS = 0x09 / CMD_MARKETS_1Y = 0x0A）：
      count(1B) + N * [symbol(6B) + price_str(10B) + chg_pct_x100(int16 LE) + valid(1B) + spark(10B)]
    总长度 <= 1 + 6 * 29 = 175 字节。
    """
    clipped = items[:6]
    parts = [bytes([len(clipped)])]
    for sym, price_str, chg_x100, valid, spark in clipped:
        sb = _ascii_bytes(sym, 6).ljust(6, b"\x00")
        pb = _ascii_bytes(price_str, 10).ljust(10, b"\x00")
        chg = max(-32768, min(32767, int(chg_x100)))
        sp = [max(0, min(100, int(v))) for v in (spark or [])[:10]]
        if len(sp) < 10:
            fill = sp[-1] if sp else 50
            sp.extend([fill] * (10 - len(sp)))
        parts.append(sb + pb + struct.pack("<hB", chg, 1 if valid else 0) + bytes(sp))
    return encode_frame(cmd, seq, b"".join(parts))


def build_markets_1y(
    seq: int,
    items: List[tuple[str, str, int, bool, List[int]]],
) -> bytes:
    """打包最多 6 个金融标的近 1 年年线（CMD_MARKETS_1Y = 0x0A）。"""
    return build_markets(seq, items, cmd=Cmd.MARKETS_1Y)


def parse_dev_info(payload: bytes) -> Optional[DevInfo]:
    if len(payload) < 8:
        return None
    fw_major, fw_minor, fw_patch, proto_ver, width, height = struct.unpack("<BBBBHH", payload[:8])
    return DevInfo(fw_major, fw_minor, fw_patch, proto_ver, width, height)


def parse_dev_event(payload: bytes) -> Optional[DevEvent]:
    if len(payload) < 2:
        return None
    return DevEvent(payload[0], payload[1])


class FrameParser:
    """带滑窗重同步的流式二进制帧解析器。"""

    def __init__(self) -> None:
        self._buf = bytearray()
        self.crc_errors = 0
        self.rx_frames = 0

    def feed(self, data: bytes) -> List[Frame]:
        self._buf.extend(data)
        frames: List[Frame] = []

        while True:
            idx = self._buf.find(SOF)
            if idx < 0:
                # 保留最后一个字节，防止 SOF 跨包拆分
                if len(self._buf) > 1:
                    del self._buf[:-1]
                break
            if idx > 0:
                del self._buf[:idx]

            # 最短帧：SOF(2) + VER(1) + CMD(1) + SEQ(1) + LEN(2) + CRC(2) = 9
            if len(self._buf) < 9:
                break

            ver, cmd, seq, length = struct.unpack_from("<BBBH", self._buf, 2)
            if ver != PROTO_VER or length > MAX_PAYLOAD:
                self.crc_errors += 1
                del self._buf[:2]
                continue

            total_len = 2 + 5 + length + 2
            if len(self._buf) < total_len:
                break

            body = bytes(self._buf[2 : 2 + 5 + length])
            rx_crc = struct.unpack_from("<H", self._buf, 2 + 5 + length)[0]
            calc_crc = crc16_ccitt_false(body)
            if rx_crc != calc_crc:
                self.crc_errors += 1
                del self._buf[:2]
                continue

            payload = bytes(self._buf[7 : 7 + length])
            del self._buf[:total_len]
            self.rx_frames += 1
            frames.append(Frame(ver=ver, cmd=cmd, seq=seq, payload=payload))

        return frames
