"""
Windows PC 双页桌面监控发送端（MiniSTM32 320x240 LCD）
  - 页面 1 (CMD_SYS_STATS = 0x05 + CMD_RAM_TOP5 = 0x07) : CPU 占用/主频 + 网卡上下行 + 内存总量与 Top5 进程 + 时钟
  - 页面 2 (CMD_MEDIA_DETAIL = 0x06) : Windows 系统主音量/静音状态 + SMTC 正在播放媒体详情（标题/歌手/专辑/来源）
  - 反向控音 (DEV_EVENT = 0x81)      : 响应页面 2 的 KEY0(VOL-) / KEY1(VOL+)，实时增减 Windows 系统主音量

用法示例：
  python pc_monitor.py                 # 自动探测 COM 口，1Hz 实时推送双页数据
  python pc_monitor.py --port COM3 -v  # 指定串口并打印日志
"""

from __future__ import annotations

import argparse
import asyncio
import ctypes
import datetime
import sys
import threading
import time
from typing import Optional

import psutil
import serial
from serial.tools import list_ports

from data_feeds import MarketFeed, WeatherFeed
from protocol import (
    Cmd,
    DevEventType,
    FrameParser,
    build_heartbeat,
    build_markets,
    build_markets_1y,
    build_media_detail,
    build_ram_top5,
    build_sys_stats,
    build_weather,
    parse_dev_event,
    parse_dev_info,
)
from transport import (
    ByteTransport,
    TcpTlsTransport,
    TlsConfig,
    TransportError,
    parse_host_port,
)

KNOWN_VIDS = (0x0483, 0x303A, 0x1A86)
VK_VOLUME_DOWN = 0xAE
VK_VOLUME_UP = 0xAF
KEYEVENTF_KEYUP = 0x0002


def send_volume_key(vk: int) -> None:
    try:
        u32 = ctypes.windll.user32
        u32.keybd_event(vk, 0, 0, 0)
        u32.keybd_event(vk, 0, KEYEVENTF_KEYUP, 0)
    except Exception:
        pass


class WindowsVolumeController:
    """使用 pycaw 读取并控制 Windows 系统主音量与静音状态。"""

    def __init__(self) -> None:
        self._endpoint = None
        self._fallback_vol = 50
        self._fallback_muted = False
        try:
            from ctypes import POINTER, cast
            from comtypes import CLSCTX_ALL
            from pycaw.pycaw import AudioUtilities, IAudioEndpointVolume

            devices = AudioUtilities.GetSpeakers()
            # 兼容新旧版本 pycaw
            if hasattr(devices, "EndpointVolume"):
                self._endpoint = devices.EndpointVolume
            else:
                interface = devices.Activate(IAudioEndpointVolume._iid_, CLSCTX_ALL, None)
                self._endpoint = cast(interface, POINTER(IAudioEndpointVolume))
        except Exception:
            self._endpoint = None

    @property
    def available(self) -> bool:
        return self._endpoint is not None

    def get_state(self) -> tuple[int, bool]:
        if self._endpoint is not None:
            try:
                scalar = float(self._endpoint.GetMasterVolumeLevelScalar())
                muted = bool(self._endpoint.GetMute())
                return max(0, min(100, int(round(scalar * 100)))), muted
            except Exception:
                pass
        return self._fallback_vol, self._fallback_muted

    def adjust(self, delta_pct: int) -> tuple[int, bool]:
        if self._endpoint is not None:
            try:
                cur, _ = self.get_state()
                nxt = max(0, min(100, cur + delta_pct))
                self._endpoint.SetMasterVolumeLevelScalar(nxt / 100.0, None)
                if delta_pct > 0:
                    self._endpoint.SetMute(0, None)
                return self.get_state()
            except Exception:
                pass
        send_volume_key(VK_VOLUME_UP if delta_pct > 0 else VK_VOLUME_DOWN)
        self._fallback_vol = max(0, min(100, self._fallback_vol + delta_pct))
        return self._fallback_vol, self._fallback_muted


