#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Command-line client for the STM32 PWM fan controller (USB CDC).

Examples:
    fanctl.py get
    fanctl.py set 2 40
    fanctl.py set all 60
    fanctl.py mode 3 dc
    fanctl.py dcfreq 3 50      # dc-mode supply chop frequency in Hz, 5-1000
    fanctl.py auto on          # board runs its own NTC curve, no host needed
    fanctl.py watch            # print status every second; keeps failsafe from tripping
    fanctl.py fwver            # build identity: fanny_<x.y.z>_<short git hash>

The firmware returns all fans to 100 % when it hears nothing for 20 s,
so a control daemon must send a command (e.g. `ping`) more often than that.
Unless `auto` mode is on: the board then drives duty from its own NTC
curve and ignores host silence entirely (see `fanctl.py auto on`).
"""
import argparse
import sys
import time

import serial

import usb_port

DEFAULT_PORT = "/dev/ttyACM0"


class FanController:
    def __init__(self, port, timeout=1.0):
        self.ser = serial.Serial(port, 115200, timeout=timeout)
        self.ser.reset_input_buffer()

    def command(self, line):
        """Send one command; return its output lines. Raises RuntimeError on 'err'."""
        self.ser.write((line + "\n").encode())
        lines = []
        while True:
            raw = self.ser.readline()
            if not raw:
                raise TimeoutError(f"no reply to {line!r}")
            text = raw.decode(errors="replace").strip()
            if text == "ok":
                return lines
            if text.startswith("err"):
                raise RuntimeError(text)
            lines.append(text)

    def status(self):
        """Parse 'get' into {'fan': {1: {...}}, 'ain': {...}, 'v12': {...},
        'failsafe': 0.0, 'auto': 0.0, ...}."""
        result = {}
        for text in self.command("get"):
            words = text.split()
            if "=" in words[0]:
                # Bare scalar flag line, e.g. "failsafe=0": no name/index
                # prefix, so it is one word, not a separate key=value pair.
                key, _, value = words[0].partition("=")
                result[key] = float(value)
                continue
            name, rest = words[0], words[1:]
            index = None
            if rest and "=" not in rest[0]:
                index, rest = int(rest[0]), rest[1:]
            fields = {}
            for kv in rest:
                key, _, value = kv.partition("=")
                fields[key] = value if key in ("mode", "curve") else float(value)
            if index is None:
                result[name] = fields
            else:
                result.setdefault(name, {})[index] = fields
        return result


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-p", "--port", default=None,
                        help="default: auto-detect the board's own CDC port, "
                             f"else {DEFAULT_PORT}")
    sub = parser.add_subparsers(dest="cmd", required=True)
    sub.add_parser("get")
    sub.add_parser("fwver", help="build identity, e.g. fanny_1.1.0_ef1751d")
    p_set = sub.add_parser("set")
    p_set.add_argument("fan", help="1-4 or all")
    p_set.add_argument("duty", type=int, help="0-100")
    p_mode = sub.add_parser("mode")
    p_mode.add_argument("fan", help="1-4 or all")
    p_mode.add_argument("mode", choices=["pwm", "dc"])
    p_dcfreq = sub.add_parser("dcfreq", help="dc-mode supply chop frequency")
    p_dcfreq.add_argument("fan", help="1-4 or all")
    p_dcfreq.add_argument("hz", type=int, help="5-1000")
    p_auto = sub.add_parser("auto")
    p_auto.add_argument("state", choices=["on", "off"])
    p_watch = sub.add_parser("watch")
    p_watch.add_argument("-i", "--interval", type=float, default=1.0)
    args = parser.parse_args()
    if args.port is None:
        args.port = usb_port.find_board_port(DEFAULT_PORT)

    fc = FanController(args.port)
    try:
        if args.cmd == "get":
            print("\n".join(fc.command("get")))
        elif args.cmd == "fwver":
            print("\n".join(fc.command("fwver")))
        elif args.cmd == "set":
            fc.command(f"set {args.fan} {args.duty}")
        elif args.cmd == "mode":
            fc.command(f"mode {args.fan} {args.mode}")
        elif args.cmd == "dcfreq":
            fc.command(f"dcfreq {args.fan} {args.hz}")
        elif args.cmd == "auto":
            fc.command(f"auto {args.state}")
        elif args.cmd == "watch":
            while True:
                print("\n".join(fc.command("get")), end="\n\n", flush=True)
                time.sleep(args.interval)
    except RuntimeError as e:
        sys.exit(str(e))
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
