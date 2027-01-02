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

from collections import deque
import datetime
import sqlite3
import threading
import time
from dataclasses import dataclass
from typing import Callable, Optional

import psutil
import serial

from app_config import AppConfig
from backfill_client import BackfillSummary, BackfillSyncClient, PendingBackfillCommit
from data_feeds import MarketFeed, WeatherFeed
from env_store import BackfillInsertStats, EnvStore
from pc_monitor import (
    WindowsSmtcReader,
    WindowsVolumeController,
    _read_link_nonblocking,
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
    build_weather,
    parse_dev_event,
    parse_dev_info,
    parse_env_backlog,
    parse_env_telemetry,
    parse_mcu_status,
)
from sys_slow_collector import SlowSysCollector, SysPushSession
from transport import TlsConfig, TransportError


@dataclass
class ConnectionSnapshot:
    state: str = "disconnected"  # "connected" | "connecting" | "disconnected" | "stopped"
    mode: str = "wifi"
    endpoint: str = ""
    fw_version: str = "--"
    message: str = "等待连接..."
    conn_gen: int = 0
    last_error: str = ""
    last_connected_ts: float = 0.0
    next_retry_sec: float = 0.0
    tls_mode: str = "plain"  # "plain" | "tls" | "mtls" | "serial"


@dataclass
class StorageStatusSnapshot:
    healthy: bool = True
    unsaved_count: int = 0
    dropped_count: int = 0
    pending_live: int = 0
    pending_backfill: int = 0
    last_error: str = ""
    retryable: bool = True
    last_saved_ts: Optional[int] = None


@dataclass
class BackfillCommitResult:
    conn_gen: int
    session_id: int
    tier: int
    batch_id: int
    stats: Optional[BackfillInsertStats]
    error: Optional[str] = None


