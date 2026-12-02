#!/usr/bin/env bash
# RoCEv2-lite silicon ROI latency bench — ELF reload path (no bit reprogram by default).
# Measures host-detected fire→land latency via rxe_fpga_recv MR buffer poll.
#
# Usage:
#   bash tools/bench/roce_gpu/run_rocev2_roi_latency_silicon.sh
#   REPROGRAM=1 POWER_CYCLE_CONFIRMED=1 bash ...   # full program+ELF (needs power-cycle)
#
set -uo pipefail

REPO=/media/teink/7B60CECA750C6248/MartriQ-FPGA
export PATH=/home/teink/2026.1/Vivado/bin:$PATH
export XILINXD_LICENSE_FILE="${XILINXD_LICENSE_FILE:-$HOME/enterprise_only.lic:/home/teink/2026.1/data/ip/core_licenses/Xilinx.lic}"

BIT=$REPO/AXKU15_RTL/build/axku15_rocev2_lite.bit
ELF=$REPO/AXKU15_RTL/firmware/build/axku15_rocev2_lite.elf
RECV=/tmp/rxe_fpga_recv
UART=${UART:-/dev/ttyUSB0}
FPGA_IP=192.168.10.50
HOST_IP=192.168.10.1
DATE_TAG=$(date +%Y%m%d_%H%M)
OUT=${OUT:-$REPO/docs/axku15/ethernet/bench_results/rocev2lite_roi_${DATE_TAG}/silicon_latency}
REPROGRAM=${REPROGRAM:-0}

mkdir -p "$OUT"
log() { echo "[$(date +%H:%M:%S)] $*" | tee -a "$OUT/run.log"; }

cleanup() {
  kill "${UART_PID:-}" 2>/dev/null || true
  kill "${RXE_PID:-}" 2>/dev/null || true
  kill "${TCPDUMP_PID:-}" 2>/dev/null || true
}
trap cleanup EXIT

log "=== RoCEv2-lite silicon latency bench ==="
log "OUT=$OUT REPROGRAM=$REPROGRAM"

test -x "$RECV" || { log "FATAL: missing $RECV"; exit 2; }
test -f "$ELF" || { log "FATAL: missing $ELF"; exit 2; }

log "=== ping pre-gate ==="
ping -c 10 -i 0.3 -W 2 "$FPGA_IP" 2>&1 | tee "$OUT/ping_pre.log"
ethtool enp10s0 2>&1 | grep -E 'Link detected|Speed' | tee "$OUT/ethtool_pre.log" || true

pkill -f 'rxe_fpga_recv' 2>/dev/null || true
pkill -f 'cat.*ttyUSB' 2>/dev/null || true
sleep 1

log "=== start UART capture ==="
stty -F "$UART" 115200 raw -echo 2>/dev/null || log "WARN: stty $UART failed"
: > "$OUT/uart_pc.log"
cat "$UART" >> "$OUT/uart_pc.log" 2>&1 &
UART_PID=$!

log "=== start rxe_fpga_recv (before FPGA trigger) ==="
stdbuf -oL "$RECV" --listen -d rxe0 -b 0.0.0.0 -p 9401 -s 2097152 \
  --poll-iters 1 --poll-len 64 --poll-timeout 90 \
  > "$OUT/rxe_recv.log" 2>&1 &
RXE_PID=$!
for _w in $(seq 1 15); do
  sleep 1
  grep -q 'listening for FPGA sideband' "$OUT/rxe_recv.log" 2>/dev/null && break
done
if ! grep -q 'listening for FPGA sideband' "$OUT/rxe_recv.log" 2>/dev/null; then
  log "FATAL: receiver not listening — see $OUT/rxe_recv.log"
  head -30 "$OUT/rxe_recv.log" | tee -a "$OUT/run.log"
  exit 4
fi
head -22 "$OUT/rxe_recv.log" | tee -a "$OUT/run.log"

sudo timeout 120 tcpdump -i enp10s0 -nn -s 256 -w "$OUT/roce_udp4791.pcap" \
  "udp port 4791 and host $FPGA_IP" 2>"$OUT/tcpdump.log" &
TCPDUMP_PID=$!

