#!/usr/bin/env bash
set -euo pipefail

STAMP="/run/cmp170hx-gen4-boot.done"
LOG_TAG="cmp170hx-gen4-boot"
log() { logger -t "$LOG_TAG" "$*"; echo "[$(date +%T)] $*"; }

if [ -f "$STAMP" ]; then
    log "Already ran this boot ($STAMP exists); skipping."
    exit 0
fi

# Ensure nvidia module is loaded and GPUs have completed initial cold-boot GSP-RM init
modprobe nvidia || true
# Trigger initial GPU open/init via nvidia-smi
OUT="$(nvidia-smi --query-gpu=index,pci.bus_id,pcie.link.gen.current,pcie.link.gen.max,pcie.link.width.current --format=csv,noheader 2>/dev/null || true)"
if [ -z "$OUT" ]; then
    log "nvidia-smi returned no GPUs; aborting safely."
    exit 1
fi
log "Initial GPU state:"
echo "$OUT" | while read -r line; do log "  $line"; done

# Check if ALL GPUs are already at Gen4 (never unload if ANY GPU is already at Gen4!)
HAS_GEN4=0
HAS_LT_GEN4=0
while IFS=, read -r idx bdf cur max wid; do
    cur="${cur// /}"
    max="${max// /}"
    if [ "${cur:-0}" -ge 4 ] || [ "${max:-0}" -ge 4 ]; then
        HAS_GEN4=1
    else
        HAS_LT_GEN4=1
    fi
done <<< "$OUT"

if [ "$HAS_LT_GEN4" -eq 0 ]; then
    log "All GPUs already at Gen4; nothing to do."
    touch "$STAMP"
    exit 0
fi

if [ "$HAS_GEN4" -eq 1 ]; then
    log "Some GPUs already at Gen4 (refusing to unload at Gen4 per safety rule); leaving as-is."
    touch "$STAMP"
    exit 0
fi

# All GPUs are at Gen3 (or lower) from cold boot -> safe single reload to clear PL bit20 and get native GSP-RM Gen4
log "Cold-boot Gen3 detected on all GPUs; performing one-shot safe reload for native GSP-RM Gen4 x16..."
touch "$STAMP"

# Only stop monitoring units if they are already active (avoid cancelling pending boot jobs)
STOPPED_UNITS=()
for u in 170hx-hotspot-expiry.timer 170hx-hotspot-expiry.service coolercontrold.service; do
    if systemctl is-active --quiet "$u" 2>/dev/null; then
        systemctl stop "$u" 2>/dev/null || true
        STOPPED_UNITS+=("$u")
    fi
done
udevadm control --stop-exec-queue 2>/dev/null || true
trap "udevadm control --start-exec-queue 2>/dev/null || true" EXIT

sleep 1
for m in nvidia_drm nvidia_modeset nvidia_uvm nvidia_peermem nvidia; do
    if lsmod | grep -q "^${m} "; then
        modprobe -r "$m" || true
    fi
done
sleep 1

modprobe nvidia
modprobe nvidia_uvm || true
modprobe nvidia_modeset || true
modprobe nvidia_drm || true

OUT2="$(nvidia-smi --query-gpu=index,pci.bus_id,pcie.link.gen.current,pcie.link.gen.max,pcie.link.width.current --format=csv,noheader 2>/dev/null || true)"
log "Post-reload GPU state:"
echo "$OUT2" | while read -r line; do log "  $line"; done

udevadm control --start-exec-queue 2>/dev/null || true
for u in "${STOPPED_UNITS[@]}"; do
    systemctl start "$u" 2>/dev/null || true
done
trap - EXIT
