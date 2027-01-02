"""
桌面四季（Pocket Seasons）GCP 云端增量同步后台工作器（方案 v1.3 §6.1 / P1-4 / CR06–CR07 / CR18）。

核心契约：
  - 云端模式下作为本地 env_samples 常规历史的唯一写入源；
  - 首次同步锁定 (min_ts, snapshot_max_id) 双边界，完成后持久化 initial_done=1 并取消后续 min_ts 过滤；
  - 每页样本与 last_synced_id 游标在同一个 SQLite 事务内原子提交，失败绝不推进游标；
  - 每页先校验 dataset_version，若服务端换版（如从旧备份恢复），丢弃旧游标当页并按新版本从头对账，保留本地旧历史；
  - 严格使用指定 Root CA 校验 TLS，凭据由 DPAPI 保护且绝不写入日志；
  - 提供确定性 shutdown() 回收，杜绝退出异常。
"""

from __future__ import annotations

from pathlib import Path
import ssl
import threading
import time
from dataclasses import dataclass
from typing import Any, Callable, Optional

import httpx

from env_store import EnvStore, default_app_data_dir


def default_cloud_ca_path() -> Path:
    return default_app_data_dir() / "cloud_root_ca.crt"


@dataclass
class CloudSyncStatus:
    enabled: bool = False
    ok: bool = False
    last_ok_ts: int = 0
    last_error: str = ""
    dataset_version: str = ""
    last_synced_id: int = 0
    latest_sample_ts: Optional[int] = None
    latest_sample: Optional[dict] = None
    total_synced: int = 0
    version_rotated: bool = False


