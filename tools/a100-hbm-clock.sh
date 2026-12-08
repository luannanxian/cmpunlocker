#!/usr/bin/env bash
set -euo pipefail

# Control HBM2e PLL frequency (1512 <-> 1728 MHz) on fuse-converted
# CMP 170HX -> A100 80GB PCIe (10de:20b5) GPUs via a100_hbm_ctl.ko.
#
# Usage:
#   a100-hbm-clock [status|1728|on|1512|off|stock]

ACTION="${1:-status}"
case "$ACTION" in
    status)         MHZ=0 ;;
    1728|on|boost)  MHZ=1728 ;;
    1512|off|stock) MHZ=1512 ;;
    -h|--help)
        echo "Usage: $(basename "$0") [status|1728|on|1512|off|stock]"
        exit 0
        ;;
    *)
        echo "Unsupported action: $ACTION (expected: status, 1728|on, 1512|off|stock)" >&2
        exit 2
        ;;
esac

if [ "$MHZ" -ne 0 ]; then
    # Ensure nvidia driver has initialized GSP (and opened TRAP31_PLM on converted 0x20B5)
    modprobe nvidia 2>/dev/null || true
    nvidia-smi -L >/dev/null 2>&1 || true
fi

if lsmod | grep -q '^a100_hbm_ctl '; then
    rmmod a100_hbm_ctl || true
fi

SINCE="$(date '+%Y-%m-%d %H:%M:%S')"
modprobe a100_hbm_ctl "target_mhz=${MHZ}"
rc=0
rmmod a100_hbm_ctl || true

journalctl -k --since "$SINCE" --no-pager 2>/dev/null | grep "a100_hbm_ctl:" || \
    dmesg | grep "a100_hbm_ctl:" | tail -n 10
exit "$rc"
