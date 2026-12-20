#!/usr/bin/env python3
"""Query a running RoboFramePSP kiosk over netdbg TCP port.

Usage:
    ./scripts/netdbg.py <psp-ip> [cmd ...]
    ./scripts/netdbg.py 172.20.48.108 status cam mem
"""
import argparse
import socket
import sys
import time


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("host", help="PSP IP address")
    ap.add_argument("cmds", nargs="*", help="Commands to run after printing recent log")
    ap.add_argument("--port", type=int, default=9999)
    ap.add_argument("--no-log", action="store_true", help="Skip printing recent log banner")
    args = ap.parse_args()

    with socket.create_connection((args.host, args.port), timeout=5) as s:
        s.settimeout(2)
        buf = b""
        try:
            while b"--- live ---\n" not in buf:
                chunk = s.recv(4096)
                if not chunk:
                    break
                buf += chunk
        except socket.timeout:
            pass
        if not args.no_log:
            sys.stdout.write(buf.decode(errors="replace"))

        for cmd in args.cmds:
            s.sendall((cmd + "\n").encode())
            time.sleep(0.25)
            out = b""
            try:
                while True:
                    s.settimeout(0.35)
                    chunk = s.recv(4096)
                    if not chunk:
                        break
                    out += chunk
            except socket.timeout:
                pass
            print(f">>> {cmd}")
            sys.stdout.write(out.decode(errors="replace"))
        try:
            s.sendall(b"quit\n")
        except OSError:
            pass
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
