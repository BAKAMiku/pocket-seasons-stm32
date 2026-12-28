"""
读取 MiniSTM32 当前红外接收与解码诊断快照（CMD_GET_DIAG = 0x0B -> CMD_IR_DIAG = 0x84）

用法示例：
  python read_ir_diag.py                # 读取一次当前状态并退出
  python read_ir_diag.py --watch        # 每 0.5 秒持续监控（按 Ctrl+C 退出）
  python read_ir_diag.py --port COM3    # 指定串口号

注意：若 pc_monitor.py 正在占用同一个串口，请先停止后再运行本脚本。
打开串口前强制设置 DTR=False & RTS=False，避免正点原子一键下载电路误复位黑屏。
"""

from __future__ import annotations

import argparse
import sys
import time
from typing import Optional

import serial
from serial.tools import list_ports

from protocol import Cmd, FrameParser, IrDiag, build_get_diag, parse_ir_diag, parse_ir_pulses

KNOWN_VIDS = (0x0483, 0x303A, 0x1A86)


def find_target_port(explicit: Optional[str]) -> Optional[str]:
    if explicit:
        return explicit
    for p in list_ports.comports():
        if p.vid in KNOWN_VIDS:
            return p.device
    return None


def fmt_age(age_ms: int) -> str:
    if age_ms == 0xFFFFFFFF:
        return "never"
    if age_ms < 1000:
        return f"{age_ms}ms ago"
    return f"{age_ms / 1000.0:.1f}s ago"


def format_ir_diag(d: IrDiag) -> str:
    lines = [
        f"PAGE       : P{d.page + 1}/8 | PA1={'HIGH' if d.pin_high else 'LOW'}",
        f"COUNTERS   : F={d.frame_count}  R={d.repeat_count}  E={d.error_count}  EDG={d.edge_count}  GLT={d.glitch_count}",
        f"LAST ERR   : {d.error_name} ({fmt_age(d.last_err_age_ms)}) | BITS={d.last_bits}/32 | RAW=0x{d.last_raw_bits:08X}",
        f"TIMING     : LEADER={d.last_leader_low_us}us / {d.last_leader_hi_us}us | LAST_PULSE={d.last_low_us}us / {d.last_high_us}us",
        f"LAST EDGE  : {fmt_age(d.last_edge_age_ms)}",
    ]
    if d.has_event:
        tag = "REPEAT" if d.is_repeat else "NEW"
        lines.append(
            f"LAST KEY   : {d.key_name} [{tag}] | ADDR=0x{d.last_addr:04X} | CMD=0x{d.last_cmd:02X}"
        )
    else:
        lines.append("LAST KEY   : (none decoded yet)")
    return "\n".join(lines)


def query_once(ser: serial.Serial, parser: FrameParser, seq: int, timeout_s: float = 0.8) -> Optional[IrDiag]:
    ser.write(build_get_diag(seq))
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        chunk = ser.read(max(1, ser.in_waiting))
        if chunk:
            for frame in parser.feed(chunk):
                if frame.cmd == Cmd.IR_DIAG:
                    return parse_ir_diag(frame.payload)
        else:
            time.sleep(0.01)
    return None


def query_pulses(ser: serial.Serial, parser: FrameParser, seq: int, timeout_s: float = 0.8) -> Optional[list[tuple[bool, int]]]:
    ser.write(build_get_diag(seq, topic=2))
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        chunk = ser.read(max(1, ser.in_waiting))
        if chunk:
            for frame in parser.feed(chunk):
                if frame.cmd == Cmd.IR_PULSES:
                    return parse_ir_pulses(frame.payload)
        else:
            time.sleep(0.01)
    return None


def main() -> int:
    ap = argparse.ArgumentParser(description="Read MiniSTM32 IR diagnostic snapshot over serial")
    ap.add_argument("--port", type=str, default=None, help="指定串口号（默认自动探测）")
    ap.add_argument("--baud", type=int, default=115200, help="波特率（默认 115200）")
    ap.add_argument("--watch", action="store_true", help="持续轮询模式")
    ap.add_argument("--pulses", action="store_true", help="额外打印最近捕获的原始脉冲波形序列")
    ap.add_argument("--interval", type=float, default=0.5, help="watch 模式轮询间隔秒数")
    args = ap.parse_args()

    port_name = find_target_port(args.port)
    if not port_name:
        print("[ERR] 未找到 STM32 串口，请检查 USB_232 连接。", file=sys.stderr)
        return 1

    ser = serial.Serial()
    ser.port = port_name
    ser.baudrate = args.baud
    ser.timeout = 0.05
    ser.write_timeout = 0.2
    ser.dtr = False
    ser.rts = False

    try:
        ser.open()
    except (serial.SerialException, OSError) as exc:
        print(f"[ERR] 无法打开 {port_name}: {exc}（若 pc_monitor.py 正在运行，请先停止）", file=sys.stderr)
        return 2

    parser = FrameParser()
    seq = 0
    try:
        with ser:
            ser.reset_input_buffer()
            while True:
                diag = query_once(ser, parser, seq)
                seq = (seq + 1) & 0xFF
                if diag is None:
                    print(f"[WARN] {port_name} 未返回 CMD_IR_DIAG (0x84)，请确认固件已更新。", file=sys.stderr)
                    if not args.watch:
                        return 3
                else:
                    if args.watch:
                        print(f"--- [{time.strftime('%H:%M:%S')}] {port_name} ---")
                    print(format_ir_diag(diag), flush=True)
                    if args.pulses:
                        pulses = query_pulses(ser, parser, seq)
                        seq = (seq + 1) & 0xFF
                        if pulses is None:
                            print("[WARN] 未收到 CMD_IR_PULSES (0x85)", flush=True)
                        else:
                            print(f"PULSES ({len(pulses)}):", flush=True)
                            tokens = [f"{'L' if is_low else 'H'}{dur}" for is_low, dur in pulses]
                            for i in range(0, len(tokens), 12):
                                print("  " + " ".join(tokens[i : i + 12]), flush=True)
                    if not args.watch:
                        return 0
                time.sleep(max(0.1, args.interval))
    except KeyboardInterrupt:
        return 0


if __name__ == "__main__":
    sys.exit(main())