class StorageWriteWorker:
    """独立有界异步写线程：隔离 SQLite 写入阻塞与失败，为补传批次保留独立容量。"""

    def __init__(
        self,
        store: EnvStore,
        max_live_queue: int = 64,
        max_backfill_queue: int = 16,
        on_status: Optional[Callable[[StorageStatusSnapshot], None]] = None,
        on_committed: Optional[Callable[[str], None]] = None,
        on_log: Optional[Callable[[str], None]] = None,
    ) -> None:
        self._store = store
        self._max_live_queue = max(1, int(max_live_queue))
        self._max_backfill_queue = max(1, int(max_backfill_queue))
        self._on_status = on_status
        self._on_committed = on_committed
        self._on_log = on_log

        self._cond = threading.Condition()
        self._live_q: deque[tuple[EnvTelemetry, int]] = deque()
        self._backfill_q: deque[tuple[int, PendingBackfillCommit]] = deque()
        self._results: deque[BackfillCommitResult] = deque()
        self._stop = False
        self._thread: Optional[threading.Thread] = None

        self._healthy = True
        self._unsaved_count = 0
        self._dropped_count = 0
        self._last_error = ""
        self._last_saved_ts: Optional[int] = None
        self._last_warn_mono = 0.0
        self._last_warn_msg = ""

    def start(self) -> None:
        with self._cond:
            if self._thread is not None and self._thread.is_alive():
                return
            self._stop = False
            self._thread = threading.Thread(
                target=self._run,
                daemon=True,
                name="env-storage-writer",
            )
            self._thread.start()

    def stop(self, timeout: float = 3.0) -> bool:
        with self._cond:
            self._stop = True
            self._cond.notify_all()
            th = self._thread
        if th is not None and th.is_alive():
            th.join(timeout=timeout)
        return th is None or not th.is_alive()

    def is_alive(self) -> bool:
        th = self._thread
        return th is not None and th.is_alive()

    def get_status(self) -> StorageStatusSnapshot:
        with self._cond:
            return self._snapshot_locked()

    def _snapshot_locked(self) -> StorageStatusSnapshot:
        return StorageStatusSnapshot(
            healthy=self._healthy,
            unsaved_count=self._unsaved_count,
            dropped_count=self._dropped_count,
            pending_live=len(self._live_q),
            pending_backfill=len(self._backfill_q),
            last_error=self._last_error,
            retryable=True,
            last_saved_ts=self._last_saved_ts,
        )

    def _emit_status(self, snap: StorageStatusSnapshot) -> None:
        if self._on_status is not None:
            try:
                self._on_status(snap)
            except Exception:
                pass

    def _emit_log(self, msg: str) -> None:
        if self._on_log is not None:
            try:
                self._on_log(msg)
            except Exception:
                pass

    def _emit_committed(self, kind: str) -> None:
        if self._on_committed is not None:
            try:
                self._on_committed(kind)
            except Exception:
                pass

    def enqueue_live(self, env: EnvTelemetry, ts: int) -> bool:
        """入队实时 0x83 采样；正常跳过 DEMO 或全无效帧不报写入失败。"""
        if env.is_demo:
            return False
        if not (env.co2_valid or env.trh_valid or env.pm_valid):
            return False

        emit_snap: Optional[StorageStatusSnapshot] = None
        warn_msg: Optional[str] = None
        with self._cond:
            if self._stop:
                return False
            if len(self._live_q) >= self._max_live_queue:
                # 队列满：丢弃最旧未落盘实时采样并显式报告丢弃，保留补传队列独立容量
                self._live_q.popleft()
                self._dropped_count += 1
                self._unsaved_count += 1
                self._healthy = False
                self._last_error = f"写入队列已满（累计丢弃 {self._dropped_count} 条实时采样）"
                now = time.monotonic()
                if (now - self._last_warn_mono) >= 1.0 or self._last_warn_msg != "queue_full":
                    self._last_warn_mono = now
                    self._last_warn_msg = "queue_full"
                    emit_snap = self._snapshot_locked()
                    warn_msg = f"[STORAGE] {self._last_error}"
            self._live_q.append((env, ts))
            self._cond.notify()

        if warn_msg:
            self._emit_log(warn_msg)
        if emit_snap is not None:
            self._emit_status(emit_snap)
        return True

    def enqueue_backfill(self, conn_gen: int, item: PendingBackfillCommit) -> bool:
        """为补传批次保留独立容量队列，优先于实时采样提交。"""
        with self._cond:
            if self._stop:
                return False
            if len(self._backfill_q) >= self._max_backfill_queue:
                self._results.append(
                    BackfillCommitResult(
                        conn_gen=conn_gen,
                        session_id=item.session_id,
                        tier=item.tier,
                        batch_id=item.batch_id,
                        stats=None,
                        error="backfill write queue full",
                    )
                )
                return False
            self._backfill_q.append((conn_gen, item))
            self._cond.notify()
        return True

    def drain_backfill_results(self) -> list[BackfillCommitResult]:
        out: list[BackfillCommitResult] = []
        with self._cond:
            while self._results:
                out.append(self._results.popleft())
        return out

    def _run(self) -> None:
        while True:
            task_kind = ""
            live_item: Optional[tuple[EnvTelemetry, int]] = None
            bf_item: Optional[tuple[int, PendingBackfillCommit]] = None

            with self._cond:
                while not self._stop and not self._backfill_q and not self._live_q:
                    self._cond.wait(timeout=0.2)
                if self._backfill_q:
                    task_kind = "backfill"
                    bf_item = self._backfill_q.popleft()
                elif self._live_q:
                    task_kind = "live"
                    live_item = self._live_q.popleft()
                elif self._stop:
                    break

            if task_kind == "live" and live_item is not None:
                env, ts = live_item
                try:
                    written = self._store.insert_telemetry(env, ts=ts)
                    emit_snap = None
                    with self._cond:
                        was_unhealthy = not self._healthy
                        if written:
                            self._last_saved_ts = ts
                        self._healthy = True
                        self._last_error = ""
                        if was_unhealthy:
                            emit_snap = self._snapshot_locked()
                    if emit_snap is not None:
                        self._emit_log("[STORAGE] 数据库写入已恢复正常")
                        self._emit_status(emit_snap)
                    if written:
                        self._emit_committed("live")
                except (sqlite3.Error, OSError, Exception) as exc:
                    err_text = str(exc) or exc.__class__.__name__
                    emit_snap = None
                    log_text = None
                    with self._cond:
                        was_healthy = self._healthy
                        self._healthy = False
                        self._unsaved_count += 1
                        self._last_error = err_text
                        now = time.monotonic()
                        if (
                            was_healthy
                            or err_text != self._last_warn_msg
                            or (now - self._last_warn_mono) >= 1.5
                        ):
                            self._last_warn_mono = now
                            self._last_warn_msg = err_text
                            emit_snap = self._snapshot_locked()
                            log_text = (
                                f"[STORAGE] 实时采样写入失败（未保存 {self._unsaved_count} 条，将自动重试新帧）：{err_text}"
                            )
                    if log_text:
                        self._emit_log(log_text)
                    if emit_snap is not None:
                        self._emit_status(emit_snap)

            elif task_kind == "backfill" and bf_item is not None:
                conn_gen, pending = bf_item
                try:
                    stats = self._store.insert_backlog_batch(
                        tier=pending.tier,
                        records=pending.records,
                        tz_offset_sec=pending.tz_offset_sec,
                        now_ts=pending.now_unix,
                    )
                    emit_snap = None
                    with self._cond:
                        was_unhealthy = not self._healthy
                        self._healthy = True
                        self._last_error = ""
                        self._results.append(
                            BackfillCommitResult(
                                conn_gen=conn_gen,
                                session_id=pending.session_id,
                                tier=pending.tier,
                                batch_id=pending.batch_id,
                                stats=stats,
                                error=None,
                            )
                        )
                        if was_unhealthy:
                            emit_snap = self._snapshot_locked()
                    if emit_snap is not None:
                        self._emit_status(emit_snap)
                    if stats.inserted > 0:
                        self._emit_committed("backfill")
                except (sqlite3.Error, OSError, Exception) as exc:
                    err_text = str(exc) or exc.__class__.__name__
                    emit_snap = None
                    with self._cond:
                        self._healthy = False
                        self._last_error = err_text
                        self._results.append(
                            BackfillCommitResult(
                                conn_gen=conn_gen,
                                session_id=pending.session_id,
                                tier=pending.tier,
                                batch_id=pending.batch_id,
                                stats=None,
                                error=err_text,
                            )
                        )
                        emit_snap = self._snapshot_locked()
                    self._emit_log(f"[STORAGE] 补传批次提交失败（不发 ACK）：{err_text}")
                    self._emit_status(emit_snap)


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
        on_storage_status: Optional[Callable[[StorageStatusSnapshot], None]] = None,
        on_data_committed: Optional[Callable[[str], None]] = None,
        on_log: Optional[Callable[[str], None]] = None,
        slow_collector: Optional[SlowSysCollector] = None,
        clock: Callable[[], float] = time.monotonic,
        sleep_fn: Callable[[float], None] = time.sleep,
        max_live_write_queue: int = 64,
    ) -> None:
        self._cfg_lock = threading.Lock()
        self._config = config
        self._store = store
        self._on_connection = on_connection
        self._on_env = on_env
        self._on_pc_status = on_pc_status
        self._on_mcu_status = on_mcu_status
        self._on_backfill = on_backfill
        self._on_storage_status = on_storage_status
        self._on_data_committed = on_data_committed
        self._on_log = on_log
        self._clock = clock
        self._sleep_fn = sleep_fn

        self._stop_evt = threading.Event()
        self._reconnect_evt = threading.Event()
        self._thread: Optional[threading.Thread] = None
        self._conn_gen = 0
        self._last_connected_ts = 0.0
        self._backfill_next_sid = 1

        self._vol_ctrl = WindowsVolumeController()
        self._smtc = WindowsSmtcReader()
        self._weather_feed = WeatherFeed(city_override=config.city or None)
        self._market_feed = MarketFeed()
        self._slow_collector = slow_collector or SlowSysCollector(
            interval_sec=4.0,
            on_error=self._emit_log,
            clock=self._clock,
        )
        self._storage_worker = StorageWriteWorker(
            store=store,
            max_live_queue=max_live_write_queue,
            on_status=self._emit_storage_status,
            on_committed=self._emit_data_committed,
            on_log=self._emit_log,
        )

        self._conn_snap = ConnectionSnapshot(
            state="disconnected",
            mode=config.mode,
            endpoint=config.tcp_address if config.mode == "wifi" else (config.serial_port or "自动探测串口"),
            message="准备连接...",
            tls_mode=self._resolve_tls_mode(config),
        )

    @staticmethod
    def _resolve_tls_mode(cfg: AppConfig) -> str:
        if cfg.mode != "wifi":
            return "serial"
        if cfg.cert_file:
            return "mtls"
        if cfg.tls_enabled or cfg.ca_file:
            return "tls"
        return "plain"

    def _alloc_backfill_session_id(self) -> int:
        sid = self._backfill_next_sid
        self._backfill_next_sid = 1 if sid >= 0xFFFF else (sid + 1)
        return sid

    def _emit_log(self, text: str) -> None:
        if self._on_log is not None:
            try:
                self._on_log(text)
            except Exception:
                pass

    def _emit_storage_status(self, snap: StorageStatusSnapshot) -> None:
        if self._on_storage_status is not None:
            try:
                self._on_storage_status(snap)
            except Exception:
                pass

    def _emit_data_committed(self, kind: str) -> None:
        if self._on_data_committed is not None:
            try:
                self._on_data_committed(kind)
            except Exception:
                pass

    def _emit_conn(
        self,
        state: str,
        mode: str,
        endpoint: str,
        fw_version: str,
        message: str,
        *,
        last_error: str = "",
        next_retry_sec: float = 0.0,
        tls_mode: str = "",
    ) -> None:
        if state == "connected":
            self._last_connected_ts = time.time()
        snap = ConnectionSnapshot(
            state=state,
            mode=mode,
            endpoint=endpoint,
            fw_version=fw_version,
            message=message,
            conn_gen=self._conn_gen,
            last_error=last_error,
            last_connected_ts=self._last_connected_ts,
            next_retry_sec=next_retry_sec,
            tls_mode=tls_mode or self._resolve_tls_mode(self.get_config()),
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

    def get_storage_status(self) -> StorageStatusSnapshot:
        return self._storage_worker.get_status()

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
        self._storage_worker.start()
        self._slow_collector.start()
        self._thread = threading.Thread(target=self._run_loop, daemon=True, name="companion-engine")
        self._thread.start()

    def is_running(self) -> bool:
        comm_alive = self._thread is not None and self._thread.is_alive()
        return comm_alive or self._storage_worker.is_alive()

    def stop(self, timeout: float = 3.0) -> bool:
        """停止通信线程与写线程；仅在两者均退出后返回 True，供调用方决定是否安全关库。"""
        self._stop_evt.set()
        self._reconnect_evt.set()
        comm_stopped = True
        if self._thread is not None and self._thread.is_alive():
            self._thread.join(timeout=timeout)
            comm_stopped = not self._thread.is_alive()
        writer_stopped = self._storage_worker.stop(timeout=timeout)
        self._slow_collector.stop(timeout=2.0)
        self._smtc.close()
        self._weather_feed.close()
        self._market_feed.close()
        return comm_stopped and writer_stopped

    def _build_tls(self, cfg: AppConfig) -> TlsConfig:
        enabled = bool(cfg.tls_enabled or cfg.ca_file or cfg.cert_file)
        return TlsConfig(
            enabled=enabled,
            ca_file=cfg.ca_file or None,
            cert_file=cfg.cert_file or None,
            key_file=cfg.key_file or None,
            server_hostname=cfg.tls_server_name or None,
        )

    def _drain_backfill_commits(self, backfill: BackfillSyncClient, active_conn_gen: int) -> None:
        """由通信线程核对连接代次、层、会话和批次后决定是否调度 ACK。"""
        for res in self._storage_worker.drain_backfill_results():
            if res.conn_gen != active_conn_gen:
                continue  # 丢弃旧连接的迟到提交结果
            summary = backfill.on_commit_result(
                session_id=res.session_id,
                tier=res.tier,
                batch_id=res.batch_id,
                stats=res.stats,
                error=res.error,
                now_mono=self._clock(),
            )
            if summary is not None:
                self._emit_log(
                    f"[SYNC] 结束({summary.termination_reason}): ok={summary.ok} "
                    f"+{summary.inserted} dup={summary.duplicates} skip={summary.skipped} {summary.error}"
                )
                if self._on_backfill is not None:
                    try:
                        self._on_backfill(summary)
                    except Exception:
                        pass

    def _run_loop(self) -> None:
        self._storage_worker.start()
        self._slow_collector.start()
        unexpected_err: Optional[str] = None
        try:
            psutil.cpu_percent(interval=None)
            prev_net = psutil.net_io_counters()
            prev_t = self._clock()
            seq = 0

            while not self._stop_evt.is_set():
                self._reconnect_evt.clear()
                cfg = self.get_config()
                tls_mode = self._resolve_tls_mode(cfg)
                target_ep = cfg.tcp_address if cfg.mode == "wifi" else (cfg.serial_port or "自动探测串口")
                self._emit_conn(
                    "connecting",
                    cfg.mode,
                    target_ep,
                    "--",
                    f"正在连接 {target_ep} ...",
                    tls_mode=tls_mode,
                )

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
                    err_s = str(exc)
                    self._emit_conn(
                        "disconnected",
                        cfg.mode,
                        target_ep,
                        "--",
                        f"连接失败：{err_s}",
                        last_error=err_s,
                        next_retry_sec=2.0,
                        tls_mode=tls_mode,
                    )
                    self._emit_log(f"[WARN] 连接失败 ({err_s})，2 秒后重试")
                    self._wait_interruptible(2.0)
                    continue

                if not port_name or link is None or dev_info is None or parser is None:
                    self._emit_conn(
                        "disconnected",
                        cfg.mode,
                        target_ep,
                        "--",
                        "握手超时或未找到设备，2 秒后重试",
                        last_error="握手超时或未收到合法 0x82 DEV_INFO",
                        next_retry_sec=2.0,
                        tls_mode=tls_mode,
                    )
                    self._wait_interruptible(2.0)
                    continue

                self._conn_gen += 1
                active_conn_gen = self._conn_gen
                fw_str = f"v{dev_info.fw_major}.{dev_info.fw_minor}.{dev_info.fw_patch}"
                self._emit_conn(
                    "connected",
                    cfg.mode,
                    port_name,
                    fw_str,
                    f"已连接 {port_name} (FW {fw_str})",
                    tls_mode=tls_mode,
                )
                self._emit_log(f"[OK] 握手成功 {port_name} | FW {fw_str} | LCD={dev_info.width}x{dev_info.height}")

                backfill = BackfillSyncClient(
                    self._store,
                    async_commit=True,
                    session_id_alloc=self._alloc_backfill_session_id,
                )
                try:
                    with link:
                        handshake_ts = self._clock()
                        last_media_tuple = None
                        last_media_push = 0.0
                        last_vol_poll = 0.0
                        vol_pct, muted = self._vol_ctrl.get_state()
                        last_weather_push = 0.0
                        last_market_push = 0.0
                        last_market_1y_push = 0.0
                        last_resync_ms = handshake_ts
                        sys_push = SysPushSession()
                        # 桌面端已移除 Wi-Fi 环境数据拉取与 0x0C/0x87 补传（仅保留云端同步）；
                        # 仅保留有线串口调试模式下的设备环境帧处理，Wi-Fi 模式下彻底禁止环境数据拉取
                        allow_env_pull = (cfg.mode != "wifi")
                        fw_tuple = (dev_info.fw_major, dev_info.fw_minor, dev_info.fw_patch)
                        if allow_env_pull and fw_tuple >= (2, 9, 6):
                            backfill.start_sync(handshake_ts + 0.25)

                        while not self._stop_evt.is_set() and not self._reconnect_evt.is_set():
                            t_loop = self._clock()
                            vol_changed = False

                            # 0. 先处理异步写线程返回的补传提交结果
                            self._drain_backfill_commits(backfill, active_conn_gen)

                            # 1. 处理开发板上报帧（0x82 DEV_INFO / 0x81 控音 / 0x83 环境遥测）
                            rx_bytes = _read_link_nonblocking(link)
                            if rx_bytes:
                                for frame in parser.feed(rx_bytes):
                                    if frame.cmd == Cmd.DEV_INFO:
                                        info = parse_dev_info(frame.payload)
                                        if is_valid_dev_info(info):
                                            now_rs = self._clock()
                                            if should_resync_on_dev_info(
                                                info, dev_info, handshake_ts, now_rs, last_resync_ms
                                            ):
                                                dev_info = info
                                                self._conn_gen += 1
                                                active_conn_gen = self._conn_gen
                                                fw_str = f"v{info.fw_major}.{info.fw_minor}.{info.fw_patch}"
                                                self._emit_conn(
                                                    "connected",
                                                    cfg.mode,
                                                    port_name,
                                                    fw_str,
                                                    f"设备复位重连 {port_name} (FW {fw_str})",
                                                    tls_mode=tls_mode,
                                                )
                                                last_resync_ms = now_rs
                                                sys_push.reset_session()
                                                last_media_push = 0.0
                                                last_weather_push = 0.0
                                                last_market_push = 0.0
                                                last_market_1y_push = 0.0
                                                if (
                                                    allow_env_pull
                                                    and (info.fw_major, info.fw_minor, info.fw_patch) >= (2, 9, 6)
                                                ):
                                                    aborted = backfill.restart_sync(
                                                        now_rs + 0.25,
                                                        reason="device_reset",
                                                    )
                                                    if aborted is not None:
                                                        self._emit_log(
                                                            f"[SYNC] 设备复位中止旧会话({aborted.termination_reason})，重新开始补传"
                                                        )
                                                else:
                                                    aborted = backfill.abort(reason="unsupported_fw")
                                                    if aborted is not None and self._on_backfill is not None:
                                                        try:
                                                            self._on_backfill(aborted)
                                                        except Exception:
                                                            pass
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
                                        # Wi-Fi 模式下彻底忽略设备侧 0x83 环境数据拉取，仅由云端同步
                                        if allow_env_pull:
                                            env = parse_env_telemetry(frame.payload)
                                            if env is not None:
                                                ts_now = int(time.time())
                                                if self._on_env is not None:
                                                    try:
                                                        self._on_env(env, ts_now)
                                                    except Exception:
                                                        pass
                                                self._storage_worker.enqueue_live(env, ts_now)
                                    elif frame.cmd == Cmd.MCU_STATUS:
                                        mst = parse_mcu_status(frame.payload)
                                        if mst is not None and self._on_mcu_status is not None:
                                            try:
                                                self._on_mcu_status(mst)
                                            except Exception:
                                                pass
                                    elif frame.cmd == Cmd.ENV_BACKLOG:
                                        if allow_env_pull:
                                            bresp = parse_env_backlog(frame.payload)
                                            if bresp is not None:
                                                summary = backfill.on_response(bresp, now_mono=self._clock())
                                                pending_commit = backfill.take_pending_commit()
                                                if pending_commit is not None:
                                                    self._storage_worker.enqueue_backfill(active_conn_gen, pending_commit)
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

                            # 1.2 再次检查已完成的补传异步提交
                            if allow_env_pull:
                                self._drain_backfill_commits(backfill, active_conn_gen)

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

                            # 1.8 非阻塞错峰发送待发 Top5 进程榜单（0x07，在 0x05 后 ~12ms）
                            seq, _ = sys_push.poll_pending_top5(link, seq, self._clock())

                            # 2. 按周期推送页面 2 系统指标（0x05），直接读取后台慢采集不可变快照
                            interval = max(0.2, float(cfg.interval_sec))
                            now_sys = self._clock()
                            if now_sys >= sys_push.next_sys_push:
                                cpu_pct = int(round(psutil.cpu_percent(interval=None)))
                                vm = psutil.virtual_memory()
                                ram_pct = int(round(vm.percent))
                                ram_used_mb = int(vm.used // (1024 * 1024))
                                ram_total_mb = int(vm.total // (1024 * 1024))

                                cur_net = psutil.net_io_counters()
                                now_t = self._clock()
                                dt = max(0.05, now_t - prev_t)
                                rx_bps = max(0, int((cur_net.bytes_recv - prev_net.bytes_recv) / dt))
                                tx_bps = max(0, int((cur_net.bytes_sent - prev_net.bytes_sent) / dt))
                                prev_net = cur_net
                                prev_t = now_t

                                slow_snap = self._slow_collector.get_snapshot()
                                now_dt = datetime.datetime.now()
                                seq, sent_sys = sys_push.maybe_push_sys_stats(
                                    link=link,
                                    seq=seq,
                                    interval_sec=interval,
                                    now_mono=now_t,
                                    slow_snap=slow_snap,
                                    cpu_pct=cpu_pct,
                                    ram_pct=ram_pct,
                                    ram_used_mb=ram_used_mb,
                                    ram_total_mb=ram_total_mb,
                                    rx_bps=rx_bps,
                                    tx_bps=tx_bps,
                                    now_dt=now_dt,
                                    clock=self._clock,
                                )

                                if sent_sys and self._on_pc_status is not None:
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
                            now_m = self._clock()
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

                            # 5.8 再次检查 0x07 错峰发送
                            seq, _ = sys_push.poll_pending_top5(link, seq, self._clock())

                            # 短步进等待，保持按键控音 ~30ms 响应并兼顾 12ms 0x07 错峰截止
                            now_s = self._clock()
                            rem = min(sys_push.next_deadline() - now_s, 0.03)
                            if rem > 0.001 and getattr(link, "in_waiting", 0) == 0:
                                self._sleep_fn(rem)

                except (TransportError, serial.SerialException, OSError) as exc:
                    aborted = backfill.abort(reason="link_disconnected")
                    if aborted is not None and self._on_backfill is not None:
                        try:
                            self._on_backfill(aborted)
                        except Exception:
                            pass
                    err_s = str(exc)
                    self._emit_conn(
                        "disconnected",
                        cfg.mode,
                        target_ep,
                        "--",
                        f"链路断开：{err_s}",
                        last_error=err_s,
                        next_retry_sec=2.0,
                        tls_mode=tls_mode,
                    )
                    self._emit_log(f"[DISC] 链路断开 ({err_s})，2 秒后自动重连")
                    self._wait_interruptible(2.0)
        except Exception as exc:
            unexpected_err = str(exc) or exc.__class__.__name__
            self._emit_log(f"[FATAL] 通信引擎异常退出：{unexpected_err}")
        finally:
            cfg = self.get_config()
            target_ep = cfg.tcp_address if cfg.mode == "wifi" else (cfg.serial_port or "自动探测串口")
            msg = f"通信引擎异常停止：{unexpected_err}" if unexpected_err else "通信引擎已停止"
            self._emit_conn(
                "stopped",
                cfg.mode,
                target_ep,
                "--",
                msg,
                last_error=unexpected_err or "",
                tls_mode=self._resolve_tls_mode(cfg),
            )

    def _wait_interruptible(self, seconds: float) -> None:
        deadline = self._clock() + seconds
        while not self._stop_evt.is_set() and not self._reconnect_evt.is_set():
            rem = deadline - self._clock()
            if rem <= 0:
                break
            self._sleep_fn(min(0.1, rem))
