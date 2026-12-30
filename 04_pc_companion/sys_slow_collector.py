"""
桌面四季（Pocket Seasons）PC 伴侣端共用慢采集与 P2 推送调度组件。

职责：
  1. SlowSysCollector：单实例单后台工作线程，独立采集 CPU 主频与 Top5 进程内存，
     扫描期间绝不持有共享锁，完成后以不可变 SlowSysSnapshot 短锁替换。
     耗时超过周期时自动跳过已错过时隙，绝不排队、并发或追赶。
  2. SysPushSession：桌面端与 CLI 共用的 0x05 / 0x07 会话级推送状态机，
     保证 0x05 按发送完成单调时刻推进（不追帧）、0x07 在 0x05 后 12ms 非阻塞错峰发送、
     按版本号去重，且重连/复位后仅清会话已发标记而不清慢缓存。
"""

from __future__ import annotations

import datetime
import threading
import time
from dataclasses import dataclass
from typing import Callable, Optional, Sequence

import psutil

from protocol import build_ram_top5, build_sys_stats


@dataclass(frozen=True)
class SlowSysSnapshot:
    """不可变慢采集快照（由 SlowSysCollector 后台线程发布，通信线程只读）。"""

    version: int = 0
    completed_mono: float = 0.0
    cpu_mhz: int = 0
    top5: tuple[tuple[str, int], ...] = ()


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
            if low in (
                "system idle process",
                "memory compression",
                "memcompression",
                "svchost.exe",
                "svchost",
            ):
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


def sample_slow_sys_metrics() -> tuple[int, tuple[tuple[str, int], ...]]:
    """默认慢采集函数：采集当前 CPU 主频 (MHz) 与 Top5 进程内存列表。"""
    freq = psutil.cpu_freq()
    cpu_mhz = int(round(freq.current)) if freq and freq.current else 0
    top5 = collect_top5_ram_apps()
    return cpu_mhz, tuple((str(name), int(mb)) for name, mb in top5)