class WindowsSmtcReader:
    """后台异步读取 Windows SMTC 正在播放的多媒体详细信息（歌名/歌手/专辑/来源应用/播放态）。"""

    def __init__(self) -> None:
        self._lock = threading.Lock()
        self._stop = threading.Event()
        self._play_state = 0  # 0=IDLE, 1=PLAYING, 2=PAUSED
        self._title = ""
        self._artist = ""
        self._album = ""
        self._source = ""
        self.available = False

        try:
            import winsdk.windows.media.control  # noqa: F401
            self.available = True
            threading.Thread(target=self._worker, daemon=True).start()
        except Exception:
            self.available = False

    def _worker(self) -> None:
        from winsdk.windows.media.control import (
            GlobalSystemMediaTransportControlsSessionManager as MediaManager,
            GlobalSystemMediaTransportControlsSessionPlaybackStatus as PlaybackStatus,
        )

        async def fetch_session(mgr) -> None:
            session = mgr.get_current_session()
            if session is None:
                with self._lock:
                    self._play_state = 0
                    self._title = ""
                    self._artist = ""
                    self._album = ""
                    self._source = ""
                return

            info = session.get_playback_info()
            props = await session.try_get_media_properties_async()
            st = info.playback_status
            if st == PlaybackStatus.PLAYING:
                play_state = 1
            elif st == PlaybackStatus.PAUSED:
                play_state = 2
            else:
                play_state = 0

            src_raw = (session.source_app_user_model_id or "").strip()
            # 简化过长的 UWP AppID，仅保留易读应用名
            if "!" in src_raw:
                src_raw = src_raw.split("!")[-1]
            if "\\" in src_raw:
                src_raw = src_raw.split("\\")[-1]

            with self._lock:
                self._play_state = play_state
                self._title = (props.title or "").strip()
                self._artist = (props.artist or "").strip()
                self._album = (props.album_title or "").strip()
                self._source = src_raw

        loop = asyncio.new_event_loop()
        asyncio.set_event_loop(loop)
        mgr = None
        while not self._stop.is_set():
            try:
                if mgr is None:
                    mgr = loop.run_until_complete(MediaManager.request_async())
                loop.run_until_complete(fetch_session(mgr))
            except Exception:
                mgr = None
            self._stop.wait(1.0)

    def get_snapshot(self) -> tuple[int, str, str, str, str]:
        with self._lock:
            return self._play_state, self._title, self._artist, self._album, self._source

    def close(self) -> None:
        self._stop.set()


EXPECTED_PROTO_VER = 1
EXPECTED_LCD_WIDTH = 320
EXPECTED_LCD_HEIGHT = 240
HANDSHAKE_TIMEOUT_S = 1.5
HANDSHAKE_RETRY_S = 0.4


def list_candidate_ports(explicit_port: Optional[str]) -> list[str]:
    if explicit_port:
        return [explicit_port]
    ports = list(list_ports.comports())
    candidates: list[str] = []
    seen: set[str] = set()
    for vid in KNOWN_VIDS:
        for p in ports:
            if p.vid == vid and p.device not in seen:
                candidates.append(p.device)
                seen.add(p.device)
    for p in ports:
        desc = (p.description or "").lower()
        if ("ch340" in desc or "stm32" in desc or "usb serial" in desc) and p.device not in seen:
            candidates.append(p.device)
            seen.add(p.device)
    return candidates


def find_target_port(explicit_port: Optional[str]) -> Optional[str]:
    candidates = list_candidate_ports(explicit_port)
    return candidates[0] if candidates else None


def is_valid_dev_info(info: Optional[DevInfo]) -> bool:
    if info is None:
        return False
    return (
        info.proto_ver == EXPECTED_PROTO_VER
        and info.width == EXPECTED_LCD_WIDTH
        and info.height == EXPECTED_LCD_HEIGHT
        and info.fw_major >= 1
    )


def _read_link_nonblocking(link) -> bytes:
    """统一读取 ByteTransport 或 pyserial Serial 的当前可读字节。"""
    if hasattr(link, "read_available"):
        return link.read_available()
    avail = getattr(link, "in_waiting", 0)
    if avail > 0:
        return bytes(link.read(avail))
    return b""


