#!/usr/bin/env bash
set -euo pipefail

STAMP="/run/cmp170hx-gen4-boot.done"
LOG_TAG="cmp170hx-gen4-boot"
log() { logger -t "$LOG_TAG" "$*"; echo "[$(date +%T)] $*"; }

if [ -f "$STAMP" ]; then
    log "Already ran this boot ($STAMP exists); skipping."
    exit 0
fi

# Ensure nvidia modules are loaded and GPUs have completed initial cold-boot GSP-RM init
modprobe nvidia || true
modprobe nvidia_uvm || true
modprobe nvidia_modeset || true
modprobe nvidia_drm || true

# Trigger initial GPU open/init via nvidia-smi
OUT="$(nvidia-smi --query-gpu=index,pci.bus_id,pcie.link.gen.current,pcie.link.gen.max,pcie.link.width.current --format=csv,noheader 2>/dev/null || true)"
if [ -z "$OUT" ]; then
    log "nvidia-smi returned no GPUs; aborting safely."
    exit 1
fi
log "Initial GPU state:"
echo "$OUT" | while read -r line; do log "  $line"; done

# Collect only eligible non-Gen4 CMP 170HX (0x20c2) GPUs on Gen4-capable slots.
# Never touch any GPU that is already at Gen4 (cur>=4 or max>=4) or non-20c2 cards.
TARGETS=()
while IFS=, read -r idx bdf cur max wid; do
    bdf="${bdf// /}"
    cur="${cur// /}"
    max="${max// /}"
    # Convert 00000000:C4:00.0 -> 0000:c4:00.0
    sysbdf="$(printf "%s" "${bdf#0000}" | tr "[:upper:]" "[:lower:]")"

    if [ "${cur:-0}" -ge 4 ] || [ "${max:-0}" -ge 4 ]; then
        log "Skip $sysbdf (idx=$idx): already at Gen4 (cur=$cur, max=$max)."
        continue
    fi

    dev_path="/sys/bus/pci/devices/$sysbdf"
    if [ ! -d "$dev_path" ]; then
        log "Skip $sysbdf (idx=$idx): sysfs path not found."
        continue
    fi

    dev_id="$(cat "$dev_path/device" 2>/dev/null || true)"
    if [ "$dev_id" != "0x20c2" ]; then
        log "Skip $sysbdf (idx=$idx): PCI device $dev_id is not CMP 170HX (0x20c2)."
        continue
    fi

    parent="$(basename "$(dirname "$(readlink -f "$dev_path")")")"
    mls="$(cat "/sys/bus/pci/devices/$parent/max_link_speed" 2>/dev/null || echo "")"
    lc2="$(setpci -s "$parent" CAP_EXP+0x30.w 2>/dev/null || echo "0")"
    target_gen=$(( 0x${lc2:-0} & 0xf ))
    if [[ "$mls" != 16* && "$mls" != 32* && "$mls" != 64* ]] || [ "$target_gen" -lt 4 ]; then
        log "Skip $sysbdf (idx=$idx): upstream $parent not Gen4-enabled (max=\"$mls\", target_gen=$target_gen)."
        continue
    fi

    TARGETS+=("$sysbdf")
done <<< "$OUT"

if [ "${#TARGETS[@]}" -eq 0 ]; then
    log "No eligible non-Gen4 CMP 170HX GPUs to promote; nothing to do."
    touch "$STAMP"
    exit 0
fi

log "Promoting ${#TARGETS[@]} non-Gen4 GPU(s) individually via sysfs unbind/bind: ${TARGETS[*]}"
touch "$STAMP"

STOPPED_UNITS=()
cleanup() {
    udevadm control --start-exec-queue 2>/dev/null || true
    for u in "${STOPPED_UNITS[@]}"; do
        systemctl start "$u" 2>/dev/null || true
    done
}
trap cleanup EXIT

for u in 170hx-hotspot-expiry.timer 170hx-hotspot-expiry.service coolercontrold.service; do
    if systemctl is-active --quiet "$u" 2>/dev/null; then
        systemctl stop "$u" 2>/dev/null || true
        STOPPED_UNITS+=("$u")
    fi
done
udevadm control --stop-exec-queue 2>/dev/null || true

for bdf in "${TARGETS[@]}"; do
    if [ ! -e "/sys/bus/pci/drivers/nvidia/$bdf" ]; then
        log "Warning: $bdf is not bound to nvidia driver; skipping."
        continue
    fi
    log "Rebinding $bdf for native GSP-RM Gen4 x16..."
    echo "$bdf" > /sys/bus/pci/drivers/nvidia/unbind
    sleep 1
    echo "$bdf" > /sys/bus/pci/drivers/nvidia/bind
    sleep 1
done

sleep 1
OUT2="$(nvidia-smi --query-gpu=index,pci.bus_id,pcie.link.gen.current,pcie.link.gen.max,pcie.link.width.current --format=csv,noheader 2>/dev/null || true)"
log "Post-promotion GPU state:"
echo "$OUT2" | while read -r line; do log "  $line"; done

cleanup
trap - EXIT
