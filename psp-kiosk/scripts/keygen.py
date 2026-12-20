#!/usr/bin/env python3
"""Generate a 256-bit netdbg_key and save it to ~/.config/roboframe/netdbg.key.

Usage:
    ./scripts/keygen.py [--force]
"""
import argparse
import os
import secrets
import sys

from netdbg_crypto import DEFAULT_KEY_PATH


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--force", action="store_true", help="Overwrite existing key file")
    args = ap.parse_args()

    if os.path.exists(DEFAULT_KEY_PATH) and not args.force:
        print(f"Key already exists at {DEFAULT_KEY_PATH} (use --force to replace)", file=sys.stderr)
        return 1

    os.makedirs(os.path.dirname(DEFAULT_KEY_PATH), mode=0o700, exist_ok=True)
    key_hex = secrets.token_hex(32)
    fd = os.open(DEFAULT_KEY_PATH, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w") as f:
        f.write(key_hex + "\n")
    print(f"Generated 256-bit netdbg key at {DEFAULT_KEY_PATH} (0600)")
    print("Add this line to config.txt on the PSP:")
    print(f"  netdbg_key=<value from {DEFAULT_KEY_PATH}>")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