def perform_handshake(
    ser,
    seq: int,
    timeout_s: float = HANDSHAKE_TIMEOUT_S,
    retry_interval_s: float = HANDSHAKE_RETRY_S,
    clock=time.monotonic,
    sleep_fn=time.sleep,
) -> tuple[Optional[DevInfo], int, FrameParser]:
    """仅发送空负载探测心跳 0x01，等待合法 0x82 DEV_INFO；期间丢弃所有 0x81 控音事件。"""
    parser = FrameParser()
    deadline = clock() + timeout_s
    next_probe = 0.0

    while True:
        now = clock()
        if now >= next_probe:
            ser.write(build_heartbeat(seq, uptime_ms=None))
            seq = (seq + 1) & 0xFF
            next_probe = now + retry_interval_s

        raw = _read_link_nonblocking(ser)
        if raw:
            for frame in parser.feed(raw):
                if frame.cmd == Cmd.DEV_INFO:
                    info = parse_dev_info(frame.payload)
                    if is_valid_dev_info(info):
                        return info, seq, parser
                # 握手完成前丢弃 DEV_EVENT 等业务上报帧，且不缓存在握手后补执行

        if clock() >= deadline:
            return None, seq, parser
        sleep_fn(0.01)


def connect_tcp_transport(
    tcp_spec: str,
    tls: Optional[TlsConfig],
    seq: int,
    timeout_s: float = HANDSHAKE_TIMEOUT_S,
    retry_interval_s: float = HANDSHAKE_RETRY_S,
    connect_timeout: float = 3.0,
    clock=time.monotonic,
    sleep_fn=time.sleep,
) -> tuple[Optional[str], Optional[ByteTransport], Optional[DevInfo], int, Optional[FrameParser]]:
    """通过局域网 TCP / mTLS 连接无线桥并完成 0x01 -> 0x82 握手；失败绝不回退抢占串口。"""
    host, port = parse_host_port(tcp_spec)
    scheme = "tls" if (tls and tls.enabled) else "tcp"
    label = f"{scheme}://{host}:{port}"
    print(f"[PROBE] 正在连接无线桥 {label} ...", flush=True)
    link = TcpTlsTransport(host=host, port=port, tls=tls, connect_timeout=connect_timeout)
    try:
        info, seq, parser = perform_handshake(
            link,
            seq,
            timeout_s=timeout_s,
            retry_interval_s=retry_interval_s,
            clock=clock,
            sleep_fn=sleep_fn,
        )
    except Exception:
        link.close()
        raise
    if info is None:
        link.close()
        print(f"[ERR]   无线桥 {label} 握手超时或 DEV_INFO 校验失败（不回退串口）。", flush=True)
        return None, None, None, seq, None
    return label, link, info, seq, parser


def open_and_handshake(
    port_name: str,
    baud: int,
    seq: int,
    serial_factory=serial.Serial,
    timeout_s: float = HANDSHAKE_TIMEOUT_S,
    retry_interval_s: float = HANDSHAKE_RETRY_S,
    clock=time.monotonic,
    sleep_fn=time.sleep,
) -> tuple[Optional[serial.Serial], Optional[DevInfo], int, Optional[FrameParser]]:
    ser = serial_factory()
    ser.port = port_name
    ser.baudrate = baud
    ser.timeout = 0.02
    ser.write_timeout = 0.2
    # 正点原子 CH340 一键下载电路：DTR=False & RTS=False 保持 Q2 截止，绝不误复位
    ser.dtr = False
    ser.rts = False
    ser.open()

    try:
        info, seq, parser = perform_handshake(
            ser,
            seq,
            timeout_s=timeout_s,
            retry_interval_s=retry_interval_s,
            clock=clock,
            sleep_fn=sleep_fn,
        )
    except Exception:
        try:
            ser.close()
        except Exception:
            pass
        raise

    if info is None:
        try:
            ser.close()
        except Exception:
            pass
        return None, None, seq, None
    return ser, info, seq, parser


