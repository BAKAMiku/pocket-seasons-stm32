"""
桌面四季（Pocket Seasons）板载 RTC 诊断读取工具（CMD_GET_DIAG topic=3 -> CMD_RTC_DIAG 0x86）。

用法示例：
  python read_rtc_diag.py --tcp 192.168.31.137:9527
  python read_rtc_diag.py --port COM3
"""

from __future__ import annotations

import argparse
import sys
import time

from pc_monitor import _read_link_nonblocking
from protocol import Cmd, FrameParser, build_get_diag, parse_rtc_diag
from transport import SerialTransport, TcpTlsTransport, parse_host_port

WEEK_NAMES = ("MON", "TUE", "WED", "THU", "FRI", "SAT", "SUN")


def query_rtc_diag(link, timeout_s: float = 2.0):
    parser = FrameParser()
    link.write(build_get_diag(seq=1, topic=3))
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        raw = _read_link_nonblocking(link)
        if raw:
            for frame in parser.feed(raw):
                if frame.cmd == Cmd.RTC_DIAG:
                    diag = parse_rtc_diag(frame.payload)
                    if diag is not None:
                        return diag
        time.sleep(0.02)
    return None


def main() -> int:
    ap = argparse.ArgumentParser(description="读取 MiniSTM32 板载 RTC 诊断快照 (0x86)")
    ap.add_argument("--tcp", type=str, default=None, help="Wi-Fi 无线桥地址 HOST:PORT")
    ap.add_argument("--port", type=str, default=None, help="有线串口号（如 COM3）")
    ap.add_argument("--baud", type=int, default=115200, help="串口波特率")
    args = ap.parse_args()

    if args.tcp:
        host, port = parse_host_port(args.tcp)
        link = TcpTlsTransport(host=host, port=port, connect_timeout=2.5)
    elif args.port:
        link = SerialTransport(port=args.port, baudrate=args.baud)
    else:
        print("请指定 --tcp HOST:PORT 或 --port COMx", file=sys.stderr)
        return 2

    with link:
        d = query_rtc_diag(link)
        if d is None:
            print("[ERR] 未收到 0x86 CMD_RTC_DIAG 回复（请确认已烧录 FW v2.9.5+ 且链路未被占用）", file=sys.stderr)
            return 1
        wk = WEEK_NAMES[d.weekday % 7]
        print(
            f"[RTC] source={d.source_name}({d.source}) ready={int(d.ready)} "
            f"synced={int(d.synced)} dtValid={int(d.dt_valid)}"
        )
        print(
            f"      DR1=0x{d.dr1:04X} DR2=0x{d.dr2:04X} BDCR=0x{d.bdcr:08X} CNT={d.counter}"
        )
        print(
            f"      DateTime={d.year:04d}-{d.month:02d}-{d.day:02d} {wk} "
            f"{d.hour:02d}:{d.minute:02d}:{d.second:02d}"
        )
    return 0


if __name__ == "__main__":
    sys.exit(main())
