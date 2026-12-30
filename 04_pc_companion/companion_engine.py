"""
桌面四季（Pocket Seasons）Windows 桌面伴侣后台通信与推送引擎。

复用现有 04_pc_companion 的全部核心能力：
  - 统一传输层：Wi-Fi 无线桥 (TCP/mTLS) 与 有线串口 (DTR=False & RTS=False 防误复位)
  - 严格 0x01 -> 0x82 握手门禁与热重载补推
  - 1Hz 系统监控 (0x05) + 4s Top5 进程 (0x07)
  - 变化触发 Windows 主音量/静音 + SMTC 媒体详情 (0x06)
  - 5s 天气 (0x08)、4s 日内行情 (0x09)、6s 年线行情 (0x0A)
  - 实时响应 0x81 DEV_EVENT 反向控音 (KEY0/KEY1)
  - 新增：解析 0x83 CMD_ENV_TELEMETRY 并持久化写入 EnvStore (SQLite WAL)
"""

from __future__ import annotations

import datetime
import threading
import time
from dataclasses import dataclass
from typing import Callable, Optional

import psutil
import serial

from app_config import AppConfig
from backfill_client import BackfillSummary, BackfillSyncClient
from data_feeds import MarketFeed, WeatherFeed
from env_store import EnvStore
from pc_monitor import (
    WindowsSmtcReader,
    WindowsVolumeController,
    _read_link_nonblocking,
    collect_top5_ram_apps,
    connect_tcp_transport,
    is_valid_dev_info,
    select_and_connect_port,
    should_resync_on_dev_info,
)
from protocol import (
    Cmd,
    DevEventType,
    DevInfo,
    EnvTelemetry,
    McuStatus,
    build_markets,
    build_markets_1y,
    build_media_detail,
    build_ram_top5,
    build_sys_stats,
    build_weather,
    parse_dev_event,
    parse_dev_info,
    parse_env_backlog,
    parse_env_telemetry,
    parse_mcu_status,
)
from transport import TlsConfig, TransportError


@dataclass
class ConnectionSnapshot:
    state: str = "disconnected"  # "connected" | "connecting" | "disconnected"
    mode: str = "wifi"
    endpoint: str = ""
    fw_version: str = "--"
    message: str = "等待连接..."


@dataclass
class PcStatusSnapshot:
    cpu_pct: int = 0
    ram_pct: int = 0
    rx_bps: int = 0
    tx_bps: int = 0
    vol_pct: int = 0
    muted: bool = False
    media_title: str = ""
    weather_summary: str = ""