def select_and_connect_port(
    explicit_port: Optional[str],
    baud: int,
    seq: int,
    serial_factory=serial.Serial,
    timeout_s: float = HANDSHAKE_TIMEOUT_S,
    retry_interval_s: float = HANDSHAKE_RETRY_S,
    clock=time.monotonic,
    sleep_fn=time.sleep,
) -> tuple[Optional[str], Optional[serial.Serial], Optional[DevInfo], int, Optional[FrameParser]]:
    candidates = list_candidate_ports(explicit_port)
    for port_name in candidates:
        print(f"[PROBE] 正在探测握手 {port_name} @ {baud} ...", flush=True)
        try:
            ser, info, seq, parser = open_and_handshake(
                port_name,
                baud,
                seq,
                serial_factory=serial_factory,
                timeout_s=timeout_s,
                retry_interval_s=retry_interval_s,
                clock=clock,
                sleep_fn=sleep_fn,
            )
        except (serial.SerialException, OSError) as exc:
            print(f"[WARN]  {port_name} 打开/探测失败 ({exc})", flush=True)
            continue

        if ser is not None and info is not None and parser is not None:
            return port_name, ser, info, seq, parser

        if explicit_port:
            print(
                f"[ERR]   指定端口 {port_name} 握手超时或 DEV_INFO 校验失败，不切换其他端口。",
                flush=True,
            )
            return None, None, None, seq, None
        print(f"[SKIP]  {port_name} 未返回合法 0x82 DEV_INFO，关闭并继续探测。", flush=True)

    return None, None, None, seq, None


def should_resync_on_dev_info(
    info: Optional[DevInfo],
    handshake_info: DevInfo,
    handshake_time: float,
    now: float,
    last_resync_time: float,
    duplicate_guard_s: float = 2.0,
) -> bool:
    """已连接状态下仅对合法 DEV_INFO 判定是否需要补推；紧随握手或重复回报不重复补推。"""
    if not is_valid_dev_info(info):
        return False
    if info == handshake_info and (now - handshake_time) < duplicate_guard_s:
        return False
    if (now - last_resync_time) < duplicate_guard_s:
        return False
    return True


def fmt_bps(bps: float) -> str:
    if bps >= 1024 * 1024:
        return f"{bps / (1024 * 1024):5.1f} MB/s"
    return f"{bps / 1024:5.1f} KB/s"