if [[ "$REPROGRAM" == "1" ]]; then
  log "=== program bitstream (REPROGRAM=1) ==="
  export AXKU15_BIT=$BIT
  vivado -mode batch -source "$REPO/AXKU15_RTL/scripts/jtag_program_bit.tcl" \
    2>&1 | tee "$OUT/program_bit.log" | tail -15
fi

log "=== load ELF via xsdb ==="
xsdb "$REPO/AXKU15_RTL/scripts/load_mb_elf.tcl" "$ELF" \
  2>&1 | tee "$OUT/load_elf.log" | tail -20

log "=== ping gate post-load (10/10 @ <5ms) ==="
PING_OK=0
for attempt in $(seq 1 12); do
  sleep 4
  ping -c 10 -i 0.3 -W 2 "$FPGA_IP" 2>&1 | tee "$OUT/ping_retry.log" | tail -6
  TX=$(grep 'packets transmitted' "$OUT/ping_retry.log" | awk '{print $1}')
  RX=$(grep 'packets transmitted' "$OUT/ping_retry.log" | awk '{print $4}')
  AVG=$(grep '^rtt ' "$OUT/ping_retry.log" 2>/dev/null | awk -F/ '{print $5}' || true)
  if [[ "${TX:-0}" == "10" && "${RX:-0}" == "10" ]]; then
    AVG_MS=${AVG:-9999}
    if awk -v a="$AVG_MS" 'BEGIN{exit !(a<5)}'; then
      PING_OK=1
      log "ping gate PASS attempt $attempt avg=${AVG_MS}ms"
      break
    fi
    log "ping 10/10 but avg=${AVG_MS}ms — retry"
  else
    log "ping ${RX:-0}/${TX:-10} attempt $attempt"
  fi
done

log "=== wait for receiver (90s) ==="
for i in $(seq 1 90); do
  if grep -qE 'RESULT *= *(PASS|FAIL)|WRITE #1 DETECTED|FATAL:' "$OUT/rxe_recv.log" 2>/dev/null; then
    log "receiver done after ${i}s"
    break
  fi
  sleep 1
done

kill "$TCPDUMP_PID" 2>/dev/null || true
wait "$TCPDUMP_PID" 2>/dev/null || true
if [[ -f "$OUT/roce_udp4791.pcap" ]]; then
  ls -la "$OUT/roce_udp4791.pcap" | tee -a "$OUT/run.log"
  sudo tcpdump -nn -r "$OUT/roce_udp4791.pcap" -c 10 2>/dev/null | tee "$OUT/tcpdump_read.log" || true
fi

grep -E 'ROCE:|TIMEOUT|DONE|STATUS|sideband|fire|WRITE|link' "$OUT/uart_pc.log" 2>/dev/null \
  | tail -40 | tee "$OUT/uart_roce.log" || true

echo "--- rxe_recv.log ---" | tee -a "$OUT/run.log"
cat "$OUT/rxe_recv.log" | tee -a "$OUT/run.log"

# Extract latency from receiver log
LAT_US=$(grep -oP 'latency=\K[0-9.]+' "$OUT/rxe_recv.log" 2>/dev/null | head -1 || true)
RESULT=$(grep -oP 'RESULT\s*=\s*\K\w+' "$OUT/rxe_recv.log" 2>/dev/null | tail -1 || echo FAIL)

{
  echo "timestamp,$(date -Iseconds)"
  echo "ping_ok,$PING_OK"
  echo "data_plane_result,$RESULT"
  echo "latency_us_64B_payload,$LAT_US"
  echo "method,rxe_fpga_recv MR buffer poll (fire→land upper bound)"
  echo "firmware_payload_bytes,64"
  echo "note,FPGA auto-fires one 64B WRITE after TCP sideband; ROCE_MAX_PAYLOAD=256"
} > "$OUT/silicon_summary.csv"

if [[ "$PING_OK" != "1" ]]; then
  log "FAIL: ping gate"
  exit 1
fi
if [[ "$RESULT" != "PASS" ]]; then
  log "FAIL: data plane $RESULT"
  exit 2
fi
log "PASS: silicon latency ${LAT_US} us (64B payload)"
exit 0
