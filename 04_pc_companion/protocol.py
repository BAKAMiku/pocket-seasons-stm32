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
    GET_DIAG = 0x0B      # PC -> 设备（按需查询当前设备/红外/RTC 诊断快照）
    ENV_SYNC = 0x0C      # PC -> 设备（8B 停等离线环境补传控制：BEGIN/PULL/ACK/ABORT）
    DEV_EVENT = 0x81     # 设备 -> PC
    DEV_INFO = 0x82      # 设备 -> PC
    ENV_TELEMETRY = 0x83 # 设备 -> PC（12B 环境遥测：PM / CO2 / 温湿度 + 有效位掩码）
    IR_DIAG = 0x84       # 设备 -> PC（红外接收状态与原始脉冲诊断）
    IR_PULSES = 0x85     # 设备 -> PC（最近捕获的原始脉冲波形抓包，最多 96 点）
    RTC_DIAG = 0x86      # 设备 -> PC（板载 LSE/LSI RTC 寄存器与走时诊断快照，24B）
    ENV_BACKLOG = 0x87   # 设备 -> PC（停等补传响应帧：12B 头 + N*18B 记录，N <= 11）
    MCU_STATUS = 0x88    # 设备 -> PC（16B STM32 单片机运行状态快照）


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


ENV_TELEMETRY_VER = 1
ENV_STATUS_PM_VALID = 0x01
ENV_STATUS_CO2_VALID = 0x02
ENV_STATUS_TRH_VALID = 0x04
ENV_STATUS_DEMO = 0x08


ENV_SYNC_VER = 1
ENV_BACKLOG_RECORD_SIZE = 18
ENV_BACKLOG_HDR_SIZE = 12
ENV_BACKLOG_MAX_RECORDS = 11
ENV_BACKLOG_COLD_BUCKET_SEC = 60

ENV_REC_FLAG_TS_VALID = 0x01
ENV_REC_FLAG_IS_AGG = 0x02

ENV_BFLAG_HAS_MORE = 0x10
ENV_BFLAG_OVERWRITTEN = 0x20


class EnvSyncTier(IntEnum):
    HOT = 0
    COLD = 1


class EnvSyncOp(IntEnum):
    BEGIN = 0
    PULL = 1
    ACK = 2
    ABORT = 3


class EnvBacklogMsgType(IntEnum):
    DATA = 0
    END = 1
    ERR = 2


@dataclass
class EnvBacklogRecord:
    ts2000: int
    seq: int
    pm25: Optional[int]
    pm10: Optional[int]
    co2_ppm: Optional[int]
    temp_c: Optional[float]
    humi_rh: Optional[float]
    status: int
    rec_flags: int
    pm_valid: bool
    co2_valid: bool
    trh_valid: bool
    is_demo: bool
    ts_valid: bool
    is_agg: bool


@dataclass
class EnvBacklogResponse:
    ver: int
    msg_type: int
    tier: int
    has_more: bool
    overwritten: bool
    session_id: int
    batch_id: int
    end_seq: int
    aux: int  # dropped_count (DATA/END) or err_code (ERR)
    records: List[EnvBacklogRecord]


@dataclass
class EnvTelemetry:
    ver: int
    status: int
    pm_valid: bool
    co2_valid: bool
    trh_valid: bool
    is_demo: bool
    pm25: Optional[int]
    pm10: Optional[int]
    co2_ppm: Optional[int]
    temp_c: Optional[float]
    humi_rh: Optional[float]


@dataclass
class DevEvent:
    event_type: int
    mode: int


IR_ERROR_NAMES = {
    0: "NONE",
    1: "GLITCH",
    2: "LEADER",
    3: "PULSE",
    4: "CHKSUM",
    5: "REPEAT",
}