def collect_top5_ram_apps() -> list[tuple[str, int]]:
    """按进程名聚合（合并同名多进程如 chrome/Code）并返回内存占用前 5 名 (name, rss_mb)。"""
    totals: dict[str, int] = {}
    display_names: dict[str, str] = {}
    for proc in psutil.process_iter(["name", "memory_info"]):
        try:
            name = (proc.info.get("name") or "").strip()
            mi = proc.info.get("memory_info")
            if not name or mi is None or mi.rss <= 0:
                continue
            low = name.lower()
            if low in ("system idle process", "memory compression", "memcompression", "svchost.exe", "svchost"):
                continue
            base = name[:-4] if low.endswith(".exe") else name
            key = base.lower()
            totals[key] = totals.get(key, 0) + int(mi.rss)
            if key not in display_names:
                display_names[key] = base
        except (psutil.NoSuchProcess, psutil.AccessDenied, psutil.ZombieProcess):
            continue

    ranked = sorted(totals.items(), key=lambda kv: kv[1], reverse=True)[:5]
    return [(display_names[k], max(1, v // (1024 * 1024))) for k, v in ranked]


def run_monitor(args: argparse.Namespace) -> int:
    vol_ctrl = WindowsVolumeController()
    smtc = WindowsSmtcReader()
    weather_feed = WeatherFeed(city_override=args.city)
    market_feed = MarketFeed()

    print("=== Windows PC Multi-Page Monitor -> MiniSTM32 (320x240) ===")
    print(f"  Volume Backend   : {'pycaw (Windows Master)' if vol_ctrl.available else 'fallback (VK media keys)'}")
    print(f"  Media Backend    : {'winsdk (Windows SMTC)' if smtc.available else 'unavailable'}")
    print(f"  Weather / Market : Enabled (Open-Meteo/wttr + A50/QQQ/DJI/BTC/ETH/USDCNY)")
    print(f"  Refresh Interval : {args.interval:.2f}s ({1.0 / args.interval:.1f} Hz)")
    print("  Press Ctrl+C to stop.\n")

    psutil.cpu_percent(interval=None)
    prev_net = psutil.net_io_counters()
    prev_t = time.monotonic()
    seq = 0

    tls_cfg = TlsConfig(
        enabled=bool(getattr(args, "tls", False) or getattr(args, "ca", None) or getattr(args, "cert", None)),
        ca_file=getattr(args, "ca", None),
        cert_file=getattr(args, "cert", None),
        key_file=getattr(args, "key", None),
        server_hostname=getattr(args, "tls_server_name", None),
    )

    try:
        while True:
            try:
                if getattr(args, "tcp", None):
                    port_name, ser, dev_info, seq, parser = connect_tcp_transport(
                        args.tcp,
                        tls_cfg,
                        seq,
                    )
                else:
                    port_name, ser, dev_info, seq, parser = select_and_connect_port(
                        args.port,
                        args.baud,
                        seq,
                    )
            except (TransportError, ValueError, serial.SerialException, OSError) as exc:
                print(f"[WARN]  连接失败 ({exc})，2 秒后重试...", flush=True)
                time.sleep(2.0)
                continue

            if not port_name or ser is None or dev_info is None or parser is None:
                if getattr(args, "tcp", None):
                    print(f"[WAIT] 无线桥 {args.tcp} 未通过握手，2 秒后重试（不回退串口）...", flush=True)
                elif args.port:
                    print(f"[WAIT] 指定端口 {args.port} 未通过握手，2 秒后重试...", flush=True)
                else:
                    print("[WAIT] 未发现通过握手的 STM32 设备，2 秒后重试...", flush=True)
                time.sleep(2.0)
                continue

            try:
                with ser:
                    handshake_ts = time.monotonic()
                    last_media_tuple = None
                    last_media_push = 0.0
                    last_vol_poll = 0.0
                    vol_pct, muted = vol_ctrl.get_state()
                    last_weather_push = 0.0
                    last_market_push = 0.0
                    last_market_1y_push = 0.0
                    last_slow_sys_poll = 0.0
                    last_resync_ms = handshake_ts
                    cached_cpu_mhz = 0
                    cached_top5: list[tuple[str, int]] = []
                    next_sys_push = 0.0
                    print(
                        f"[OK]   握手成功 {port_name} | "
                        f"FW v{dev_info.fw_major}.{dev_info.fw_minor}.{dev_info.fw_patch} "
                        f"| LCD={dev_info.width}x{dev_info.height}，开始多页实时推送。",
                        flush=True,
                    )

                    while True:
                        t_loop = time.monotonic()
                        vol_changed = False

                        # 1. 处理开发板上报帧（DEV_INFO + 页面 2 按键控音 DEV_EVENT）
                        rx_bytes = _read_link_nonblocking(ser)
                        if rx_bytes:
                            for frame in parser.feed(rx_bytes):
                                if frame.cmd == Cmd.DEV_INFO:
                                    info = parse_dev_info(frame.payload)
                                    if is_valid_dev_info(info):
                                        now_rs = time.monotonic()
                                        if should_resync_on_dev_info(
                                            info, dev_info, handshake_ts, now_rs, last_resync_ms
                                        ):
                                            print(
                                                f"[DEV_INFO] FW v{info.fw_major}.{info.fw_minor}.{info.fw_patch} "
                                                f"| LCD={info.width}x{info.height} (触发全页补推)",
                                                flush=True,
                                            )
                                            last_resync_ms = now_rs
                                            next_sys_push = 0.0
                                            last_slow_sys_poll = 0.0
                                            last_media_push = 0.0
                                            last_weather_push = 0.0
                                            last_market_push = 0.0
                                            last_market_1y_push = 0.0
                                elif frame.cmd == Cmd.DEV_EVENT:
                                    evt = parse_dev_event(frame.payload)
                                    if evt:
                                        if evt.event_type == DevEventType.ROTATE_LEFT:
                                            v, m = vol_ctrl.adjust(-4)
                                            vol_changed = True
                                            print(f"[KEY0] VOL- -> {v}% (muted={m})", flush=True)
                                        elif evt.event_type == DevEventType.ROTATE_RIGHT:
                                            v, m = vol_ctrl.adjust(+4)
                                            vol_changed = True
                                            print(f"[KEY1] VOL+ -> {v}% (muted={m})", flush=True)

                        # 2. 按严格 1s 周期采集并推送页面 1：CPU / 网络 / 内存（Top5 进程与主频每 4s 刷新以降低 CPU 开销）
                        if t_loop >= next_sys_push:
                            next_sys_push = t_loop + args.interval
                            cpu_pct = int(round(psutil.cpu_percent(interval=None)))
                            refresh_slow = (last_slow_sys_poll == 0.0) or ((t_loop - last_slow_sys_poll) >= 4.0)
                            if refresh_slow:
                                freq = psutil.cpu_freq()
                                cached_cpu_mhz = int(round(freq.current)) if freq and freq.current else 0
                                cached_top5 = collect_top5_ram_apps()
                                last_slow_sys_poll = t_loop

                            vm = psutil.virtual_memory()
                            ram_pct = int(round(vm.percent))
                            ram_used_mb = int(vm.used // (1024 * 1024))
                            ram_total_mb = int(vm.total // (1024 * 1024))

                            cur_net = psutil.net_io_counters()
                            now_t = time.monotonic()
                            dt = max(0.05, now_t - prev_t)
                            rx_bps = max(0, int((cur_net.bytes_recv - prev_net.bytes_recv) / dt))
                            tx_bps = max(0, int((cur_net.bytes_sent - prev_net.bytes_sent) / dt))
                            prev_net = cur_net
                            prev_t = now_t

                            now_dt = datetime.datetime.now()
                            ser.write(
                                build_sys_stats(
                                    seq=seq,
                                    cpu_pct=cpu_pct,
                                    ram_pct=ram_pct,
                                    cpu_mhz=cached_cpu_mhz,
                                    ram_used_mb=ram_used_mb,
                                    ram_total_mb=ram_total_mb,
                                    net_rx_bps=rx_bps,
                                    net_tx_bps=tx_bps,
                                    hour=now_dt.hour,
                                    minute=now_dt.minute,
                                    second=now_dt.second,
                                )
                            )
                            seq = (seq + 1) & 0xFF
                            if refresh_slow:
                                time.sleep(0.012)
                                ser.write(build_ram_top5(seq=seq, entries=cached_top5))
                                seq = (seq + 1) & 0xFF

                            if args.verbose:
                                top1 = f"{cached_top5[0][0]}:{cached_top5[0][1]}M" if cached_top5 else "-"
                                _, title_v, _, _, _ = smtc.get_snapshot()
                                print(
                                    f"[{now_dt.strftime('%H:%M:%S')}] "
                                    f"CPU {cpu_pct:3d}% | RAM {ram_pct:3d}% ({top1}) | "
                                    f"DN {fmt_bps(rx_bps)} | VOL {vol_pct:3d}%{'(M)' if muted else ''} | "
                                    f"MEDIA={title_v or 'Idle'}",
                                    flush=True,
                                )

                        # 3. 采集并推送页面 2：音量 / 静音 / 正在播放多媒体详情
                        now_m = time.monotonic()
                        if vol_changed or (now_m - last_vol_poll >= 0.12):
                            vol_pct, muted = vol_ctrl.get_state()
                            last_vol_poll = now_m
                        play_state, title, artist, album, source = smtc.get_snapshot()
                        cur_media = (play_state, vol_pct, muted, title, artist, album, source)
                        if vol_changed or cur_media != last_media_tuple or (now_m - last_media_push >= 1.5):
                            ser.write(
                                build_media_detail(
                                    seq=seq,
                                    play_state=play_state,
                                    vol_pct=vol_pct,
                                    muted=muted,
                                    title=title,
                                    artist=artist,
                                    album=album,
                                    source=source,
                                )
                            )
                            seq = (seq + 1) & 0xFF
                            last_media_tuple = cur_media
                            last_media_push = now_m

                        # 4. 推送页面 4：日期与实时天气（每 5 秒推送一次）
                        if now_m - last_weather_push >= 5.0:
                            ws = weather_feed.get_snapshot()
                            dt_now = datetime.datetime.now()
                            ser.write(
                                build_weather(
                                    seq=seq,
                                    year=dt_now.year,
                                    month=dt_now.month,
                                    day=dt_now.day,
                                    weekday=dt_now.weekday(),
                                    weather_code=ws.weather_code,
                                    temp_c=ws.temp_c,
                                    feels_c=ws.feels_c,
                                    temp_min_c=ws.temp_min_c,
                                    temp_max_c=ws.temp_max_c,
                                    humidity=ws.humidity,
                                    wind_kmh=ws.wind_kmh,
                                    city=ws.city,
                                    cond=ws.cond,
                                    valid=ws.valid,
                                )
                            )
                            seq = (seq + 1) & 0xFF
                            last_weather_push = now_m

                        # 5. 推送页面 5：6 标的日内金融行情（每 4 秒推送一次）
                        if now_m - last_market_push >= 4.0:
                            mkt_items = market_feed.get_snapshot()
                            ser.write(build_markets(seq=seq, items=mkt_items))
                            seq = (seq + 1) & 0xFF
                            last_market_push = now_m

                        # 5.5 推送页面 5：6 标的近 1 年年线行情（与日内错峰，每 6 秒推送一次）
                        if (now_m - last_market_1y_push >= 6.0) and (now_m - last_market_push >= 1.5):
                            mkt_1y = market_feed.get_snapshot_1y()
                            ser.write(build_markets_1y(seq=seq, items=mkt_1y))
                            seq = (seq + 1) & 0xFF
                            last_market_1y_push = now_m

                        # 短步进等待，保证按键控音响应极快（~30ms）
                        now_s = time.monotonic()
                        rem = min(next_sys_push - now_s, 0.03)
                        if rem > 0.001 and getattr(ser, "in_waiting", 0) == 0:
                            time.sleep(rem)

            except (TransportError, serial.SerialException, OSError) as exc:
                print(f"[DISC] 链路断开 ({exc})，2 秒后自动重连...", flush=True)
                time.sleep(2.0)
    except KeyboardInterrupt:
        print("\n[EXIT] 已停止 Windows PC 双页监控发送端。")
    finally:
        smtc.close()
        weather_feed.close()
        market_feed.close()
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="Windows PC Multi-Page Monitor -> MiniSTM32")
    ap.add_argument("--port", type=str, default=None, help="指定串口号（默认自动探测）")
    ap.add_argument("--baud", type=int, default=115200, help="串口波特率（默认 115200）")
    ap.add_argument("--tcp", type=str, default=None, help="局域网无线桥地址 HOST:PORT（如 192.168.1.88:9527）")
    ap.add_argument("--tls", action="store_true", help="对 --tcp 启用 TLS 加密（传入 --ca/--cert 时自动启用）")
    ap.add_argument("--ca", type=str, default=None, help="验证 ESP32-C3 服务端证书的 CA PEM 路径")
    ap.add_argument("--cert", type=str, default=None, help="PC 伴侣 mTLS 客户端证书 PEM 路径")
    ap.add_argument("--key", type=str, default=None, help="PC 伴侣 mTLS 客户端私钥 PEM 路径")
    ap.add_argument("--tls-server-name", type=str, default=None, help="可选 TLS 服务端证书 CN/SAN 名称")
    ap.add_argument("--interval", type=float, default=1.0, help="系统指标推送周期秒数（默认 1.0s）")
    ap.add_argument("--city", type=str, default=None, help="覆盖天气城市名或显式坐标 lat,lon（默认按 IP 自动定位）")
    ap.add_argument("-v", "--verbose", action="store_true", help="终端打印实时状态")
    return run_monitor(ap.parse_args())


if __name__ == "__main__":
    sys.exit(main())