class CloudSyncWorker:
    def __init__(
        self,
        store: EnvStore,
        base_url: str,
        device_id: str,
        read_token: str,
        ca_cert_path: str = "",
        poll_interval_sec: float = 30.0,
        initial_days: int = 30,
        page_limit: int = 2000,
        on_status: Optional[Callable[[CloudSyncStatus], None]] = None,
        on_committed: Optional[Callable[[int], None]] = None,
        http_client: Optional[httpx.Client] = None,
        clock_fn: Optional[Callable[[], int]] = None,
    ) -> None:
        self._store = store
        self._base_url = base_url.rstrip("/")
        self._device_id = device_id.strip()
        self._read_token = read_token.strip()
        self._ca_cert_path = ca_cert_path.strip()
        self._poll_interval = max(5.0, float(poll_interval_sec))
        self._initial_days = max(1, int(initial_days))
        self._page_limit = max(1, min(int(page_limit), 2000))
        self._on_status = on_status
        self._on_committed = on_committed
        self._clock = clock_fn or (lambda: int(time.time()))

        self._owns_client = http_client is None
        if http_client is not None:
            self._client = http_client
        else:
            effective_ca = self._ca_cert_path
            if not effective_ca and default_cloud_ca_path().is_file():
                effective_ca = str(default_cloud_ca_path())
            if effective_ca:
                # Use cadata= instead of cafile= so non-ASCII Windows paths work reliably with OpenSSL
                ca_pem = Path(effective_ca).read_text(encoding="utf-8")
                verify: Any = ssl.create_default_context(cadata=ca_pem)
            else:
                verify = True
            self._client = httpx.Client(
                base_url=self._base_url,
                verify=verify,
                timeout=10.0,
                headers={"Accept-Encoding": "gzip"},
            )

        self._stop_event = threading.Event()
        self._thread: Optional[threading.Thread] = None
        self._status = CloudSyncStatus(enabled=True)
        self._active_version: str = ""
        self._load_persisted_version()

    def _load_persisted_version(self) -> None:
        st = self._store.get_latest_cloud_sync_state(self._base_url, self._device_id)
        if st:
            self._active_version = str(st["dataset_version"])
            self._status.dataset_version = self._active_version
            self._status.last_synced_id = int(st["last_synced_id"])
            self._status.last_ok_ts = int(st["last_sync_ok_ts"])

    @property
    def status(self) -> CloudSyncStatus:
        return self._status

    def start(self) -> None:
        if self._thread is not None and self._thread.is_alive():
            return
        self._stop_event.clear()
        self._thread = threading.Thread(
            target=self._run_loop,
            name="CloudSyncWorker",
            daemon=True,
        )
        self._thread.start()

    def shutdown(self, timeout: float = 3.0) -> None:
        self._stop_event.set()
        if self._thread is not None and self._thread.is_alive():
            self._thread.join(timeout=timeout)
        self._thread = None
        if self._owns_client:
            try:
                self._client.close()
            except Exception:
                pass

    def _emit_status(self) -> None:
        if self._on_status is not None:
            self._on_status(CloudSyncStatus(**self._status.__dict__))

    def _headers(self) -> dict[str, str]:
        return {
            "Authorization": f"Bearer {self._read_token}",
            "Accept-Encoding": "gzip",
        }

    def sync_once(self) -> CloudSyncStatus:
        """Execute one full catch-up sync cycle (all pending pages) synchronously."""
        if not self._read_token:
            self._status.ok = False
            self._status.last_error = "missing_read_token"
            self._emit_status()
            return self._status

        now_ts = int(self._clock())
        total_inserted_this_cycle = 0
        self._status.version_rotated = False

        try:
            # Allow at most 2 version-rotation restarts within one cycle
            for _attempt in range(2):
                state = (
                    self._store.get_cloud_sync_state(
                        self._base_url, self._device_id, self._active_version
                    )
                    if self._active_version
                    else None
                )
                after_id = int(state["last_synced_id"]) if state else 0
                initial_done = bool(state["initial_done"]) if state else False
                initial_min_ts = (
                    int(state["initial_min_ts"])
                    if (state and state["initial_min_ts"] is not None)
                    else (now_ts - self._initial_days * 86400)
                )
                snapshot_max_id: Optional[int] = (
                    int(state["snapshot_max_id"])
                    if (state and state["snapshot_max_id"] is not None)
                    else None
                )

                version_changed_mid_loop = False

                while not self._stop_event.is_set():
                    params: dict[str, Any] = {
                        "device_id": self._device_id,
                        "after_id": after_id,
                        "limit": self._page_limit,
                    }
                    if not initial_done:
                        params["min_ts"] = initial_min_ts
                        if snapshot_max_id is not None:
                            params["max_id"] = snapshot_max_id

                    resp = self._client.get(
                        "/api/v1/env/since",
                        params=params,
                        headers=self._headers(),
                    )
                    resp.raise_for_status()
                    data = resp.json()

                    resp_version = str(data.get("dataset_version", "")).strip()
                    if not resp_version:
                        raise ValueError("missing dataset_version in /since response")

                    # Check dataset_version BEFORE committing page (CR07 / CR18)
                    if self._active_version and resp_version != self._active_version:
                        self._active_version = resp_version
                        self._status.dataset_version = resp_version
                        self._status.version_rotated = True
                        # Discard page fetched with old cursor and restart reconciliation from id=0
                        version_changed_mid_loop = True
                        break

                    if not self._active_version:
                        self._active_version = resp_version

                    points = data.get("points") or []
                    has_more = bool(data.get("has_more", False))
                    resp_next_id = int(data.get("next_id", after_id))
                    resp_snap_max = int(data.get("snapshot_max_id", 0))

                    if not initial_done and snapshot_max_id is None:
                        snapshot_max_id = resp_snap_max

                    new_initial_done = initial_done or (not has_more)
                    # When initial sync completes, advance cursor to snapshot_max_id (or resp_next_id if higher)
                    # On an empty DB (snapshot_max_id == 0), next_id stays 0 — NEVER fabricate an ID!
                    if not initial_done and new_initial_done:
                        commit_cursor = max(resp_next_id, snapshot_max_id or 0)
                    else:
                        commit_cursor = resp_next_id

                    inserted = self._store.commit_cloud_sync_page(
                        base_url=self._base_url,
                        device_id=self._device_id,
                        dataset_version=self._active_version,
                        points=points,
                        next_id=commit_cursor,
                        initial_min_ts=initial_min_ts,
                        snapshot_max_id=snapshot_max_id,
                        initial_done=new_initial_done,
                        sync_ok_ts=now_ts,
                    )
                    total_inserted_this_cycle += inserted
                    after_id = commit_cursor
                    initial_done = new_initial_done

                    for pt in points:
                        pt_ts = int(pt["ts"])
                        if (
                            self._status.latest_sample_ts is None
                            or pt_ts > self._status.latest_sample_ts
                        ):
                            self._status.latest_sample_ts = pt_ts
                            self._status.latest_sample = pt

                    if not has_more:
                        break

                if not version_changed_mid_loop:
                    break

            self._status.ok = True
            self._status.last_ok_ts = now_ts
            self._status.last_error = ""
            self._status.dataset_version = self._active_version
            self._status.last_synced_id = after_id
            self._status.total_synced += total_inserted_this_cycle
            if total_inserted_this_cycle > 0 and self._on_committed is not None:
                self._on_committed(total_inserted_this_cycle)
        except Exception as exc:
            self._status.ok = False
            # Never leak Authorization header or token in error message
            err_msg = str(exc) or exc.__class__.__name__
            if self._read_token and self._read_token in err_msg:
                err_msg = err_msg.replace(self._read_token, "<REDACTED>")
            self._status.last_error = err_msg

        self._emit_status()
        return self._status

    def _run_loop(self) -> None:
        while not self._stop_event.is_set():
            self.sync_once()
            self._stop_event.wait(timeout=self._poll_interval)
