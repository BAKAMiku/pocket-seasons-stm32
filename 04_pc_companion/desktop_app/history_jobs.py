"""
桌面四季（Pocket Seasons）后台历史查询与 CSV 导出任务调度器（APP-04）。

特性：
  - 所有长区间 SQLite 查询与 CSV 导出均在独立工作线程中使用只读 WAL 连接执行，绝不阻塞 UI 线程，
    也不与通信写线程争抢互斥锁；
  - 查询请求带递增序号（latest-request-wins），快速切换 30D -> 1H -> 7D 即使乱序返回也只应用最新结果；
  - CSV 导出支持中途取消、冻结时间区间与同快照原子替换，失败/取消绝不损毁目标原文件；
  - 提供确定性 shutdown() 供应用退出时排空/取消后台作业。
"""

from __future__ import annotations

from concurrent.futures import Future, ThreadPoolExecutor
import threading
import time
from dataclasses import dataclass
from typing import Callable, Optional, Tuple

from PySide6.QtCore import QObject, Signal

from env_store import EnvSeries, EnvStore, ExportCancelledError


@dataclass
class QueryResult:
    seq: int
    hours: float
    now_ts: int
    series: Optional[EnvSeries] = None
    counts: Optional[Tuple[int, int]] = None
    error: str = ""


@dataclass
class ExportResult:
    ok: bool
    count: int
    output_path: str
    error: str = ""
    cancelled: bool = False


class HistoryJobManager(QObject):
    """基于 Qt 信号的异步历史查询与 CSV 导出管理器。"""

    query_finished = Signal(object)   # QueryResult
    export_finished = Signal(object)  # ExportResult

    def __init__(
        self,
        store: EnvStore,
        query_fn: Optional[Callable[[float, int, bool], Tuple[EnvSeries, Optional[Tuple[int, int]]]]] = None,
        parent: Optional[QObject] = None,
    ) -> None:
        super().__init__(parent)
        self._store = store
        self._query_fn = query_fn or self._default_query
        self._query_pool = ThreadPoolExecutor(max_workers=2, thread_name_prefix="env-query")
        self._export_pool = ThreadPoolExecutor(max_workers=1, thread_name_prefix="env-export")

        self._lock = threading.Lock()
        self._latest_query_seq = 0
        self._closed = False
        self._export_cancel: Optional[threading.Event] = None
        self._export_future: Optional[Future] = None
        self._active_futures: set[Future] = set()

    def _default_query(
        self,
        hours: float,
        now_ts: int,
        include_counts: bool,
    ) -> Tuple[EnvSeries, Optional[Tuple[int, int]]]:
        return self._store.query_recent_readonly(hours, now_ts=now_ts, include_counts=include_counts)

    @property
    def latest_query_seq(self) -> int:
        with self._lock:
            return self._latest_query_seq

    @property
    def is_exporting(self) -> bool:
        with self._lock:
            return self._export_future is not None and not self._export_future.done()

    def request_query(
        self,
        hours: float,
        now_ts: Optional[int] = None,
        include_counts: bool = False,
    ) -> int:
        ts = int(time.time()) if now_ts is None else int(now_ts)
        with self._lock:
            if self._closed:
                return self._latest_query_seq
            self._latest_query_seq += 1
            seq = self._latest_query_seq

        def _worker() -> None:
            try:
                series, counts = self._query_fn(hours, ts, include_counts)
                res = QueryResult(seq=seq, hours=hours, now_ts=ts, series=series, counts=counts)
            except Exception as exc:
                res = QueryResult(seq=seq, hours=hours, now_ts=ts, error=str(exc) or exc.__class__.__name__)
            with self._lock:
                closed = self._closed
            if not closed:
                try:
                    self.query_finished.emit(res)
                except RuntimeError:
                    pass

        fut = self._query_pool.submit(_worker)
        self._track_future(fut)
        return seq

    def start_export(
        self,
        output_path: str,
        start_ts: int,
        end_ts: int,
        chunk_size: int = 2000,
    ) -> bool:
        with self._lock:
            if self._closed:
                return False
            if self._export_future is not None and not self._export_future.done():
                return False
            cancel_evt = threading.Event()
            self._export_cancel = cancel_evt

            def _worker() -> None:
                try:
                    cnt = self._store.export_csv_atomic(
                        output_path,
                        start_ts=start_ts,
                        end_ts=end_ts,
                        use_readonly=True,
                        cancel_check=cancel_evt.is_set,
                        chunk_size=chunk_size,
                    )
                    res = ExportResult(ok=True, count=cnt, output_path=output_path)
                except ExportCancelledError:
                    res = ExportResult(
                        ok=False,
                        count=0,
                        output_path=output_path,
                        error="导出已取消",
                        cancelled=True,
                    )
                except Exception as exc:
                    res = ExportResult(
                        ok=False,
                        count=0,
                        output_path=output_path,
                        error=str(exc) or exc.__class__.__name__,
                        cancelled=False,
                    )
                with self._lock:
                    closed = self._closed
                if not closed:
                    try:
                        self.export_finished.emit(res)
                    except RuntimeError:
                        pass

            fut = self._export_pool.submit(_worker)
            self._export_future = fut
        self._track_future(fut)
        return True

    def cancel_export(self) -> None:
        with self._lock:
            if self._export_cancel is not None:
                self._export_cancel.set()

    def _track_future(self, fut: Future) -> None:
        with self._lock:
            self._active_futures.add(fut)

        def _cleanup(f: Future) -> None:
            with self._lock:
                self._active_futures.discard(f)

        fut.add_done_callback(_cleanup)

    def shutdown(self, timeout: float = 3.0) -> bool:
        """停止新任务，取消进行中的导出，并等待现有只读任务退出（确保关闭数据库前无活跃读连接）。"""
        with self._lock:
            self._closed = True
            if self._export_cancel is not None:
                self._export_cancel.set()
            pending = list(self._active_futures)

        deadline = time.monotonic() + max(0.1, float(timeout))
        all_done = True
        for fut in pending:
            rem = max(0.0, deadline - time.monotonic())
            try:
                fut.result(timeout=rem)
            except Exception:
                if not fut.done():
                    all_done = False

        self._query_pool.shutdown(wait=False, cancel_futures=True)
        self._export_pool.shutdown(wait=False, cancel_futures=True)
        return all_done
