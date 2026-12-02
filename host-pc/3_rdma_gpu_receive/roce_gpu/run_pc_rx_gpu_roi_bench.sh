#!/usr/bin/env bash
# PC RX → GPU ROI latency bench (host-local path, ORCA C15550 MONO16 ROIs).
#
# Measures: T0 = rxe recv CQ (data in pinned host MR) → T1 = GPU VRAM after cudaMemcpy H2D.
# NOT GPUDirect RDMA. Frame source: host rxe loopback (FPGA RoCE data plane not required).
#
# Usage:
#   bash tools/bench/roce_gpu/run_pc_rx_gpu_roi_bench.sh
#   ITERS=30 bash tools/bench/roce_gpu/run_pc_rx_gpu_roi_bench.sh
#
set -uo pipefail

# ibv_reg_mr + cudaHostAlloc need locked pages for large ROI MRs (up to ~19 MB).
ulimit -l unlimited 2>/dev/null || ulimit -l 33554432 2>/dev/null || true

REPO=/media/teink/7B60CECA750C6248/MartriQ-FPGA
DATE_TAG=$(date +%Y%m%d)
OUT=${OUT:-$REPO/docs/axku15/ethernet/bench_results/pc_rx_gpu_roi_${DATE_TAG}}
ITERS=${ITERS:-20}
BENCH=/tmp/pc_rx_gpu_bench
BIND=127.0.0.1
PORT=9402

mkdir -p "$OUT"
log() { echo "[$(date +%H:%M:%S)] $*" | tee -a "$OUT/run.log"; }

cleanup() {
  kill "${SRV_PID:-}" 2>/dev/null || true
}
trap cleanup EXIT

log "=== PC RX → GPU ROI bench (host-local) ==="
log "OUT=$OUT ITERS=$ITERS"

# Build
make -C "$REPO/tools/bench/roce_gpu" install-pc 2>&1 | tee "$OUT/build.log"
test -x "$BENCH" || { log "FATAL: build failed"; exit 2; }

# Preflight
{
  echo "timestamp,$(date -Iseconds)"
  echo "kernel,$(uname -r)"
  nvidia-smi --query-gpu=name,driver_version,memory.total --format=csv,noheader 2>&1 || true
  ip -br addr show enp10s0 2>&1 || true
  rdma link show rxe0 2>&1 || true
  bash "$REPO/tools/bench/roce_gpu/check_peermem.sh" 2>&1 || true
  ping -c 3 -W 2 192.168.10.50 2>&1 || true
} | tee "$OUT/preflight.log"

log "=== start server ==="
stdbuf -oL "$BENCH" --listen --roi-bench -d rxe0 -b "$BIND" -p "$PORT" -n "$ITERS" \
  > "$OUT/bench_raw.log" 2>"$OUT/bench_stderr.log" &
SRV_PID=$!
for _w in $(seq 1 30); do
  sleep 1
  if grep -q 'sideband' "$OUT/bench_stderr.log" 2>/dev/null; then break; fi
  if grep -q 'FATAL' "$OUT/bench_stderr.log" 2>/dev/null; then
    log "FATAL: server failed — see $OUT/bench_stderr.log"
    cat "$OUT/bench_stderr.log" | tee -a "$OUT/run.log"
    exit 3
  fi
done
sleep 1

log "=== start client ==="
"$BENCH" --connect --roi-bench -d rxe0 -a "$BIND" -p "$PORT" -n "$ITERS" \
  2>&1 | tee "$OUT/client.log"

wait "$SRV_PID" 2>/dev/null || true
SRV_PID=""

cat "$OUT/bench_raw.log" | tee "$OUT/bench_stdout.log"

# Parse CSV summary
awk '/^--- CSV: roi_label/,/^--- CSV: iter/ {
  if ($0 ~ /^---/) next
  if ($0 ~ /^$/) next
  print
}' "$OUT/bench_raw.log" | head -1 > "$OUT/roi_summary_header.csv" 2>/dev/null || true
awk '/^--- CSV: roi_label/,/^--- CSV: iter/ {
  if ($0 ~ /^---/) next
  if ($0 ~ /^$/) next
  print
}' "$OUT/bench_raw.log" | tail -n +2 > "$OUT/roi_latency_data.csv"

{
  echo "metric,value"
  grep '^gpudirect_rdma,' "$OUT/bench_raw.log" | head -1 || echo "gpudirect_rdma,no"
  grep '^frame_source,' "$OUT/bench_raw.log" | head -1 || echo "frame_source,host_rxe_loopback"
  grep '^path_label,' "$OUT/bench_raw.log" | head -1 || true
  echo "iterations_per_roi,$ITERS"
  echo "bench_tool,pc_rx_gpu_bench"
} > "$OUT/summary.csv"

log "=== generate plot ==="
python3 "$REPO/tools/bench/plot_pc_rx_gpu_latency_roi.py" --data "$OUT/roi_latency_data.csv" \
  --out "$REPO/docs/axku15/ethernet/bench_results/pc_rx_gpu_latency_roi_comparison.png" \
  2>&1 | tee "$OUT/plot.log"

log "=== done ==="
log "CSV: $OUT/roi_latency_data.csv"
log "Plot: $REPO/docs/axku15/ethernet/bench_results/pc_rx_gpu_latency_roi_comparison.png"
