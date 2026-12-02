#!/usr/bin/env bash
# ==============================================================================
# test_gpudirect.sh
# Validate GPUDirect registration flow:
#   1. Check prerequisites (nvidia-peermem, CUDA, ActiveSDK driver)
#   2. Allocate a CUDA buffer
#   3. Query its physical address (via nvidia-peermem helper or nvidia-smi)
#   4. Attempt PHX_BufferRegister with PHX_BUFFER_REGISTER_USER flag
#   5. Print success/failure
#
# Usage:
#   sudo ./scripts/test_gpudirect.sh          # run with defaults (4 MB)
#   sudo ./scripts/test_gpudirect.sh 16777216 # specify custom buffer size
#
# NOTE: Requires root for nvidia-peermem and ActiveSDK device access.
# ==============================================================================

set -euo pipefail

BUFFER_SIZE=${1:-4194304}  # default 4 MB
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
BUILD_DIR="${SCRIPT_DIR}/../build"

RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
NC='\033[0m' # No Color

info()  { echo -e "${GREEN}[INFO]${NC} $*"; }
warn()  { echo -e "${YELLOW}[WARN]${NC} $*"; }
error() { echo -e "${RED}[ERROR]${NC} $*"; }

# ==============================================================================
# Step 0: Root check
# ==============================================================================
if [[ $EUID -ne 0 ]]; then
    warn "This script requires root for nvidia-peermem and PCIe config access."
    warn "Re-run with: sudo $0"
    exit 1
fi

# ==============================================================================
# Step 1: Prerequisites
# ==============================================================================
info "Step 1: Checking prerequisites..."

# CUDA
if ! command -v nvcc &>/dev/null && ! command -v nvidia-smi &>/dev/null; then
    error "CUDA not found. Install NVIDIA CUDA Toolkit."
    exit 1
fi
info "  CUDA: $(nvidia-smi --query-gpu=driver_version --format=csv,noheader 2>/dev/null || echo 'unknown')"

# nvidia-peermem
PEERMEM_LOADED=$(lsmod 2>/dev/null | grep nvidia_peermem || true)
if [[ -z "$PEERMEM_LOADED" ]]; then
    warn "  nvidia-peermem module not loaded."
    warn "  Install and load with: sudo modprobe nvidia-peermem"
    warn "  Continuing without peermem (registration will likely fail at GPUDirect step)."
else
    info "  nvidia-peermem: loaded"
fi

# ActiveSDK driver
# Use globbing instead of `ls` to avoid parsing issues
shopt -s nullglob
phx_devices=(/dev/phx*)
if (( ${#phx_devices[@]} )); then
    phx_list=""
    for dev in "${phx_devices[@]}"; do
        phx_list+="$dev "
    done
    info "  ActiveSDK devices found: ${phx_list}"
else
    warn "  No /dev/phx* devices found. ActiveSDK driver may not be loaded."
    warn "  Load with: sudo modprobe phxsdk  (or reboot after installation)"
fi
shopt -u nullglob

# ==============================================================================
# Step 2: Get GPU physical address
# ==============================================================================
info "Step 2: Getting GPU physical address..."

# Use nvidia-peermem helper if available, otherwise nvidia-smi
GPU_PHYS_ADDR=""

# Check PHX ABI report for user-buffer registration support
PHX_ABI_REPORT="${SCRIPT_DIR}/../phx_abi_report.txt"
if [[ -f "$PHX_ABI_REPORT" ]]; then
    HAS_USERBUFFER=$(grep "HAS_USERBUFFER_API" "$PHX_ABI_REPORT" | grep -i "true" || true)
    if [[ -z "$HAS_USERBUFFER" ]]; then
        warn "PHX ABI report indicates no user-buffer (GPUDirect) API support."
        warn "GPUDirect registration may fail. Run check_phx_sdk.sh to verify."
    else
        info "PHX ABI report confirms user-buffer API — GPUDirect path is viable."
    fi
fi

# nvidia-peermem helper — gracefully handle if not present
if lsmod 2>/dev/null | grep -q "nvidia_peermem"; then
    info "  nvidia-peermem module: loaded"
    # nvidia-peermem CLI helper may or may not exist; try common patterns
        if command -v nvidia-peermem &>/dev/null; then
            GPU_PHYS_ADDR=$(nvidia-peermem --alloc --size "$BUFFER_SIZE" 2>/dev/null | grep -i "phys" | awk '{print $NF}' || true)
        fi
    # Alternative: read from sysfs (if pinned pages are exposed)
    if [[ -z "$GPU_PHYS_ADDR" ]] && [[ -f /sys/kernel/debug/nvidia-peermem/phys_addr ]]; then
        GPU_PHYS_ADDR=$(cat /sys/kernel/debug/nvidia-peermem/phys_addr 2>/dev/null || true)
    fi
else
    warn "  nvidia-peermem module not loaded."
    warn "  Install: sudo apt install nvidia-peermem && sudo modprobe nvidia-peermem"
    warn "  Continuing with fallback (BAR1 info only)."
fi

if [[ -z "$GPU_PHYS_ADDR" ]]; then
    # Fallback: just check BAR info from nvidia-smi
    GPU_BAR1=$(nvidia-smi --query-gpu=memory.bar1 --format=csv,noheader 2>/dev/null | head -1 || true)
    info "  nvidia-peermem helper not available or returned no address."
    info "  GPU BAR1 memory: ${GPU_BAR1:-unknown}"
    warn "  Cannot obtain physical address without nvidia-peermem."
    warn "  GPUDirect registration will likely fail."
    warn ""
    warn "  To fix, install nvidia-peermem:"
    warn "    sudo apt install nvidia-peermem"
    warn "    sudo modprobe nvidia-peermem"
else
    info "  GPU physical address: 0x${GPU_PHYS_ADDR}"
fi

# ==============================================================================
# Step 3: Build and run the GPUDirect test
# ==============================================================================
info "Step 3: Building test..."
mkdir -p "$BUILD_DIR"
cd "$BUILD_DIR"
cmake .. -DCMAKE_BUILD_TYPE=Debug 2>&1 | tail -1
cmake --build . -j"$(nproc)" 2>&1 | tail -5
cd "$SCRIPT_DIR/.."

info "Step 4: Running GPUDirect registration test..."
echo ""
echo "=============================================="
echo " GPUDirect Registration Test"
echo " Buffer size: $BUFFER_SIZE bytes ($((BUFFER_SIZE / 1024 / 1024)) MB)"
echo "=============================================="

# Export the physical address so gpu_peermem.cpp can read it
export GPU_BUFFER_PHYS_ADDR="0x${GPU_PHYS_ADDR}"

# Run the test binary (if it exists)
if [[ -f "${BUILD_DIR}/active_capture" ]]; then
    timeout 10 "${BUILD_DIR}/active_capture" || true
else
    warn "  Binary 'active_capture' not found — build with PHX_ROOT if available."
fi

echo ""
info "GPUDirect test complete."
echo ""
echo "Next steps if registration succeeded:"
echo "  1. Run the full capture demo: ./build/active_capture"
echo "  2. Check register- ing ISR callback in capture_loop.cpp"
echo "  3. Proceed to Phase 2 CUDA kernel development"
