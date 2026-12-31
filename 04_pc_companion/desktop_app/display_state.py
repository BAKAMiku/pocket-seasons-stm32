"""
桌面四季（Pocket Seasons）共享显示状态与诊断模型（APP-02 & APP-08）。

主窗口与系统托盘共用同一状态模型：
  - 按连接代次（conn_gen）分别跟踪 0x83 环境遥测与 0x88 单片机状态的单调接收时间；
  - 墙上时间仅用于展示日期/时间，新鲜度判定完全依赖单调时钟（默认 15.0s 过期阈值）；
  - 断开、切设备或重连尚未收到新代次首帧时，环境读数立即降级为历史值（带日期时间，移除实时空气评价）；
  - 独立保留最近一次补传摘要、连接失败详情与存储告警，不被图表刷新文案覆盖；
  - 诊断导出严格脱敏，不包含私钥、完整个人路径、媒体标题或进程列表。
"""

from __future__ import annotations

import datetime
import os
import re
import time
from dataclasses import dataclass
from typing import Callable, Optional, Tuple

from backfill_client import BackfillSummary
from companion_engine import ConnectionSnapshot, StorageStatusSnapshot
from protocol import EnvTelemetry, McuStatus

DEFAULT_STALE_SEC = 15.0


def parse_fw_version(fw_str: str) -> Optional[Tuple[int, int, int]]:
    m = re.search(r"(\d+)\.(\d+)\.(\d+)", fw_str or "")
    if not m:
        return None
    return int(m.group(1)), int(m.group(2)), int(m.group(3))


def sanitize_diagnostic_text(text: str) -> str:
    """脱敏个人目录路径与潜在凭据，保证复制/展示的诊断文本安全。"""
    if not text:
        return ""
    out = str(text)
    for env_key, placeholder in (
        ("LOCALAPPDATA", "<LOCALAPPDATA>"),
        ("APPDATA", "<APPDATA>"),
        ("USERPROFILE", "<USER_HOME>"),
        ("HOME", "<USER_HOME>"),
    ):
        val = os.environ.get(env_key)
        if val:
            out = out.replace(val, placeholder)
            out = out.replace(val.replace("\\", "/"), placeholder)
    # 兜底脱敏 Windows 常见用户目录前缀
    out = re.sub(r"[A-Za-z]:[\\/]Users[\\/][^\\/\s]+", "<USER_HOME>", out)
    # 脱敏 PEM 私钥块（若意外混入）
    out = re.sub(r"-----BEGIN [^-]+-----[\s\S]*?-----END [^-]+-----", "<REDACTED_KEY>", out)
    return out


def format_wall_datetime(ts: int, include_date: bool = True) -> str:
    try:
        dt = datetime.datetime.fromtimestamp(int(ts))
        if include_date:
            return f"{dt.month}月{dt.day}日 {dt.strftime('%H:%M:%S')}"
        return dt.strftime("%H:%M:%S")
    except Exception:
        return "--"


def co2_live_level(co2_ppm: Optional[int]) -> Tuple[str, str]:
    if co2_ppm is None:
        return "无效", "#64748B"
    if co2_ppm < 800:
        return "空气优", "#22C55E"
    if co2_ppm < 1200:
        return "空气良", "#84CC16"
    if co2_ppm < 2000:
        return "偏高 · 建议通风", "#F59E0B"
    return "过高 · 请立即通风", "#EF4444"


@dataclass
class ChannelFreshness:
    state: str  # "live" | "stale" | "historical" | "waiting" | "unsupported"
    age_sec: Optional[float] = None
    label: str = "等待首帧"


@dataclass
class EnvCardView:
    co2_text: str
    co2_sub: str
    co2_badge: str
    co2_badge_color: str
    temp_text: str
    temp_sub: str
    humi_text: str
    humi_sub: str
    freshness: ChannelFreshness
    is_demo: bool = False