class CompanionEngine:
    """后台守护线程驱动的 STM32 通信引擎，通过回调与 GUI 解耦。"""

    def __init__(
        self,
        config: AppConfig,
        store: EnvStore,
        on_connection: Optional[Callable[[ConnectionSnapshot], None]] = None,
        on_env: Optional[Callable[[EnvTelemetry, int], None]] = None,
        on_pc_status: Optional[Callable[[PcStatusSnapshot], None]] = None,
        on_mcu_status: Optional[Callable[[McuStatus], None]] = None,
        on_backfill: Optional[Callable[[BackfillSummary], None]] = None,
        on_log: Optional[Callable[[str], None]] = None,
    ) -> None:
        self._cfg_lock = threading.Lock()
        self._config = config
        self._store = store
        self._on_connection = on_connection
        self._on_env = on_env
        self._on_pc_status = on_pc_status
        self._on_mcu_status = on_mcu_status
        self._on_backfill = on_backfill
        self._on_log = on_log

        self._stop_evt = threading.Event()
        self._reconnect_evt = threading.Event()
        self._thread: Optional[threading.Thread] = None

        self._vol_ctrl = WindowsVolumeController()
        self._smtc = WindowsSmtcReader()
        self._weather_feed = WeatherFeed(city_override=config.city or None)
        self._market_feed = MarketFeed()

        self._conn_snap = ConnectionSnapshot(
            state="disconnected",
            mode=config.mode,
            endpoint=config.tcp_address if config.mode == "wifi" else (config.serial_port or "自动探测串口"),
            message="准备连接...",
        )

    def _emit_log(self, text: str) -> None:
        if self._on_log is not None:
            try:
                self._on_log(text)
            except Exception:
                pass

    def _emit_conn(self, state: str, mode: str, endpoint: str, fw_version: str, message: str) -> None:
        snap = ConnectionSnapshot(
            state=state,
            mode=mode,
            endpoint=endpoint,
            fw_version=fw_version,
            message=message,
        )
        self._conn_snap = snap
        if self._on_connection is not None:
            try:
                self._on_connection(snap)
            except Exception:
                pass

    def get_config(self) -> AppConfig:
        with self._cfg_lock:
            return AppConfig(**self._config.__dict__)

    def get_connection_snapshot(self) -> ConnectionSnapshot:
        return self._conn_snap

    def apply_config(self, new_cfg: AppConfig, reconnect: bool = True) -> None:
        old_city = self._config.city
        with self._cfg_lock:
            self._config = AppConfig(**new_cfg.__dict__)
        if new_cfg.city != old_city:
            try:
                self._weather_feed.close()
            except Exception:
                pass
            self._weather_feed = WeatherFeed(city_override=new_cfg.city or None)
        if reconnect:
            self.request_reconnect()

    def request_reconnect(self) -> None:
        self._reconnect_evt.set()

    def start(self) -> None:
        if self._thread is not None and self._thread.is_alive():
            return
        self._stop_evt.clear()
        self._thread = threading.Thread(target=self._run_loop, daemon=True, name="companion-engine")
        self._thread.start()

    def stop(self) -> None:
        self._stop_evt.set()
        self._reconnect_evt.set()
        if self._thread is not None and self._thread.is_alive():
            self._thread.join(timeout=3.0)
        self._smtc.close()
        self._weather_feed.close()
        self._market_feed.close()

    def _build_tls(self, cfg: AppConfig) -> TlsConfig:
        enabled = bool(cfg.tls_enabled or cfg.ca_file or cfg.cert_file)
        return TlsConfig(
            enabled=enabled,
            ca_file=cfg.ca_file or None,
            cert_file=cfg.cert_file or None,
            key_file=cfg.key_file or None,
            server_hostname=cfg.tls_server_name or None,
        )

    def _run_loop(self) -> None:
        psutil.cpu_percent(interval=None)
        prev_net = psutil.net_io_counters()
        prev_t = time.monotonic()
        seq = 0

        while not self._stop_evt.is_set():
            self._reconnect_evt.clear()
            cfg = self.get_config()
            target_ep = cfg.tcp_address if cfg.mode == "wifi" else (cfg.serial_port or "自动探测串口")
            self._emit_conn("connecting", cfg.mode, target_ep, "--", f"正在连接 {target_ep} ...")

            port_name = None
            link = None
            dev_info: Optional[DevInfo] = None
            parser = None

            try:
                if cfg.mode == "wifi":
                    tls_cfg = self._build_tls(cfg)
                    port_name, link, dev_info, seq, parser = connect_tcp_transport(
                        cfg.tcp_address,
                        tls_cfg,
                        seq,
                        connect_timeout=2.5,
                    )
                else:
                    port_name, link, dev_info, seq, parser = select_and_connect_port(
                        cfg.serial_port or None,
                        cfg.baudrate,
                        seq,
                    )
            except (TransportError, ValueError, serial.SerialException, OSError) as exc:
                self._emit_conn("disconnected", cfg.mode, target_ep, "--", f"连接失败：{exc}")
                self._emit_log(f"[WARN] 连接失败 ({exc})，2 秒后重试")
                self._wait_interruptible(2.0)
                continue

            if not port_name or link is None or dev_info is None or parser is None:
                self._emit_conn("disconnected", cfg.mode, target_ep, "--", "握手超时或未找到设备，2 秒后重试")
                self._wait_interruptible(2.0)
                continue

            fw_str = f"v{dev_info.fw_major}.{dev_info.fw_minor}.{dev_info.fw_patch}"
            self._emit_conn("connected", cfg.mode, port_name, fw_str, f"已连接 {port_name} (FW {fw_str})")
            self._emit_log(f"[OK] 握手成功 {port_name} | FW {fw_str} | LCD={dev_info.width}x{dev_info.height}")

            try:
                with link:
                    handshake_ts = time.monotonic()
                    last_media_tuple = None
                    last_media_push = 0.0
                    last_vol_poll = 0.0
                    vol_pct, muted = self._vol_ctrl.get_state()
                    last_weather_push = 0.0
                    last_market_push = 0.0
                    last_market_1y_push = 0.0
                    last_slow_sys_poll = 0.0
                    last_resync_ms = handshake_ts
                    cached_cpu_mhz = 0
                    cached_top5: list[tuple[str, int]] = []
                    next_sys_push = 0.0
                    backfill = BackfillSyncClient(self._store)
                    # 仅对支持离线补传的 FW (>= 2.9.6) 发起补传；旧固件自动跳过，不产生多余重试
                    fw_tuple = (dev_info.fw_major, dev_info.fw_minor, dev_info.fw_patch)
                    if fw_tuple >= (2, 9, 6):
                        backfill.start_sync(handshake_ts + 0.25)

                    while not self._stop_evt.is_set() and not self._reconnect_evt.is_set():
                        t_loop = time.monotonic()
                        vol_changed = False

                        # 1. 处理开发板上报帧（0x82 DEV_INFO / 0x81 控音 / 0x83 环境遥测）
                        rx_bytes = _read_link_nonblocking(link)
                        if rx_bytes:
                            for frame in parser.feed(rx_bytes):
                                if frame.cmd == Cmd.DEV_INFO:
                                    info = parse_dev_info(frame.payload)
                                    if is_valid_dev_info(info):
                                        now_rs = time.monotonic()
                                        if should_resync_on_dev_info(
                                            info, dev_info, handshake_ts, now_rs, last_resync_ms
                                        ):
                                            fw_str = f"v{info.fw_major}.{info.fw_minor}.{info.fw_patch}"
                                            self._emit_conn(
                                                "connected",
                                                cfg.mode,
                                                port_name,
                                                fw_str,
                                                f"设备复位重连 {port_name} (FW {fw_str})",
                                            )
                                            last_resync_ms = now_rs
                                            next_sys_push = 0.0
                                            last_slow_sys_poll = 0.0
                                            last_media_push = 0.0
                                            last_weather_push = 0.0
                                            last_market_push = 0.0
                                            last_market_1y_push = 0.0
                                            if (info.fw_major, info.fw_minor, info.fw_patch) >= (2, 9, 6):
                                                backfill.start_sync(now_rs + 0.25)
                                elif frame.cmd == Cmd.DEV_EVENT:
                                    evt = parse_dev_event(frame.payload)
                                    if evt:
                                        if evt.event_type == DevEventType.ROTATE_LEFT:
                                            v, m = self._vol_ctrl.adjust(-4)
                                            vol_changed = True
                                            self._emit_log(f"[KEY0] VOL- -> {v}% (muted={m})")
                                        elif evt.event_type == DevEventType.ROTATE_RIGHT:
                                            v, m = self._vol_ctrl.adjust(+4)
                                            vol_changed = True
                                            self._emit_log(f"[KEY1] VOL+ -> {v}% (muted={m})")
                                elif frame.cmd == Cmd.ENV_TELEMETRY:
                                    env = parse_env_telemetry(frame.payload)
                                    if env is not None:
                                        ts_now = int(time.time())
                                        self._store.insert_telemetry(env, ts=ts_now)
                                        if self._on_env is not None:
                                            try:
                                                self._on_env(env, ts_now)
                                            except Exception:
                                                pass
                                elif frame.cmd == Cmd.MCU_STATUS:
                                    mst = parse_mcu_status(frame.payload)
                                    if mst is not None and self._on_mcu_status is not None:
                                        try:
                                            self._on_mcu_status(mst)
                                        except Exception:
                                            pass
                                elif frame.cmd == Cmd.ENV_BACKLOG:
                                    bresp = parse_env_backlog(frame.payload)
                                    if bresp is not None:
                                        summary = backfill.on_response(bresp, now_mono=time.monotonic())
                                        if summary is not None:
                                            self._emit_log(
                                                f"[SYNC] ok={summary.ok} +{summary.inserted} dup={summary.duplicates} "
                                                f"skip={summary.skipped} ovw={summary.overwritten_batches} {summary.error}"
                                            )
                                            if self._on_backfill is not None:
                                                try:
                                                    self._on_backfill(summary)
                                                except Exception:
                                                    pass

                        # 1.5 非阻塞驱动停等离线补传发送（0x0C CMD_ENV_SYNC）
                        bf_frame, seq, bf_done = backfill.poll_tx(seq, now_mono=t_loop)
                        if bf_frame is not None:
                            link.write(bf_frame)
                        if bf_done is not None:
                            self._emit_log(f"[SYNC] 结束: ok={bf_done.ok} +{bf_done.inserted} {bf_done.error}")
                            if self._on_backfill is not None:
                                try:
                                    self._on_backfill(bf_done)
                                except Exception:
                                    pass

                        # 2. 按周期推送页面 2 系统指标 + Top5 进程
                        interval = max(0.2, float(cfg.interval_sec))
                        if t_loop >= next_sys_push:
                            next_sys_push = t_loop + interval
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
                            link.write(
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
                                link.write(build_ram_top5(seq=seq, entries=cached_top5))
                                seq = (seq + 1) & 0xFF

                            if self._on_pc_status is not None:
                                _, m_title, _, _, _ = self._smtc.get_snapshot()
                                ws = self._weather_feed.get_snapshot()
                                w_sum = f"{ws.city} {ws.temp_c}°C {ws.cond}" if ws.valid else f"{ws.city} --"
                                try:
                                    self._on_pc_status(
                                        PcStatusSnapshot(
                                            cpu_pct=cpu_pct,
                                            ram_pct=ram_pct,
                                            rx_bps=rx_bps,
                                            tx_bps=tx_bps,
                                            vol_pct=vol_pct,
                                            muted=muted,
                                            media_title=m_title or "Idle",
                                            weather_summary=w_sum,
                                        )
                                    )
                                except Exception:
                                    pass

                        # 3. 媒体与音量推送 (0x06)
                        now_m = time.monotonic()
                        if vol_changed or (now_m - last_vol_poll >= 0.12):
                            vol_pct, muted = self._vol_ctrl.get_state()
                            last_vol_poll = now_m
                        play_state, title, artist, album, source = self._smtc.get_snapshot()
                        cur_media = (play_state, vol_pct, muted, title, artist, album, source)
                        if vol_changed or cur_media != last_media_tuple or (now_m - last_media_push >= 1.5):
                            link.write(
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

                        # 4. 天气推送 (0x08, 每 5 秒)
                        if now_m - last_weather_push >= 5.0:
                            ws = self._weather_feed.get_snapshot()
                            dt_now = datetime.datetime.now()
                            link.write(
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

                        # 5. 日内金融行情 (0x09, 每 4 秒)
                        if now_m - last_market_push >= 4.0:
                            link.write(build_markets(seq=seq, items=self._market_feed.get_snapshot()))
                            seq = (seq + 1) & 0xFF
                            last_market_push = now_m

                        # 5.5 年线行情 (0x0A, 每 6 秒错峰)
                        if (now_m - last_market_1y_push >= 6.0) and (now_m - last_market_push >= 1.5):
                            link.write(build_markets_1y(seq=seq, items=self._market_feed.get_snapshot_1y()))
                            seq = (seq + 1) & 0xFF
                            last_market_1y_push = now_m

                        # 短步进等待，保持按键控音 ~30ms 响应
                        now_s = time.monotonic()
                        rem = min(next_sys_push - now_s, 0.03)
                        if rem > 0.001 and getattr(link, "in_waiting", 0) == 0:
                            time.sleep(rem)

            except (TransportError, serial.SerialException, OSError) as exc:
                self._emit_conn("disconnected", cfg.mode, target_ep, "--", f"链路断开：{exc}")
                self._emit_log(f"[DISC] 链路断开 ({exc})，2 秒后自动重连")
                self._wait_interruptible(2.0)

    def _wait_interruptible(self, seconds: float) -> None:
        deadline = time.monotonic() + seconds
        while not self._stop_evt.is_set() and not self._reconnect_evt.is_set():
            rem = deadline - time.monotonic()
            if rem <= 0:
                break
            time.sleep(min(0.1, rem))
