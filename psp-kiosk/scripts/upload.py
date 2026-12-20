#!/usr/bin/env python3
"""Upload a file to a running RoboFramePSP kiosk over its netdbg TCP port.

Usage:
    ./scripts/upload.py <psp-ip> EBOOT.PBP [--port 9999] [--relaunch]
"""
import argparse
import os
import socket
import sys


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("host", help="PSP IP address")
    ap.add_argument("file", help="Path to EBOOT.PBP, kdisp.prx, config.txt, or alarms.cfg")
    ap.add_argument("--port", type=int, default=9999)
    ap.add_argument("--relaunch", action="store_true", help="Relaunch EBOOT after upload")
    args = ap.parse_args()

    name = os.path.basename(args.file)
    with open(args.file, "rb") as f:
        data = f.read()

    with socket.create_connection((args.host, args.port), timeout=10) as s:
        s.settimeout(30)
        # Drain banner until live marker.
        buf = b""
        while b"--- live ---\n" not in buf:
            chunk = s.recv(4096)
            if not chunk:
                break
            buf += chunk

        s.sendall(f"put {name} {len(data)}\n".encode())
        resp = b""
        while b"\n" not in resp:
            chunk = s.recv(256)
            if not chunk:
                break
            resp += chunk
        line = resp.decode(errors="replace").strip()
        if line != "READY":
            print(f"Server rejected upload: {line}", file=sys.stderr)
            return 1

        s.sendall(data)
        resp = b""
        while b"\n" not in resp:
            chunk = s.recv(256)
            if not chunk:
                break
            resp += chunk
        print(resp.decode(errors="replace").strip())

        if args.relaunch:
            s.sendall(b"relaunch\n")
            resp = s.recv(256)
            print(resp.decode(errors="replace").strip())
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