@dataclass
class McuCardView:
    res_text: str
    page_text: str
    buf_text: str
    rtc_badge: str
    rtc_badge_color: str
    sub_text: str
    freshness: ChannelFreshness


class DisplayStateModel:
    """主窗口与系统托盘共享的实时/历史/过期与诊断状态模型。"""

    def __init__(
        self,
        clock: Callable[[], float] = time.monotonic,
        stale_sec: float = DEFAULT_STALE_SEC,
    ) -> None:
        self._clock = clock
        self._stale_sec = float(stale_sec)

        self.conn = ConnectionSnapshot()
        self.storage = StorageStatusSnapshot()
        self.last_backfill: Optional[BackfillSummary] = None
        self.last_backfill_ts: Optional[float] = None

        # 环境遥测 (0x83)
        self._env_value: Optional[dict] = None
        self._env_wall_ts: Optional[int] = None
        self._env_rx_mono: Optional[float] = None
        self._env_conn_gen: int = -1
        self._env_is_demo: bool = False

        # 单片机状态 (0x88)
        self._mcu_value: Optional[McuStatus] = None
        self._mcu_wall_ts: Optional[int] = None
        self._mcu_rx_mono: Optional[float] = None
        self._mcu_conn_gen: int = -1

    def load_historical_env(self, latest: Optional[dict]) -> None:
        """冷启动加载本地数据库最近记录；绝不标记为实时状态。"""
        if not latest:
            return
        self._env_value = {
            "co2_ppm": latest.get("co2_ppm"),
            "temp_c": latest.get("temp_c"),
            "humi_rh": latest.get("humi_rh"),
            "co2_valid": latest.get("co2_ppm") is not None,
            "trh_valid": (latest.get("temp_c") is not None and latest.get("humi_rh") is not None),
        }
        self._env_wall_ts = int(latest["ts"])
        self._env_rx_mono = None
        self._env_conn_gen = -1
        self._env_is_demo = False

    def on_connection_changed(self, snap: ConnectionSnapshot) -> None:
        prev_gen = self.conn.conn_gen
        prev_state = self.conn.state
        self.conn = snap
        # 断开/停止/切代次时，旧实时帧不再视为当前代次实时值
        if snap.state != "connected" or snap.conn_gen != prev_gen or prev_state != "connected":
            if snap.state != "connected":
                # 仅断开时保持历史值显示，清空实时单调计时
                pass

    def on_env_received(self, env: EnvTelemetry, wall_ts: int) -> None:
        self._env_value = {
            "co2_ppm": env.co2_ppm if env.co2_valid else None,
            "temp_c": env.temp_c if env.trh_valid else None,
            "humi_rh": env.humi_rh if env.trh_valid else None,
            "co2_valid": bool(env.co2_valid),
            "trh_valid": bool(env.trh_valid),
        }
        self._env_wall_ts = int(wall_ts)
        self._env_rx_mono = self._clock()
        self._env_conn_gen = self.conn.conn_gen
        self._env_is_demo = bool(env.is_demo)

    def on_mcu_status(self, status: McuStatus, wall_ts: Optional[int] = None) -> None:
        self._mcu_value = status
        self._mcu_wall_ts = int(time.time()) if wall_ts is None else int(wall_ts)
        self._mcu_rx_mono = self._clock()
        self._mcu_conn_gen = self.conn.conn_gen

    def on_storage_status(self, snap: StorageStatusSnapshot) -> None:
        self.storage = snap

    def on_backfill_completed(self, summary: BackfillSummary, wall_ts: Optional[float] = None) -> None:
        self.last_backfill = summary
        self.last_backfill_ts = time.time() if wall_ts is None else float(wall_ts)

    def env_freshness(self) -> ChannelFreshness:
        now_m = self._clock()
        if self.conn.state == "connected":
            if self._env_rx_mono is not None and self._env_conn_gen == self.conn.conn_gen:
                age = max(0.0, now_m - self._env_rx_mono)
                if age < self._stale_sec:
                    return ChannelFreshness("live", age, f"{int(age)} 秒前更新")
                return ChannelFreshness("stale", age, f"环境上报已停 {int(age)} 秒")
            if self._env_value is not None:
                return ChannelFreshness("historical", None, "等待新连接首帧（显示历史值）")
            return ChannelFreshness("waiting", None, "等待首帧")
        if self._env_value is not None:
            return ChannelFreshness("historical", None, "历史值")
        return ChannelFreshness("waiting", None, "等待设备上报")

    def mcu_freshness(self) -> ChannelFreshness:
        now_m = self._clock()
        if self.conn.state == "connected":
            fw = parse_fw_version(self.conn.fw_version)
            if fw is not None and fw < (2, 9, 6):
                return ChannelFreshness("unsupported", None, "当前固件不支持 0x88 状态上报")
            if self._mcu_rx_mono is not None and self._mcu_conn_gen == self.conn.conn_gen:
                age = max(0.0, now_m - self._mcu_rx_mono)
                if age < self._stale_sec:
                    return ChannelFreshness("live", age, f"{int(age)} 秒前更新")
                return ChannelFreshness("stale", age, f"状态上报已停 {int(age)} 秒")
            if self._mcu_value is not None:
                return ChannelFreshness("historical", None, "等待首帧（显示历史状态）")
            return ChannelFreshness("waiting", None, "等待首帧")
        if self._mcu_value is not None:
            return ChannelFreshness("historical", None, "历史状态")
        return ChannelFreshness("waiting", None, "等待设备上报")

    def get_env_view(self) -> EnvCardView:
        fresh = self.env_freshness()
        val = self._env_value
        if val is None or self._env_wall_ts is None:
            return EnvCardView(
                co2_text="--",
                co2_sub=fresh.label,
                co2_badge="",
                co2_badge_color="#334155",
                temp_text="--",
                temp_sub=fresh.label,
                humi_text="--",
                humi_sub=fresh.label,
                freshness=fresh,
            )

        co2 = val["co2_ppm"]
        temp_c = val["temp_c"]
        humi_rh = val["humi_rh"]
        co2_valid = val["co2_valid"]
        trh_valid = val["trh_valid"]

        co2_txt = str(co2) if (co2_valid and co2 is not None) else "--"
        temp_txt = f"{temp_c:.1f}" if (trh_valid and temp_c is not None) else "--"
        humi_txt = f"{humi_rh:.1f}" if (trh_valid and humi_rh is not None) else "--"

        save_warn = ""
        if not self.storage.healthy and fresh.state == "live":
            save_warn = f" · 未保存({self.storage.unsaved_count})"

        if fresh.state == "live":
            t_s = format_wall_datetime(self._env_wall_ts, include_date=False)
            if self._env_is_demo:
                badge, bcol = "DEMO", "#7C3AED"
                sub_common = f"演示值 · {t_s}（不入真实库）"
            else:
                if co2_valid and co2 is not None:
                    badge, bcol = co2_live_level(co2)
                else:
                    badge, bcol = "无效", "#64748B"
                sub_common = f"实时 · {t_s}{save_warn}"
            co2_sub = sub_common if co2_valid else f"传感器预热/无效 · {t_s}"
            trh_sub = sub_common if trh_valid else f"无效 · {t_s}"
        elif fresh.state == "stale":
            dt_s = format_wall_datetime(self._env_wall_ts, include_date=True)
            badge, bcol = "已过期", "#B45309"
            co2_sub = f"已过期（{int(fresh.age_sec or 0)}s）· {dt_s}"
            trh_sub = co2_sub
        else:
            dt_s = format_wall_datetime(self._env_wall_ts, include_date=True)
            badge, bcol = "历史值", "#475569"
            co2_sub = f"历史值 · {dt_s}"
            trh_sub = co2_sub

        return EnvCardView(
            co2_text=co2_txt,
            co2_sub=co2_sub,
            co2_badge=badge,
            co2_badge_color=bcol,
            temp_text=temp_txt,
            temp_sub=trh_sub,
            humi_text=humi_txt,
            humi_sub=trh_sub,
            freshness=fresh,
            is_demo=self._env_is_demo,
        )

    def get_mcu_view(self) -> McuCardView:
        fresh = self.mcu_freshness()
        st = self._mcu_value
        if fresh.state == "unsupported":
            return McuCardView(
                res_text="CPU --%  |  RAM --%  |  Flash --%",
                page_text="页面：--  |  运行：--",
                buf_text="离线缓存：当前固件不支持",
                rtc_badge="不支持",
                rtc_badge_color="#475569",
                sub_text=fresh.label,
                freshness=fresh,
            )
        if st is None:
            return McuCardView(
                res_text="CPU --%  |  RAM --%  |  Flash --%",
                page_text="页面：--  |  运行：--",
                buf_text="离线缓存：热 -- / 冷 --",
                rtc_badge="等待首帧" if fresh.state == "waiting" else "RTC --",
                rtc_badge_color="#334155",
                sub_text=fresh.label,
                freshness=fresh,
            )

        s = max(0, int(st.uptime_s))
        days, rem = divmod(s, 86400)
        hrs, rem = divmod(rem, 3600)
        mins, secs = divmod(rem, 60)
        up_str = f"{days}d {hrs:02d}:{mins:02d}:{secs:02d}" if days > 0 else f"{hrs:02d}:{mins:02d}:{secs:02d}"

        if fresh.state == "live":
            rtc_badge = f"{st.rtc_source_name} 已校时" if st.rtc_synced else f"{st.rtc_source_name} 未校时"
            rtc_col = "#0F766E" if st.rtc_synced else "#B45309"
            sub_txt = fresh.label
        elif fresh.state == "stale":
            rtc_badge = "已过期"
            rtc_col = "#B45309"
            dt_s = format_wall_datetime(self._mcu_wall_ts or 0, include_date=True)
            sub_txt = f"已过期（{int(fresh.age_sec or 0)}s）· {dt_s}"
        else:
            rtc_badge = "历史状态"
            rtc_col = "#475569"
            dt_s = format_wall_datetime(self._mcu_wall_ts or 0, include_date=True)
            sub_txt = f"历史状态 · {dt_s}"

        return McuCardView(
            res_text=f"CPU {st.cpu_pct}%  |  RAM {st.ram_pct}%  |  Flash {st.flash_pct}%",
            page_text=f"页面：{st.page_name}  |  运行：{up_str}",
            buf_text=f"离线缓存：热 {st.hot_count}/180  |  冷 {st.cold_count}/600",
            rtc_badge=rtc_badge,
            rtc_badge_color=rtc_col,
            sub_text=sub_txt,
            freshness=fresh,
        )

    def format_tray_tooltip(self) -> str:
        state_cn = {
            "connected": "已连接",
            "connecting": "连接中",
            "disconnected": "未连接",
            "stopped": "已停止",
        }.get(self.conn.state, "未知")
        ev = self.get_env_view()
        head = f"桌面四季 · {state_cn} ({self.conn.endpoint})"
        if ev.freshness.state == "stale":
            head += f" · {ev.freshness.label}"
        lines = [head]
        if self._env_value is not None:
            t_s = f"{ev.temp_text}°C" if ev.temp_text != "--" else "--"
            h_s = f"{ev.humi_text}%" if ev.humi_text != "--" else "--"
            c_s = f"{ev.co2_text} ppm" if ev.co2_text != "--" else "--"
            tag = "实时" if ev.freshness.state == "live" else ("已过期" if ev.freshness.state == "stale" else "历史值")
            if ev.is_demo and ev.freshness.state == "live":
                tag = "DEMO"
            lines.append(f"[{tag}] 温度 {t_s} | 湿度 {h_s} | CO₂ {c_s}")
            if ev.freshness.state != "live" and self._env_wall_ts is not None:
                lines.append(f"记录时间：{format_wall_datetime(self._env_wall_ts, include_date=True)}")
        else:
            lines.append(f"环境读数：{ev.freshness.label}")
        if not self.storage.healthy:
            lines.append(f"存储告警：未保存 {self.storage.unsaved_count} 条")
        return "\n".join(lines)

    def format_backfill_summary_short(self) -> str:
        bf = self.last_backfill
        if bf is None:
            return "补传：暂无记录"
        t_part = ""
        if self.last_backfill_ts:
            t_part = f" ({datetime.datetime.fromtimestamp(self.last_backfill_ts).strftime('%H:%M:%S')})"
        if bf.ok:
            if bf.inserted == 0:
                return f"补传完成{t_part}：无新增（重复 {bf.duplicates}，跳过 {bf.skipped}）"
            extra = []
            if bf.duplicates:
                extra.append(f"重复 {bf.duplicates}")
            if bf.skipped:
                extra.append(f"跳过 {bf.skipped}")
            if bf.overwritten_batches:
                extra.append(f"覆盖批次 {bf.overwritten_batches}")
            ex_s = f"（{'，'.join(extra)}）" if extra else ""
            return f"补传完成{t_part}：新增 {bf.inserted} 条{ex_s}"
        return f"补传未完成{t_part}：{sanitize_diagnostic_text(bf.error or bf.termination_reason)}（已入库 {bf.inserted}）"

    def format_diagnostics_report(self) -> str:
        """生成脱敏后的诊断摘要，供详情弹窗展示与剪贴板复制。"""
        ev = self.get_env_view()
        mv = self.get_mcu_view()
        last_ok = (
            format_wall_datetime(int(self.conn.last_connected_ts), include_date=True)
            if self.conn.last_connected_ts > 0
            else "尚无成功连接"
        )
        lines = [
            "=== 桌面四季 · 连接与同步诊断（已脱敏）===",
            f"连接状态：{self.conn.state} | 模式：{self.conn.mode} ({self.conn.tls_mode})",
            f"目标端点：{sanitize_diagnostic_text(self.conn.endpoint)}",
            f"固件版本：{self.conn.fw_version}",
            f"上次连通：{last_ok}",
            f"状态说明：{sanitize_diagnostic_text(self.conn.message)}",
        ]
        if self.conn.last_error:
            lines.append(f"最近错误：{sanitize_diagnostic_text(self.conn.last_error)}")
        if self.conn.next_retry_sec > 0 and self.conn.state == "disconnected":
            lines.append(f"重试计划：约 {self.conn.next_retry_sec:.0f} 秒后自动重连")
        lines.append(f"环境遥测 (0x83)：{ev.freshness.state} ({ev.freshness.label})")
        lines.append(f"单片机状态 (0x88)：{mv.freshness.state} ({mv.freshness.label})")

        st = self.storage
        if st.healthy:
            lines.append(f"本地存储：正常（待写实时 {st.pending_live}，待写补传 {st.pending_backfill}）")
        else:
            lines.append(
                f"本地存储：异常（未保存 {st.unsaved_count}，丢弃 {st.dropped_count}）"
                f" - {sanitize_diagnostic_text(st.last_error)}"
            )

        bf = self.last_backfill
        if bf is None:
            lines.append("最近补传：尚未执行")
        else:
            lines.append(
                f"最近补传：ok={bf.ok} | 原因={bf.termination_reason} | "
                f"新增={bf.inserted} 重复={bf.duplicates} 跳过={bf.skipped} 覆盖批次={bf.overwritten_batches}"
            )
            if bf.hot_dropped or bf.cold_dropped:
                lines.append(
                    f"设备累计环覆盖计数（非本次丢失）：热环 {bf.hot_dropped}，冷环 {bf.cold_dropped}"
                )
            if bf.error:
                lines.append(f"补传错误：{sanitize_diagnostic_text(bf.error)}")
        return "\n".join(lines)
