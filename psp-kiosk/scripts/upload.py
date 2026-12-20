#!/usr/bin/env python3
"""Upload a file to a running RoboFramePSP kiosk over its netdbg port (RFS1 encrypted).

Usage:
    ./scripts/upload.py <psp-ip> EBOOT.PBP [--port 9999] [--relaunch]
"""
import argparse
import os
import socket
import sys

from netdbg_crypto import NetDbgClient, load_psk


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("host", help="PSP IP address")
    ap.add_argument("file", help="Path to EBOOT.PBP, kdisp.prx, config.txt, or alarms.cfg")
    ap.add_argument("--port", type=int, default=9999)
    ap.add_argument("--key", help="64-hex netdbg_key (overrides NETDBG_KEY / ~/.config/roboframe/netdbg.key)")
    ap.add_argument("--insecure", action="store_true", help="Allow plaintext connection (opt-in)")
    ap.add_argument("--relaunch", action="store_true", help="Relaunch EBOOT after upload")
    args = ap.parse_args()

    name = os.path.basename(args.file)
    with open(args.file, "rb") as f:
        data = f.read()

    psk = None if args.insecure else load_psk(args.key)
    raw = socket.create_connection((args.host, args.port), timeout=10)
    raw.settimeout(30)
    with NetDbgClient(raw, psk=psk, insecure=args.insecure) as s:
        s.settimeout(30)
        # Drain banner until live marker.
        buf = b""
        while b"--- live ---\n" not in buf:
            chunk = s.recv(4096)
            if not chunk:
                break
            buf += chunk

        s.send_all(f"put {name} {len(data)}\n".encode())
        buf = b""
        while True:
            chunk = s.recv(256)
            if not chunk:
                print("Connection closed before READY", file=sys.stderr)
                return 1
            buf += chunk
            lines = buf.decode(errors="replace").splitlines()
            if "READY" in lines:
                break
            err = next((l for l in lines if l.startswith("ERR ")), None)
            if err:
                print(f"Server rejected upload: {err}", file=sys.stderr)
                return 1

        s.send_all(data)
        buf = b""
        while True:
            chunk = s.recv(256)
            if not chunk:
                break
            buf += chunk
            lines = buf.decode(errors="replace").splitlines()
            done = next((l for l in lines if l.startswith("OK uploaded") or l.startswith("ERR ")), None)
            if done:
                print(done)
                break

        if args.relaunch:
            s.send_all(b"relaunch\n")
            resp = s.recv(256)
            print(resp.decode(errors="replace").strip())
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
