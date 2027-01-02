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
CLOUD_NORMAL_MAX_AGE_SEC = 120.0
CLOUD_DELAYED_MAX_AGE_SEC = 300.0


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
    """GB/T 18883-2022《室内空气质量标准》CO2 分级（标准限值 <= 1000 ppm）。"""
    if co2_ppm is None:
        return "无效", "#64748B"
    if co2_ppm <= 1000:
        return "空气优", "#22C55E"
    if co2_ppm <= 1500:
        return "空气良", "#84CC16"
    if co2_ppm <= 2000:
        return "轻度污染", "#F59E0B"
    return "中度污染", "#F97316"


def pm25_live_level(pm25: Optional[int]) -> Tuple[str, str]:
    """GB 3095-2012 / HJ 633-2012 PM2.5 24h 分指数分级。"""
    if pm25 is None:
        return "预热/无效", "#64748B"
    if pm25 <= 35:
        return "优", "#22C55E"
    if pm25 <= 75:
        return "良", "#84CC16"
    if pm25 <= 115:
        return "轻度污染", "#F59E0B"
    if pm25 <= 150:
        return "中度污染", "#F97316"
    if pm25 <= 250:
        return "重度污染", "#EF4444"
    return "严重污染", "#991B1B"


def _co2_gb_grade(co2_ppm: int) -> int:
    # GB/T 18883-2022: <=1000 ppm 达标(优); 1001..1500 良; 1501..2000 轻度污染; >2000 中度污染
    if co2_ppm <= 1000:
        return 0
    if co2_ppm <= 1500:
        return 1
    if co2_ppm <= 2000:
        return 2
    return 3


def _pm25_gb_grade(pm25: int) -> int:
    # GB 3095-2012 / HJ 633-2012 (24h 平均断点): 35 / 75 / 115 / 150 / 250 ug/m3
    if pm25 <= 35:
        return 0
    if pm25 <= 75:
        return 1
    if pm25 <= 115:
        return 2
    if pm25 <= 150:
        return 3
    if pm25 <= 250:
        return 4
    return 5


def _pm10_gb_grade(pm10: int) -> int:
    # GB 3095-2012 / HJ 633-2012 (24h 平均断点): 50 / 150 / 250 / 350 / 420 ug/m3
    if pm10 <= 50:
        return 0
    if pm10 <= 150:
        return 1
    if pm10 <= 250:
        return 2
    if pm10 <= 350:
        return 3
    if pm10 <= 420:
        return 4
    return 5


_GB_GRADES: Tuple[Tuple[str, str, str], ...] = (
    ("空气优", "优", "#22C55E"),      # 一级：绿 (HJ 633-2012)
    ("空气良", "良", "#EAB308"),      # 二级：黄 (HJ 633-2012)
    ("轻度污染", "轻度污染", "#F97316"),  # 三级：橙 (HJ 633-2012)
    ("中度污染", "中度污染", "#EF4444"),  # 四级：红 (HJ 633-2012)
    ("重度污染", "重度污染", "#A855F7"),  # 五级：紫 (HJ 633-2012)
    ("严重污染", "严重污染", "#C81E4E"),  # 六级：褐红/酒红 (HJ 633-2012 暗色适配)
)


def co2_gb_color(co2_ppm: Optional[int], default_color: str = "#94A3B8") -> str:
    """按 GB/T 18883-2022 分级返回 CO2 数字颜色（与 HJ 633-2012 色阶统一）。"""
    if co2_ppm is None:
        return default_color
    return _GB_GRADES[_co2_gb_grade(int(co2_ppm))][2]


def pm25_gb_color(pm25: Optional[int], default_color: str = "#94A3B8") -> str:
    """按 GB 3095-2012 / HJ 633-2012 六级标准返回 PM2.5 数字颜色。"""
    if pm25 is None:
        return default_color
    return _GB_GRADES[_pm25_gb_grade(int(pm25))][2]


def pm10_gb_color(pm10: Optional[int], default_color: str = "#94A3B8") -> str:
    """按 GB 3095-2012 / HJ 633-2012 六级标准返回 PM10 数字颜色。"""
    if pm10 is None:
        return default_color
    return _GB_GRADES[_pm10_gb_grade(int(pm10))][2]


