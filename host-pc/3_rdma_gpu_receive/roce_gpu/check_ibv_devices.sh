#!/usr/bin/env bash
# List RDMA devices. Exits 2 gracefully when RNIC / tools are missing.
set -euo pipefail

echo "=== ibv_devices / RNIC inventory ==="
echo "time: $(date -Iseconds)"
echo "host: $(hostname)"
echo

if ! command -v ibv_devices >/dev/null 2>&1; then
  echo "STATUS=BLOCKED"
  echo "reason: ibv_devices not installed (need ibverbs-utils / rdma-core)"
  echo "hint: sudo apt-get install -y ibverbs-utils rdma-core"
  echo
  echo "--- lspci Ethernet / InfiniBand (for inventory) ---"
  lspci 2>/dev/null | grep -iE 'Ethernet|InfiniBand|Mellanox|ConnectX|RoCE' || echo "(no matching lspci rows)"
  echo
  echo "--- /sys/class/infiniband ---"
  if [[ -d /sys/class/infiniband ]]; then
    ls -1 /sys/class/infiniband || true
  else
    echo "(absent)"
  fi
  exit 2
fi

echo "--- ibv_devices ---"
if ! ibv_devices; then
  echo "STATUS=BLOCKED"
  echo "reason: ibv_devices failed"
  exit 2
fi

devs="$(ibv_devices 2>/dev/null | awk 'NR>1 && $1!="" {print $1}')"
if [[ -z "${devs}" ]]; then
  echo "STATUS=BLOCKED"
  echo "reason: no RDMA devices listed (ConnectX / RoCE NIC required for Stage 3)"
  exit 2
fi

if command -v ibv_devinfo >/dev/null 2>&1; then
  echo
  echo "--- ibv_devinfo (summary) ---"
  ibv_devinfo 2>&1 | head -80 || true
fi

echo
echo "STATUS=OK"
echo "devices:"
echo "${devs}"
exit 0