IR_KEY_NAMES = {
    0: "NONE",
    1: "POWER",
    2: "UP",
    3: "ALIENTEK",
    4: "LEFT",
    5: "PLAY/OK",
    6: "RIGHT",
    7: "VOL-",
    8: "DOWN",
    9: "VOL+",
    10: "KEY 1",
    11: "KEY 2",
    12: "KEY 3",
    13: "KEY 4",
    14: "KEY 5",
    15: "KEY 6",
    16: "KEY 7",
    17: "KEY 8",
    18: "KEY 9",
    19: "KEY 0",
    20: "DELETE",
    21: "BACK",
    22: "UNKNOWN",
}


RTC_SOURCE_NAMES = {
    0: "NONE",
    1: "LSE",
    2: "LSI",
}


STM32_PAGE_NAMES = {
    0: "P1 赛博鱼缸",
    1: "P2 PC 监控",
    2: "P3 媒体控音",
    3: "P4 时钟天气",
    4: "P5 全球行情",
    5: "P6 室内空气",
    6: "P7 红外/坦克",
    7: "P8 俄罗斯方块",
}


@dataclass
class McuStatus:
    ver: int
    cpu_pct: int
    ram_pct: int
    flash_pct: int
    page: int
    rtc_source: int
    rtc_synced: bool
    hot_count: int
    cold_count: int
    uptime_s: int

    @property
    def page_name(self) -> str:
        return STM32_PAGE_NAMES.get(self.page, f"P{self.page + 1}")

    @property
    def rtc_source_name(self) -> str:
        return RTC_SOURCE_NAMES.get(self.rtc_source, f"SRC({self.rtc_source})")


@dataclass
class RtcDiag:
    source: int
    ready: bool
    synced: bool
    dt_valid: bool
    dr1: int
    dr2: int
    bdcr: int
    counter: int
    year: int
    month: int
    day: int
    weekday: int
    hour: int
    minute: int
    second: int

    @property
    def source_name(self) -> str:
        return RTC_SOURCE_NAMES.get(self.source, f"SRC({self.source})")


@dataclass
class IrDiag:
    page: int
    pin_high: bool
    last_error: int
    last_bits: int
    edge_count: int
    glitch_count: int
    frame_count: int
    repeat_count: int
    error_count: int
    last_raw_bits: int
    last_leader_low_us: int
    last_leader_hi_us: int
    last_low_us: int
    last_high_us: int
    last_addr: int
    last_cmd: int
    last_key: int
    is_repeat: bool
    has_event: bool
    last_edge_age_ms: int
    last_err_age_ms: int

    @property
    def error_name(self) -> str:
        return IR_ERROR_NAMES.get(self.last_error, f"ERR({self.last_error})")

    @property
    def key_name(self) -> str:
        return IR_KEY_NAMES.get(self.last_key, f"KEY({self.last_key})")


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


