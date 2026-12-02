#!/usr/bin/env bash
# Placeholder script: in a real system, use nvidia-peermem or vendor tools
# to pin GPU pages and query their physical addresses. This script expects
# the physical address to be supplied manually or by a helper tool.

if [ -z "$1" ]; then
  echo "Usage: $0 <phys_addr_hex>"
  exit 1
fi

# Export so sample programs can pick it up
export GPU_BUFFER_PHYS_ADDR=$1
echo "Exported GPU_BUFFER_PHYS_ADDR=$GPU_BUFFER_PHYS_ADDR"
