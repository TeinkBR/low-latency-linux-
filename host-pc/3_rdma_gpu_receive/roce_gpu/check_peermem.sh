#!/usr/bin/env bash
# Check nvidia-peermem / GPUDirect peer-mem prerequisites.
# Does not invent pass/fail for Stage 3 without an RNIC.
set -euo pipefail

echo "=== nvidia-peermem check ==="
echo "time: $(date -Iseconds)"
echo

if ! command -v nvidia-smi >/dev/null 2>&1; then
  echo "STATUS=BLOCKED"
  echo "reason: nvidia-smi missing"
  exit 2
fi

echo "--- nvidia-smi -L ---"
nvidia-smi -L 2>&1 || true
echo
nvidia-smi --query-gpu=name,driver_version,pci.bus_id --format=csv 2>&1 || true
echo

if lsmod | grep -qE 'nvidia_peermem|nv_peer_mem'; then
  echo "STATUS=LOADED"
  lsmod | grep -E 'nvidia_peermem|nv_peer_mem' || true
  exit 0
fi

if modinfo nvidia_peermem >/dev/null 2>&1 || modinfo nvidia-peermem >/dev/null 2>&1; then
  echo "STATUS=AVAILABLE_NOT_LOADED"
  echo "module file present; not loaded in kernel"
  echo "hint: sudo modprobe nvidia-peermem"
  echo "ref: ActiveSDK/docs/GPUDIRECT_COMPAT.md"
  exit 1
fi

echo "STATUS=MISSING"
echo "reason: nvidia-peermem module not found"
echo "hint: sudo apt install nvidia-peermem && sudo modprobe nvidia-peermem"
echo "ref: ActiveSDK/docs/GPUDIRECT_COMPAT.md"
exit 2