def gb_air_quality_level(
    co2_ppm: Optional[int],
    pm25: Optional[int],
    pm10: Optional[int],
) -> Tuple[str, str, str]:
    """
    综合空气质量国标判定（木桶效应/首要污染物原则）：
      - CO2：GB/T 18883-2022（<=1000 ppm 优，<=1500 良，<=2000 轻度污染，>2000 中度污染）
      - PM2.5 / PM10：GB 3095-2012 & HJ 633-2012 六级标准
    返回 (展示标签, 颜色, 悬停说明)。
    """
    items: list[Tuple[str, int, str]] = []
    if co2_ppm is not None:
        g = _co2_gb_grade(int(co2_ppm))
        items.append(("CO₂", g, f"CO₂：{int(co2_ppm)} ppm（{_GB_GRADES[g][1]}，国标限值 ≤1000）"))
    if pm25 is not None:
        g = _pm25_gb_grade(int(pm25))
        items.append(("PM2.5", g, f"PM2.5：{int(pm25)} µg/m³（{_GB_GRADES[g][1]}，一级 ≤35 / 二级 ≤75）"))
    if pm10 is not None:
        g = _pm10_gb_grade(int(pm10))
        items.append(("PM10", g, f"PM10：{int(pm10)} µg/m³（{_GB_GRADES[g][1]}，一级 ≤50 / 二级 ≤150）"))

    if not items:
        return "无效", "#64748B", "依据 GB/T 18883-2022 与 GB 3095-2012：暂无有效空气质量通道"

    worst = max(g for _, g, _ in items)
    base_label, _, color = _GB_GRADES[worst]
    if worst == 0:
        label = base_label
    else:
        primaries = [name for name, g, _ in items if g == worst]
        label = f"{base_label} · {'/'.join(primaries)}"

    tip_lines = [
        "综合空气质量（依据 GB/T 18883-2022 & GB 3095-2012 / HJ 633-2012）",
        *[desc for _, _, desc in items],
    ]
    return label, color, "\n".join(tip_lines)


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
    co2_rich_text: str = ""
    pm_text: str = "--"
    pm_rich_text: str = ""
    pm_sub: str = "等待设备上报"
    pm_badge: str = ""
    pm_badge_color: str = "#334155"
    air_badge: str = "等待数据"
    air_badge_color: str = "#64748B"
    air_tooltip: str = "依据 GB/T 18883-2022 与 GB 3095-2012：等待设备上报"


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
        wall_clock: Callable[[], float] = time.time,
    ) -> None:
        self._clock = clock
        self._wall_clock = wall_clock
        self._stale_sec = float(stale_sec)

        self.conn = ConnectionSnapshot()
        self.storage = StorageStatusSnapshot()
        self.last_backfill: Optional[BackfillSummary] = None
        self.last_backfill_ts: Optional[float] = None

        # 云端模式状态（v1.3 §6.2 / P0-4 / CR10）
        self._cloud_mode_enabled: bool = False
        self._cloud_sync_ok: bool = False
        self._cloud_last_error: str = ""
        self._cloud_latest_sample_ts: Optional[int] = None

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
            "pm25": latest.get("pm25"),
            "pm10": latest.get("pm10"),
            "co2_valid": latest.get("co2_ppm") is not None,
            "trh_valid": (latest.get("temp_c") is not None and latest.get("humi_rh") is not None),
            "pm_valid": (latest.get("pm25") is not None or latest.get("pm10") is not None),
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
            "pm25": env.pm25 if env.pm_valid else None,
            "pm10": env.pm10 if env.pm_valid else None,
            "co2_valid": bool(env.co2_valid),
            "trh_valid": bool(env.trh_valid),
            "pm_valid": bool(env.pm_valid),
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

    def set_cloud_mode(self, enabled: bool) -> None:
        self._cloud_mode_enabled = bool(enabled)

    def on_cloud_sync_update(
        self,
        *,
        ok: bool,
        last_error: str = "",
        latest_sample: Optional[dict] = None,
    ) -> None:
        """
        更新云同步状态与云端最新样本（v1.3 §6.2 / CR10）：
        - 旧补传批次绝不刷新实时采样年龄，也绝不覆盖较新的局域网实时读数。
        """
        self._cloud_sync_ok = bool(ok)
        self._cloud_last_error = sanitize_diagnostic_text(last_error) if last_error else ""
        if latest_sample and latest_sample.get("ts") is not None:
            sample_ts = int(latest_sample["ts"])
            if self._cloud_latest_sample_ts is None or sample_ts > self._cloud_latest_sample_ts:
                self._cloud_latest_sample_ts = sample_ts
            # 仅当无更新的本地/局域网读数时才更新展示值（绝不让旧批次覆盖较新局域网读数）
            if self._env_wall_ts is None or sample_ts > self._env_wall_ts:
                self._env_value = {
                    "co2_ppm": latest_sample.get("co2"),
                    "temp_c": latest_sample.get("temp_c"),
                    "humi_rh": latest_sample.get("humi_rh"),
                    "pm25": latest_sample.get("pm25"),
                    "pm10": latest_sample.get("pm10"),
                    "co2_valid": latest_sample.get("co2") is not None,
                    "trh_valid": (
                        latest_sample.get("temp_c") is not None
                        and latest_sample.get("humi_rh") is not None
                    ),
                    "pm_valid": (
                        latest_sample.get("pm25") is not None
                        or latest_sample.get("pm10") is not None
                    ),
                }
                self._env_wall_ts = sample_ts
                self._env_is_demo = False

    def env_freshness(self) -> ChannelFreshness:
        now_m = self._clock()
        # 1) 局域网实时最高优先（<= 15s）
        if self.conn.state == "connected":
            if self._env_rx_mono is not None and self._env_conn_gen == self.conn.conn_gen:
                age = max(0.0, now_m - self._env_rx_mono)
                if age < self._stale_sec:
                    return ChannelFreshness("live", age, f"{int(age)} 秒前更新")
                if not self._cloud_mode_enabled:
                    return ChannelFreshness("stale", age, f"环境上报已停 {int(age)} 秒")

        # 2) 云端 5 级时效分级（v1.3 §6.2 / P0-4）
        if self._cloud_mode_enabled:
            if self._cloud_sync_ok and self._cloud_latest_sample_ts is not None:
                cloud_age = max(0.0, float(self._wall_clock()) - float(self._cloud_latest_sample_ts))
                if cloud_age <= CLOUD_NORMAL_MAX_AGE_SEC:
                    return ChannelFreshness("cloud_normal", cloud_age, f"云端正常 · {int(cloud_age)} 秒前")
                if cloud_age <= CLOUD_DELAYED_MAX_AGE_SEC:
                    return ChannelFreshness("cloud_delayed", cloud_age, f"云端延迟 · {int(cloud_age)} 秒前")
                return ChannelFreshness("sampling_interrupted", cloud_age, f"采样中断 · {int(cloud_age)} 秒无新样本")
            if self._env_value is not None:
                err_part = f"（{self._cloud_last_error}）" if self._cloud_last_error else ""
                return ChannelFreshness("historical", None, f"本地历史{err_part}")
            return ChannelFreshness("waiting", None, "等待云端同步")

        if self.conn.state == "connected":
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
                pm_text="--",
                pm_sub=fresh.label,
                pm_badge="",
                pm_badge_color="#334155",
                air_badge="等待数据",
                air_badge_color="#64748B",
                air_tooltip="依据 GB/T 18883-2022 与 GB 3095-2012：等待设备上报",
            )

        co2 = val["co2_ppm"]
        temp_c = val["temp_c"]
        humi_rh = val["humi_rh"]
        pm25 = val.get("pm25")
        pm10 = val.get("pm10")
        co2_valid = val["co2_valid"]
        trh_valid = val["trh_valid"]
        pm_valid = bool(val.get("pm_valid", False))

        co2_txt = str(co2) if (co2_valid and co2 is not None) else "--"
        temp_txt = f"{temp_c:.1f}" if (trh_valid and temp_c is not None) else "--"
        humi_txt = f"{humi_rh:.1f}" if (trh_valid and humi_rh is not None) else "--"
        if pm_valid and pm25 is not None and pm10 is not None:
            pm_txt = f"{pm25} / {pm10}"
        elif pm_valid and pm25 is not None:
            pm_txt = f"{pm25} / --"
        else:
            pm_txt = "--"

        save_warn = ""
        if not self.storage.healthy and fresh.state == "live":
            save_warn = f" · 未保存({self.storage.unsaved_count})"

        co2_rich_txt = ""
        pm_rich_txt = ""
        if fresh.state in ("live", "cloud_normal"):
            t_s = format_wall_datetime(self._env_wall_ts, include_date=False)
            if self._env_is_demo:
                badge, bcol = "DEMO", "#7C3AED"
                pm_badge, pm_bcol = "DEMO", "#7C3AED"
                air_badge, air_bcol, air_tip = "DEMO", "#7C3AED", "当前为演示数据（不计入真实历史）"
                sub_common = f"演示值 · {t_s}（不入真实库）"
            else:
                air_badge, air_bcol, air_tip = gb_air_quality_level(
                    co2 if co2_valid else None,
                    pm25 if pm_valid else None,
                    pm10 if pm_valid else None,
                )
                badge, bcol = air_badge, air_bcol
                pm_badge, pm_bcol = pm25_live_level(pm25 if pm_valid else None)
                if co2_valid and co2 is not None:
                    co2_rich_txt = f"<span style='color:{co2_gb_color(co2)};'>{co2}</span>"
                if pm_valid and (pm25 is not None or pm10 is not None):
                    p25_html = (
                        f"<span style='color:{pm25_gb_color(pm25)};'>{pm25}</span>"
                        if pm25 is not None
                        else "<span style='color:#94A3B8;'>--</span>"
                    )
                    p10_html = (
                        f"<span style='color:{pm10_gb_color(pm10)};'>{pm10}</span>"
                        if pm10 is not None
                        else "<span style='color:#94A3B8;'>--</span>"
                    )
                    pm_rich_txt = f"{p25_html}<span style='color:#94A3B8;'> / </span>{p10_html}"
                sub_common = fresh.label if fresh.state == "cloud_normal" else (save_warn.lstrip(" ·") if save_warn else "")
            co2_sub = sub_common if co2_valid else f"传感器预热/无效 · {t_s}"
            trh_sub = sub_common if trh_valid else f"无效 · {t_s}"
            pm_sub = sub_common if pm_valid else f"预热/休眠中 · {t_s}"
        elif fresh.state in ("stale", "cloud_delayed", "sampling_interrupted"):
            dt_s = format_wall_datetime(self._env_wall_ts, include_date=True)
            badge = "云端延迟" if fresh.state == "cloud_delayed" else ("采样中断" if fresh.state == "sampling_interrupted" else "已过期")
            bcol = "#D97706" if fresh.state == "cloud_delayed" else ("#DC2626" if fresh.state == "sampling_interrupted" else "#B45309")
            pm_badge, pm_bcol = badge, bcol
            air_badge, air_bcol = badge, bcol
            air_tip = f"{badge}（{int(fresh.age_sec or 0)}s）· 最近记录 {dt_s}"
            co2_sub = f"{badge}（{int(fresh.age_sec or 0)}s）· {dt_s}"
            trh_sub = co2_sub
            pm_sub = co2_sub
        else:
            dt_s = format_wall_datetime(self._env_wall_ts, include_date=True)
            badge, bcol = "历史值", "#475569"
            pm_badge, pm_bcol = "历史值", "#475569"
            air_badge, air_bcol = "历史值", "#475569"
            air_tip = f"当前展示历史记录 · {dt_s}（非实时空气质量评价）"
            co2_sub = f"历史值 · {dt_s}"
            trh_sub = co2_sub
            pm_sub = co2_sub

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
            co2_rich_text=co2_rich_txt,
            pm_text=pm_txt,
            pm_rich_text=pm_rich_txt,
            pm_sub=pm_sub,
            pm_badge=pm_badge,
            pm_badge_color=pm_bcol,
            air_badge=air_badge,
            air_badge_color=air_bcol,
            air_tooltip=air_tip,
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
        if self._env_value is not None:
            t_s = f"{ev.temp_text}°C" if ev.temp_text != "--" else "--"
            h_s = f"{ev.humi_text}%" if ev.humi_text != "--" else "--"
            c_s = f"{ev.co2_text} ppm" if ev.co2_text != "--" else "--"
            tag = "实时" if ev.freshness.state == "live" else ("已过期" if ev.freshness.state == "stale" else "历史值")
            if ev.is_demo and ev.freshness.state == "live":
                tag = "DEMO"
            head = f"桌面四季 · {state_cn} [{tag}]"
            if ev.freshness.state == "stale":
                head += f" · {ev.freshness.label}"
            lines = [
                head,
                f"温度：{t_s}",
                f"湿度：{h_s}",
                f"CO₂：{c_s}",
            ]
            if ev.pm_text != "--":
                lines.append(f"PM2.5/PM10：{ev.pm_text} µg/m³")
            if ev.freshness.state != "live" and self._env_wall_ts is not None:
                lines.append(f"记录时间：{format_wall_datetime(self._env_wall_ts, include_date=True)}")
        else:
            head = f"桌面四季 · {state_cn}"
            lines = [head, f"环境读数：{ev.freshness.label}"]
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
