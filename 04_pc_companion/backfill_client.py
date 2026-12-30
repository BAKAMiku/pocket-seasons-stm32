"""
桌面四季（Pocket Seasons）PC 端非阻塞停等补传状态机（0x0C CMD_ENV_SYNC <-> 0x87 CMD_ENV_BACKLOG）。

设计要点（对齐评审修订 v1.1 R02/R03/R08/R10）：
  - 每次连接/复位后由 PC 显式先拉 HOT（保护 15 分钟 5s 原始点），再拉 COLD（10 小时 60s 聚合桶）；
  - 每次至多一个在途请求，基于单调时钟限次重试（默认 0.8s 超时、最多 4 次）；
  - 仅在 EnvStore.insert_backlog_batch() 事务提交成功后才发 ACK；数据库锁超时/磁盘满时不发 ACK；
  - 重复 DATA 不重复累加 inserted 计数，重发对应 ACK；
  - 兼容旧固件（不响应 0x0C 时限次重试后静默降级，完全不影响实时推送与控音）；
  - 重复 DEV_INFO 不并发启动多个同步会话。
"""

from __future__ import annotations

import sqlite3
import time
from dataclasses import dataclass
from typing import Optional

from env_store import EnvStore
from protocol import (
    EnvBacklogMsgType,
    EnvBacklogResponse,
    EnvSyncOp,
    EnvSyncTier,
    build_env_sync,
)


@dataclass
class BackfillSummary:
    ok: bool = True
    inserted: int = 0
    duplicates: int = 0
    skipped: int = 0
    overwritten_batches: int = 0
    hot_dropped: int = 0
    cold_dropped: int = 0
    error: str = ""


class BackfillSyncClient:
    """无阻塞、单步驱动的停等离线环境补传客户端。"""

    def __init__(
        self,
        store: EnvStore,
        timeout_s: float = 0.8,
        min_gap_s: float = 0.08,
        max_retries: int = 4,
        tz_offset_sec: Optional[int] = None,
    ) -> None:
        self._store = store
        self._timeout_s = timeout_s
        self._min_gap_s = min_gap_s
        self._max_retries = max_retries
        self._tz_offset_sec = tz_offset_sec

        self._next_session_id = 1
        self._active = False
        self._session_id = 0
        self._tier = EnvSyncTier.HOT
        self._pending_op: Optional[int] = None
        self._pending_batch_id = 0
        self._awaiting_reply = False
        self._last_tx_mono = 0.0
        self._next_tx_mono = 0.0
        self._retries = 0
        self._summary = BackfillSummary()

    @property
    def active(self) -> bool:
        return self._active

    def reset(self) -> None:
        self._active = False
        self._pending_op = None
        self._awaiting_reply = False
        self._retries = 0

    def start_sync(self, now_mono: Optional[float] = None) -> bool:
        """启动新一轮 HOT -> COLD 补传；若当前已有进行中会话则忽略（防重复 DEV_INFO 并发）。"""
        if self._active:
            return False
        now = time.monotonic() if now_mono is None else now_mono
        self._active = True
        self._summary = BackfillSummary()
        self._begin_tier(EnvSyncTier.HOT, now)
        return True

    def _alloc_session_id(self) -> int:
        sid = self._next_session_id
        self._next_session_id = 1 if sid >= 0xFFFF else (sid + 1)
        return sid

    def _begin_tier(self, tier: EnvSyncTier, now: float) -> None:
        self._tier = tier
        self._session_id = self._alloc_session_id()
        self._pending_op = EnvSyncOp.BEGIN
        self._pending_batch_id = 0
        self._awaiting_reply = False
        self._retries = 0
        self._next_tx_mono = now

    def poll_tx(self, seq: int, now_mono: Optional[float] = None) -> tuple[Optional[bytes], int, Optional[BackfillSummary]]:
        """
        在主循环每次短步进中调用（零阻塞）：
        返回 (待发送帧 bytes or None, 更新后的 seq, 若超时终止则返回 BackfillSummary 否则 None)。
        """
        if not self._active or self._pending_op is None:
            return None, seq, None

        now = time.monotonic() if now_mono is None else now_mono

        if not self._awaiting_reply:
            if now < self._next_tx_mono:
                return None, seq, None
            frame = build_env_sync(
                seq=seq,
                op=self._pending_op,
                tier=self._tier,
                session_id=self._session_id,
                batch_id=self._pending_batch_id,
            )
            seq = (seq + 1) & 0xFF
            self._awaiting_reply = True
            self._last_tx_mono = now
            return frame, seq, None

        # 等待对端回复超时：限次重发同一请求
        if (now - self._last_tx_mono) >= self._timeout_s:
            self._retries += 1
            if self._retries > self._max_retries:
                self._summary.ok = False
                self._summary.error = f"tier={self._tier.name} sync timeout"
                done = self._summary
                self.reset()
                return None, seq, done
            # 重发同一请求（幂等安全）
            frame = build_env_sync(
                seq=seq,
                op=self._pending_op,
                tier=self._tier,
                session_id=self._session_id,
                batch_id=self._pending_batch_id,
            )
            seq = (seq + 1) & 0xFF
            self._last_tx_mono = now
            return frame, seq, None

        return None, seq, None

    def on_response(
        self,
        resp: EnvBacklogResponse,
        now_mono: Optional[float] = None,
        now_unix: Optional[int] = None,
    ) -> Optional[BackfillSummary]:
        """
        处理收到的 0x87 CMD_ENV_BACKLOG 帧：
        - 校验 session_id / tier 严格匹配；
        - DATA 帧先提交 SQLite 事务，成功才调度 ACK；失败不 ACK，退出本次补传并保留设备缓存；
        - END 帧切至 COLD 或结束整个补传并返回 BackfillSummary。
        """
        if not self._active:
            return None
        if resp.session_id != self._session_id or resp.tier != self._tier:
            return None  # 丢弃旧会话/错层迟到帧

        now = time.monotonic() if now_mono is None else now_mono
        self._awaiting_reply = False
        self._retries = 0

        if resp.msg_type == EnvBacklogMsgType.ERR:
            self._summary.ok = False
            self._summary.error = f"device ERR code={resp.aux} tier={self._tier.name}"
            done = self._summary
            self.reset()
            return done

        if resp.overwritten:
            self._summary.overwritten_batches += 1

        if self._tier == EnvSyncTier.HOT:
            self._summary.hot_dropped = max(self._summary.hot_dropped, resp.aux)
        else:
            self._summary.cold_dropped = max(self._summary.cold_dropped, resp.aux)

        if resp.msg_type == EnvBacklogMsgType.END:
            if self._tier == EnvSyncTier.HOT:
                self._begin_tier(EnvSyncTier.COLD, now + self._min_gap_s)
                return None
            done = self._summary
            self.reset()
            return done

        # MSG_DATA: 事务落盘后再发 ACK
        try:
            st = self._store.insert_backlog_batch(
                tier=resp.tier,
                records=resp.records,
                tz_offset_sec=self._tz_offset_sec,
                now_ts=now_unix,
            )
        except (sqlite3.Error, OSError) as exc:
            # 提交失败绝不发 ACK，保留设备环数据等待下次恢复
            self._summary.ok = False
            self._summary.error = f"db commit failed: {exc}"
            done = self._summary
            self.reset()
            return done

        self._summary.inserted += st.inserted
        self._summary.duplicates += st.duplicates
        self._summary.skipped += st.skipped

        self._pending_op = EnvSyncOp.ACK
        self._pending_batch_id = resp.batch_id
        self._next_tx_mono = now + self._min_gap_s
        return None