class SlowSysCollector:
    """
    桌面端与 CLI 共用的后台慢采集器。

    - 每个运行实例最多启动 1 个工作线程，同时最多执行 1 次扫描；
    - 扫描期间不持有共享锁，完成后短锁替换不可变 SlowSysSnapshot；
    - 耗时超周期时跳过已错过时隙，等待下一个未来时隙，不排队、不追赶；
    - 异常时保留最后一次成功快照并限频上报；成功的空榜单仍会发布并递增版本号。
    """

    def __init__(
        self,
        interval_sec: float = 4.0,
        sample_fn: Optional[Callable[[], tuple[int, Sequence[tuple[str, int]]]]] = None,
        on_error: Optional[Callable[[str], None]] = None,
        error_log_interval_sec: float = 30.0,
        clock: Callable[[], float] = time.monotonic,
        wait_fn: Optional[Callable[[threading.Event, float], bool]] = None,
        thread_name: str = "sys-slow-collector",
    ) -> None:
        self._interval_sec = max(0.5, float(interval_sec))
        self._sample_fn = sample_fn or sample_slow_sys_metrics
        self._on_error = on_error
        self._error_log_interval_sec = max(1.0, float(error_log_interval_sec))
        self._clock = clock
        self._wait_fn = wait_fn or (lambda evt, sec: evt.wait(sec))
        self._thread_name = thread_name

        self._lock = threading.Lock()
        self._stop_evt = threading.Event()
        self._thread: Optional[threading.Thread] = None
        self._snapshot = SlowSysSnapshot()
        self._last_err_log_mono = -1e12

    @property
    def thread(self) -> Optional[threading.Thread]:
        with self._lock:
            return self._thread

    def is_running(self) -> bool:
        with self._lock:
            return self._thread is not None and self._thread.is_alive()

    def start(self) -> None:
        """幂等启动单一后台工作线程；已运行时不重复创建。"""
        with self._lock:
            if self._thread is not None and self._thread.is_alive():
                return
            self._stop_evt.clear()
            t = threading.Thread(target=self._worker, daemon=True, name=self._thread_name)
            self._thread = t
            t.start()

    def stop(self, timeout: float = 2.0) -> None:
        """唤醒等待中的后台线程并有界回收（禁止在通信循环内部调用）。"""
        self._stop_evt.set()
        with self._lock:
            t = self._thread
        if t is not None and t.is_alive() and t is not threading.current_thread():
            t.join(timeout=max(0.0, float(timeout)))

    def get_snapshot(self) -> SlowSysSnapshot:
        """无阻塞读取最近一次成功的不可变快照。"""
        with self._lock:
            return self._snapshot

    def run_once(self) -> bool:
        """执行一次慢采集（不持有共享锁）；成功发布快照返回 True，异常保留旧值返回 False。"""
        try:
            cpu_mhz, raw_top5 = self._sample_fn()
            normalized_top5 = tuple((str(name), int(mb)) for name, mb in raw_top5)
            normalized_mhz = max(0, int(cpu_mhz))
            completed_mono = float(self._clock())
        except Exception as exc:
            self._report_error(exc)
            return False

        with self._lock:
            next_ver = self._snapshot.version + 1
            self._snapshot = SlowSysSnapshot(
                version=next_ver,
                completed_mono=completed_mono,
                cpu_mhz=normalized_mhz,
                top5=normalized_top5,
            )
        return True

    def _report_error(self, exc: Exception) -> None:
        if self._on_error is None:
            return
        now = float(self._clock())
        if (now - self._last_err_log_mono) >= self._error_log_interval_sec:
            self._last_err_log_mono = now
            try:
                self._on_error(f"[WARN] 慢采集失败（保留上次有效快照）: {exc}")
            except Exception:
                pass

    def _worker(self) -> None:
        next_due = float(self._clock())
        while not self._stop_evt.is_set():
            self.run_once()
            if self._stop_evt.is_set():
                break

            now = float(self._clock())
            if now < next_due + self._interval_sec:
                next_due = next_due + self._interval_sec
            else:
                # 跳过所有已错过的时隙，直接对齐到下一个未来时隙，不追赶
                missed = int((now - next_due) // self._interval_sec) + 1
                next_due = next_due + missed * self._interval_sec

            wait_sec = next_due - now
            if wait_sec > 0.0:
                self._wait_fn(self._stop_evt, wait_sec)


class SysPushSession:
    """
    单个连接会话内的 P2 推送状态机（0x05 + 12ms 非阻塞错峰 0x07）。

    重连或设备复位时只调用 reset_session()，不清空 SlowSysCollector 缓存。
    """

    def __init__(self, top5_stagger_sec: float = 0.012) -> None:
        self._top5_stagger_sec = max(0.0, float(top5_stagger_sec))
        self.next_sys_push: float = 0.0
        self.last_sent_top5_version: int = 0
        self.pending_top5_version: Optional[int] = None
        self.pending_top5_entries: tuple[tuple[str, int], ...] = ()
        self.pending_top5_due: float = 0.0

    def reset_session(self) -> None:
        """断线重连或 DEV_INFO 复位时清空会话已发标记，允许重发最新有效 Top5。"""
        self.next_sys_push = 0.0
        self.last_sent_top5_version = 0
        self.pending_top5_version = None
        self.pending_top5_entries = ()
        self.pending_top5_due = 0.0

    def next_deadline(self) -> float:
        if self.pending_top5_version is not None:
            return min(self.next_sys_push, self.pending_top5_due)
        return self.next_sys_push

    def poll_pending_top5(self, link, seq: int, now_mono: float) -> tuple[int, bool]:
        """若已到 0x07 错峰发送时刻则发送；仅在写成功后记录已发版本号。"""
        if self.pending_top5_version is None or now_mono < self.pending_top5_due:
            return seq, False

        link.write(build_ram_top5(seq=seq, entries=list(self.pending_top5_entries)))
        seq = (seq + 1) & 0xFF
        self.last_sent_top5_version = self.pending_top5_version
        self.pending_top5_version = None
        self.pending_top5_entries = ()
        self.pending_top5_due = 0.0
        return seq, True

    def maybe_push_sys_stats(
        self,
        *,
        link,
        seq: int,
        interval_sec: float,
        now_mono: float,
        slow_snap: SlowSysSnapshot,
        cpu_pct: int,
        ram_pct: int,
        ram_used_mb: int,
        ram_total_mb: int,
        rx_bps: int,
        tx_bps: int,
        now_dt: datetime.datetime,
        clock: Callable[[], float] = time.monotonic,
    ) -> tuple[int, bool]:
        """到期时立即发送 0x05，并按需调度 12ms 后的 0x07；按写完时刻推进下次截止。"""
        if now_mono < self.next_sys_push:
            return seq, False

        cpu_mhz = slow_snap.cpu_mhz if slow_snap.version > 0 else 0
        link.write(
            build_sys_stats(
                seq=seq,
                cpu_pct=cpu_pct,
                ram_pct=ram_pct,
                cpu_mhz=cpu_mhz,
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

        done_mono = float(clock())
        self.next_sys_push = done_mono + max(0.2, float(interval_sec))

        if slow_snap.version > 0 and slow_snap.version != self.last_sent_top5_version:
            self.pending_top5_version = slow_snap.version
            self.pending_top5_entries = slow_snap.top5
            self.pending_top5_due = done_mono + self._top5_stagger_sec

        return seq, True
