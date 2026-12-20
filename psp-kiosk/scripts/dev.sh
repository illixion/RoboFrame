#!/usr/bin/env bash
# Fast build -> WiFi upload -> relaunch -> wait -> netdbg dump loop.
# Usage: ./scripts/dev.sh [psp-ip] [extra netdbg cmds...]
set -euo pipefail

PSP_IP="${1:-172.20.48.108}"
shift || true
HERE="$(cd "$(dirname "$0")/.." && pwd)"

export PSPDEV="${PSPDEV:-$HOME/pspdev}"
export PATH="$PSPDEV/bin:$PATH"

make -C "$HERE"
python3 "$HERE/scripts/upload.py" "$PSP_IP" "$HERE/EBOOT.PBP" --relaunch

echo "Waiting for $PSP_IP:9999 to come back..."
sleep 6
for i in $(seq 1 20); do
    if python3 "$HERE/scripts/netdbg.py" "$PSP_IP" --no-log "${@:-status}"; then
        exit 0
    fi
    sleep 2
done
echo "Timed out waiting for encrypted netdbg on $PSP_IP:9999" >&2
exit 1