WEATHER_FLAG_INVALID = 0x80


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
    valid: bool = True,
) -> bytes:
    """打包日期与实时天气帧（CMD_WEATHER = 0x08）；weather_code bit7=1 表示天气数据无效/过期。"""
    cb = _ascii_bytes(city, 16)
    condb = _ascii_bytes(cond, 16)
    wcode_byte = (int(weather_code) & 0x7F) | (0 if valid else WEATHER_FLAG_INVALID)
    hdr = struct.pack(
        "<HBBBBbbbbBBBB",
        max(2000, min(2099, int(year))),
        max(1, min(12, int(month))),
        max(1, min(31, int(day))),
        int(weekday) % 7,
        wcode_byte,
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
    if len(payload) != 8:
        return None
    fw_major, fw_minor, fw_patch, proto_ver, width, height = struct.unpack("<BBBBHH", payload)
    return DevInfo(fw_major, fw_minor, fw_patch, proto_ver, width, height)


def parse_dev_event(payload: bytes) -> Optional[DevEvent]:
    if len(payload) < 2:
        return None
    return DevEvent(payload[0], payload[1])


def build_env_telemetry(
    seq: int,
    status: int,
    pm25: int = 0,
    pm10: int = 0,
    co2_ppm: int = 0,
    temp_x10: int = 0,
    humi_x10: int = 0,
    ver: int = ENV_TELEMETRY_VER,
) -> bytes:
    """打包 CMD_ENV_TELEMETRY (0x83) 12B 负载（主要用于单元测试与回环仿真）。"""
    st = int(status) & 0x0F
    out_pm25 = int(pm25) & 0xFFFF if (st & ENV_STATUS_PM_VALID) else 0
    out_pm10 = int(pm10) & 0xFFFF if (st & ENV_STATUS_PM_VALID) else 0
    out_co2 = int(co2_ppm) & 0xFFFF if (st & ENV_STATUS_CO2_VALID) else 0
    out_temp = max(-32768, min(32767, int(temp_x10))) if (st & ENV_STATUS_TRH_VALID) else 0
    out_humi = int(humi_x10) & 0xFFFF if (st & ENV_STATUS_TRH_VALID) else 0
    payload = struct.pack("<BBHHHhH", int(ver) & 0xFF, st, out_pm25, out_pm10, out_co2, out_temp, out_humi)
    return encode_frame(Cmd.ENV_TELEMETRY, seq, payload)


def parse_env_telemetry(payload: bytes) -> Optional[EnvTelemetry]:
    """解析 CMD_ENV_TELEMETRY (0x83) 固定 12B 小端负载（对齐 SSOT §4.2）。"""
    if len(payload) != 12:
        return None
    ver, status, pm25, pm10, co2_ppm, temp_x10, humi_x10 = struct.unpack("<BBHHHhH", payload)
    if ver != ENV_TELEMETRY_VER:
        return None
    pm_valid = bool(status & ENV_STATUS_PM_VALID)
    co2_valid = bool(status & ENV_STATUS_CO2_VALID)
    trh_valid = bool(status & ENV_STATUS_TRH_VALID)
    is_demo = bool(status & ENV_STATUS_DEMO)
    return EnvTelemetry(
        ver=ver,
        status=status,
        pm_valid=pm_valid,
        co2_valid=co2_valid,
        trh_valid=trh_valid,
        is_demo=is_demo,
        pm25=pm25 if pm_valid else None,
        pm10=pm10 if pm_valid else None,
        co2_ppm=co2_ppm if co2_valid else None,
        temp_c=round(temp_x10 / 10.0, 1) if trh_valid else None,
        humi_rh=round(humi_x10 / 10.0, 1) if trh_valid else None,
    )


def build_get_diag(seq: int, topic: int = 0) -> bytes:
    """请求设备上报诊断快照（topic=0 默认返回 IR_DIAG = 0x84，2=IR_PULSES，3=RTC_DIAG）。"""
    return encode_frame(Cmd.GET_DIAG, seq, bytes([int(topic) & 0xFF]))


def build_env_sync(
    seq: int,
    op: int,
    tier: int,
    session_id: int,
    batch_id: int = 0,
    ver: int = ENV_SYNC_VER,
) -> bytes:
    """打包 CMD_ENV_SYNC (0x0C) 8B 停等补传控制帧（<BBBBHH）。"""
    payload = struct.pack(
        "<BBBBHH",
        int(ver) & 0xFF,
        int(op) & 0xFF,
        int(tier) & 0xFF,
        0,
        int(session_id) & 0xFFFF,
        int(batch_id) & 0xFFFF,
    )
    return encode_frame(Cmd.ENV_SYNC, seq, payload)


def encode_env_backlog_record(
    ts2000: int,
    seq: int,
    pm25: int,
    pm10: int,
    co2_ppm: int,
    temp_x10: int,
    humi_x10: int,
    status: int,
    rec_flags: int,
) -> bytes:
    """编码单条 18B 离线环境记录（Little-Endian: <IHHHHhHBB）。"""
    return struct.pack(
        "<IHHHHhHBB",
        int(ts2000) & 0xFFFFFFFF,
        int(seq) & 0xFFFF,
        int(pm25) & 0xFFFF,
        int(pm10) & 0xFFFF,
        int(co2_ppm) & 0xFFFF,
        max(-32768, min(32767, int(temp_x10))),
        int(humi_x10) & 0xFFFF,
        int(status) & 0xFF,
        int(rec_flags) & 0xFF,
    )


def parse_env_backlog(payload: bytes) -> Optional[EnvBacklogResponse]:
    """严格解析 CMD_ENV_BACKLOG (0x87) 12B 头 + N*18B 记录（N <= 11）。"""
    if len(payload) < ENV_BACKLOG_HDR_SIZE:
        return None
    ver, msg_type, tier, cnt_flags, session_id, batch_id, end_seq, aux = struct.unpack_from(
        "<BBBBHHHH", payload, 0
    )
    if ver != ENV_SYNC_VER:
        return None
    if msg_type not in (EnvBacklogMsgType.DATA, EnvBacklogMsgType.END, EnvBacklogMsgType.ERR):
        return None
    if tier not in (EnvSyncTier.HOT, EnvSyncTier.COLD):
        return None
    if (cnt_flags & 0xC0) != 0:
        return None  # 保留位必须为 0

    count = cnt_flags & 0x0F
    has_more = bool(cnt_flags & ENV_BFLAG_HAS_MORE)
    overwritten = bool(cnt_flags & ENV_BFLAG_OVERWRITTEN)

    if count > ENV_BACKLOG_MAX_RECORDS:
        return None
    if msg_type == EnvBacklogMsgType.DATA and count == 0:
        return None
    if msg_type != EnvBacklogMsgType.DATA and count != 0:
        return None

    expected_len = ENV_BACKLOG_HDR_SIZE + count * ENV_BACKLOG_RECORD_SIZE
    if len(payload) != expected_len:
        return None

    records: List[EnvBacklogRecord] = []
    for i in range(count):
        off = ENV_BACKLOG_HDR_SIZE + i * ENV_BACKLOG_RECORD_SIZE
        ts2000, rseq, pm25, pm10, co2, temp_x10, humi_x10, status, rec_flags = struct.unpack_from(
            "<IHHHHhHBB", payload, off
        )
        if (rec_flags & 0xFC) != 0:
            return None  # 记录保留位必须为 0
        is_agg = bool(rec_flags & ENV_REC_FLAG_IS_AGG)
        # 校验层与聚合标志一致性：HOT=非聚合，COLD=聚合
        if (tier == EnvSyncTier.HOT and is_agg) or (tier == EnvSyncTier.COLD and not is_agg):
            return None

        pm_valid = bool(status & ENV_STATUS_PM_VALID)
        co2_valid = bool(status & ENV_STATUS_CO2_VALID)
        trh_valid = bool(status & ENV_STATUS_TRH_VALID)
        is_demo = bool(status & ENV_STATUS_DEMO)
        ts_valid = bool(rec_flags & ENV_REC_FLAG_TS_VALID)

        records.append(
            EnvBacklogRecord(
                ts2000=ts2000,
                seq=rseq,
                pm25=pm25 if pm_valid else None,
                pm10=pm10 if pm_valid else None,
                co2_ppm=co2 if co2_valid else None,
                temp_c=round(temp_x10 / 10.0, 1) if trh_valid else None,
                humi_rh=round(humi_x10 / 10.0, 1) if trh_valid else None,
                status=status,
                rec_flags=rec_flags,
                pm_valid=pm_valid,
                co2_valid=co2_valid,
                trh_valid=trh_valid,
                is_demo=is_demo,
                ts_valid=ts_valid,
                is_agg=is_agg,
            )
        )

    if msg_type == EnvBacklogMsgType.DATA and records[-1].seq != end_seq:
        return None

    return EnvBacklogResponse(
        ver=ver,
        msg_type=msg_type,
        tier=tier,
        has_more=has_more,
        overwritten=overwritten,
        session_id=session_id,
        batch_id=batch_id,
        end_seq=end_seq,
        aux=aux,
        records=records,
    )


def parse_mcu_status(payload: bytes) -> Optional[McuStatus]:
    """解析 CMD_MCU_STATUS (0x88) 16B 小端 STM32 单片机运行状态快照。"""
    if len(payload) < 16:
        return None
    ver, cpu_pct, ram_pct, flash_pct, page, rtc_flags, hot_cnt, cold_cnt, uptime_s, _resv = struct.unpack(
        "<BBBBBBHHIH", payload[:16]
    )
    if ver != 1:
        return None
    return McuStatus(
        ver=ver,
        cpu_pct=cpu_pct,
        ram_pct=ram_pct,
        flash_pct=flash_pct,
        page=page,
        rtc_source=rtc_flags & 0x7F,
        rtc_synced=bool(rtc_flags & 0x80),
        hot_count=hot_cnt,
        cold_count=cold_cnt,
        uptime_s=uptime_s,
    )


def parse_rtc_diag(payload: bytes) -> Optional[RtcDiag]:
    """解析 CMD_RTC_DIAG (0x86) 24B 小端板载 RTC 诊断快照。"""
    if len(payload) < 24:
        return None
    (
        source,
        ready,
        synced,
        dt_valid,
        dr1,
        dr2,
        bdcr,
        counter,
        year,
        month,
        day,
        weekday,
        hour,
        minute,
        second,
    ) = struct.unpack("<BBBBHHIIHBBBBBB", payload[:24])
    return RtcDiag(
        source=source,
        ready=bool(ready),
        synced=bool(synced),
        dt_valid=bool(dt_valid),
        dr1=dr1,
        dr2=dr2,
        bdcr=bdcr,
        counter=counter,
        year=year,
        month=month,
        day=day,
        weekday=weekday,
        hour=hour,
        minute=minute,
        second=second,
    )


def parse_ir_pulses(payload: bytes) -> List[tuple[bool, int]]:
    """解析 CMD_IR_PULSES (0x85)：返回 [(is_low, duration_us), ...]。"""
    if len(payload) < 1:
        return []
    cnt = payload[0]
    out: List[tuple[bool, int]] = []
    for i in range(cnt):
        off = 1 + i * 2
        if off + 2 > len(payload):
            break
        raw = struct.unpack_from("<H", payload, off)[0]
        is_low = bool(raw & 0x8000)
        dur_us = raw & 0x7FFF
        out.append((is_low, dur_us))
    return out


def parse_ir_diag(payload: bytes) -> Optional[IrDiag]:
    """解析 CMD_IR_DIAG (0x84) 50B 小端诊断快照。"""
    if len(payload) < 50:
        return None
    (
        page,
        pin_high,
        last_error,
        last_bits,
        edge_count,
        glitch_count,
        frame_count,
        repeat_count,
        error_count,
        last_raw_bits,
        last_leader_low_us,
        last_leader_hi_us,
        last_low_us,
        last_high_us,
        last_addr,
        last_cmd,
        last_key,
        is_repeat,
        has_event,
        last_edge_age_ms,
        last_err_age_ms,
    ) = struct.unpack("<BBBBIIIIIIHHHHHBBBBII", payload[:50])
    return IrDiag(
        page=page,
        pin_high=bool(pin_high),
        last_error=last_error,
        last_bits=last_bits,
        edge_count=edge_count,
        glitch_count=glitch_count,
        frame_count=frame_count,
        repeat_count=repeat_count,
        error_count=error_count,
        last_raw_bits=last_raw_bits,
        last_leader_low_us=last_leader_low_us,
        last_leader_hi_us=last_leader_hi_us,
        last_low_us=last_low_us,
        last_high_us=last_high_us,
        last_addr=last_addr,
        last_cmd=last_cmd,
        last_key=last_key,
        is_repeat=bool(is_repeat),
        has_event=bool(has_event),
        last_edge_age_ms=last_edge_age_ms,
        last_err_age_ms=last_err_age_ms,
    )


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
