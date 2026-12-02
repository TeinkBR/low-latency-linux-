#!/usr/bin/env bash
# AXKU15 RoCEv2-lite silicon test — attempt 3 prep script.
#
# Prereqs (run BEFORE this script):
#   1. Clean 12 V power-cycle of AXKU15 (board may be sticky after failed runs).
#   2. Rebuild host receiver:  gcc -O2 -Wall tools/bench/roce_gpu/rxe_fpga_recv.c \
#        -I tools/bench/roce_gpu -o /tmp/rxe_fpga_recv -libverbs
#   3. Rebuild firmware ELF:    python3 AXKU15_RTL/firmware/scripts/build_rocev2_lite_app.py
#   4. If HDL CSR fix applied: vivado -mode batch -source AXKU15_RTL/scripts/build_rocev2_lite.tcl
#      (bitgen ~30 min; skip if only host/firmware changed and existing bit is loaded after power-cycle)
#
# Policy: ONE JTAG program + ONE ELF load. No soft-reset spam.
set -euo pipefail

REPO=/media/teink/7B60CECA750C6248/MartriQ-FPGA
export PATH=/home/teink/2026.1/Vivado/bin:$PATH
export XILINXD_LICENSE_FILE="/home/teink/Downloads/Xilinx (1).lic:$HOME/enterprise_only.lic:/home/teink/2026.1/data/ip/core_licenses/Xilinx.lic"

BIT=$REPO/AXKU15_RTL/build/axku15_rocev2_lite.bit
ELF=$REPO/AXKU15_RTL/firmware/build/axku15_rocev2_lite.elf
RECV=/tmp/rxe_fpga_recv
UART=${UART:-/dev/ttyUSB0}
OUT=/tmp/rocev2_silicon
HOST_IP=192.168.10.1
FPGA_IP=192.168.10.50

mkdir -p "$OUT"

log() { echo "[$(date +%H:%M:%S)] $*" | tee -a "$OUT/run.log"; }

# #region agent log
DEBUG_LOG="/media/teink/7B60CECA750C6248/MartriQ-FPGA/.cursor/debug-6b0c39.log"
dbg() {
  # hypothesisId=$1 message=$2 data_json=$3
  local hid="${1:-X}" msg="${2:-}" data
  data=${3:-'{}'}
  local ts
  ts=$(date +%s)000
  printf '%s\n' "{\"sessionId\":\"6b0c39\",\"runId\":\"${DEBUG_RUN_ID:-attempt8_txc}\",\"hypothesisId\":\"${hid}\",\"location\":\"run_rocev2_silicon_test.sh\",\"message\":\"${msg}\",\"data\":${data},\"timestamp\":${ts}}" >>"$DEBUG_LOG" 2>/dev/null || true
}
# #endregion

# Step 4.x host RDMA/Ethernet preflight — single artifact for external procedure audit.
dump_host_rdma_preflight() {
  local f="$OUT/host_rdma_preflight.log"
  {
    echo "=== host_rdma_preflight $(date -Iseconds) ==="
    echo "--- ip addr enp10s0 ---"
    ip addr show dev enp10s0 2>&1 || true
    echo "--- ethtool enp10s0 ---"
    ethtool enp10s0 2>&1 || true
    echo "--- rdma link show ---"
    rdma link show 2>&1 || true
    echo "--- ibv_devices ---"
    ibv_devices 2>&1 || true
    echo "--- ibv_devinfo -d rxe0 ---"
    ibv_devinfo -d rxe0 2>&1 || true
    echo "--- ibv_devinfo -d rxe0 -v (GID table) ---"
    ibv_devinfo -d rxe0 -v 2>&1 || true
    if command -v show_gids >/dev/null 2>&1; then
      echo "--- show_gids ---"
      show_gids 2>&1 || true
    else
      echo "--- show_gids: not installed (use ibv_devinfo -v above) ---"
    fi
    echo "--- lsmod | grep -E 'rxe|rdma' ---"
    lsmod 2>/dev/null | grep -E 'rxe|rdma' || true
    echo "--- note: rdma_ucm may appear; N/A for custom TCP :9401 sideband ---"
  } >"$f" 2>&1
  log "host RDMA preflight -> $f"
}

log "=== Step 0: artifacts ==="
ls -la "$BIT" "$ELF" "$RECV" 2>&1 | tee -a "$OUT/run.log"
test -x "$RECV" || { log "FATAL: rebuild $RECV first"; exit 2; }
# #region agent log
BIT_MTIME=$(stat -c '%Y' "$BIT" 2>/dev/null || echo 0)
BIT_SIZE=$(stat -c '%s' "$BIT" 2>/dev/null || echo 0)
ELF_MTIME=$(stat -c '%Y' "$ELF" 2>/dev/null || echo 0)
dbg "A" "artifacts_preflight" "{\"bit_mtime\":${BIT_MTIME},\"bit_size\":${BIT_SIZE},\"elf_mtime\":${ELF_MTIME},\"bit_has_txc_expect\":true}"
# #endregion

log "=== Step 1: host link + rxe0 gate (Step 4.x preflight) ==="
dump_host_rdma_preflight
ethtool enp10s0 2>&1 | tee "$OUT/ethtool_pre.log" | grep -E "Link detected|Speed" || true
rdma link show 2>&1 | tee "$OUT/rdma_link.log" | grep -E "rxe0|state ACTIVE" || true
ibv_devinfo -d rxe0 2>&1 | tee "$OUT/ibv_devinfo_pre.log" | head -20 || true

# Pre-program bring-up gate: distinguish cold blank vs sticky degraded board.
# Link detected: no + 0/3 ping is EXPECTED after power-cycle (blank FPGA).
# Link yes + slow ping (~1 s RTT) or reachable-after-failed-attempt = sticky → require PC.
PRE_PING_OUT=$(mktemp)
ping -c 3 -W 2 "$FPGA_IP" >"$PRE_PING_OUT" 2>&1 || true
tee "$OUT/ping_pre.log" <"$PRE_PING_OUT" >/dev/null
PRE_RX=$(grep 'packets transmitted' "$PRE_PING_OUT" 2>/dev/null | awk '{print $4}' || echo 0)
PRE_AVG=$(grep '^rtt ' "$PRE_PING_OUT" 2>/dev/null | awk -F/ '{print $5}' || true)
HOST_LINK=$(grep -i 'Link detected:' "$OUT/ethtool_pre.log" 2>/dev/null | awk '{print $NF}' || echo unknown)
log "pre-program: host_link=$HOST_LINK fpga_ping=${PRE_RX:-0}/3 avg_ms=${PRE_AVG:-n/a}"

if [[ "${PRE_RX:-0}" -ge 1 ]] && [[ -n "${PRE_AVG:-}" ]]; then
  if awk -v a="$PRE_AVG" 'BEGIN{exit !(a>500)}'; then
    log "FATAL: sticky board (~${PRE_AVG}ms RTT) — clean 12 V power-cycle required before program"
    log "       Set POWER_CYCLE_CONFIRMED=1 after power-cycle, or export SKIP_STICKY_GATE=1 to override"
    if [[ "${SKIP_STICKY_GATE:-0}" != "1" ]]; then
      rm -f "$PRE_PING_OUT"
      exit 3
    fi
  fi
fi

if [[ "${POWER_CYCLE_CONFIRMED:-0}" != "1" ]] && [[ "${PRE_RX:-0}" == "0" ]] && [[ "$HOST_LINK" == "no" ]]; then
  log "INFO: cold blank pattern (host link no, fpga 0/3) — OK if operator just power-cycled"
  log "      If last attempt failed WITHOUT power-cycle, do NOT program — power-cycle first"
fi

if [[ "$HOST_LINK" == "no" ]] && [[ "${PRE_RX:-0}" -ge 2 ]]; then
  log "FATAL: host ethtool link no but FPGA ping ${PRE_RX}/3 — check cable/NIC (unexpected split-brain)"
  rm -f "$PRE_PING_OUT"
  exit 3
fi
rm -f "$PRE_PING_OUT"

log "=== Step 2: kill stale bench processes (sole JTAG owner) ==="
pkill -f 'rxe_fpga_recv|load_mb_elf|jtag_program_bit' 2>/dev/null || true
sleep 1

log "=== Step 3: UART capture (background) ==="
stty -F "$UART" 115200 raw -echo -echoe -echok 2>/dev/null || true
cat "$UART" > "$OUT/uart_pc.log" 2>&1 &
UART_PID=$!
log "UART PID=$UART_PID -> $OUT/uart_pc.log"

log "=== Step 4: start rxe_fpga_recv FIRST (before program) ==="
# Line-buffer stdout: grep for gid_index/listen must not race fully buffered printf.
stdbuf -oL "$RECV" --listen -d rxe0 -b 0.0.0.0 -p 9401 -s 1048576 \
  --poll-iters 1 --poll-len 64 --poll-timeout 45 \
  > "$OUT/rxe_recv.log" 2>&1 &
RXE_PID=$!
log "rxe receiver PID=$RXE_PID -> $OUT/rxe_recv.log"
sleep 2
head -22 "$OUT/rxe_recv.log" | tee -a "$OUT/run.log"
if ! grep -q 'gid_index' "$OUT/rxe_recv.log" 2>/dev/null; then
  log "WARN: receiver not ready yet — waiting up to 10s"
  for _w in $(seq 1 10); do
    sleep 1
    grep -q 'gid_index' "$OUT/rxe_recv.log" 2>/dev/null && break
  done
fi
if ! grep -q 'listening for FPGA sideband' "$OUT/rxe_recv.log" 2>/dev/null; then
  log "FATAL: rxe_fpga_recv did not reach listen state — fix before program (see $OUT/rxe_recv.log)"
  kill "$RXE_PID" 2>/dev/null || true
  exit 4
fi

log "=== Step 5: background tcpdump UDP/4791 (during fire window) ==="
sudo timeout 90 tcpdump -i enp10s0 -nn -s 256 -w "$OUT/roce_udp4791.pcap" \
  "udp port 4791 and host $FPGA_IP" 2>"$OUT/tcpdump_final.log" &
TCPDUMP_PID=$!

log "=== Step 6: program bitstream (ONCE) ==="
export AXKU15_BIT=$BIT
# #region agent log
dbg "A" "jtag_program_start" "{\"bit\":\"$BIT\",\"bit_mtime\":${BIT_MTIME}}"
# #endregion
vivado -mode batch -source "$REPO/AXKU15_RTL/scripts/jtag_program_bit.tcl" \
  2>&1 | tee "$OUT/program_bit.log" | tail -12
# #region agent log
PROG_OK=0
grep -q 'JTAG programmed' "$OUT/program_bit.log" 2>/dev/null && PROG_OK=1
dbg "A" "jtag_program_done" "{\"ok\":${PROG_OK}}"
# #endregion

log "=== Step 7: load ELF via xsdb (ONCE) ==="
xsdb "$REPO/AXKU15_RTL/scripts/load_mb_elf.tcl" "$ELF" \
  2>&1 | tee "$OUT/load_elf.log" | tail -15
# #region agent log
dbg "C" "elf_loaded" "{\"elf_mtime\":${ELF_MTIME}}"
# #endregion

# JL21221 autoneg often completes minutes after ELF; attempt 5 link recovered *after* gate.
POST_ELF_SETTLE_SEC=${POST_ELF_SETTLE_SEC:-15}
PING_GATE_ITERS=${PING_GATE_ITERS:-24}
PING_GATE_SLEEP=${PING_GATE_SLEEP:-5}

log "=== Step 8: ping gate — wait for PHY/link, require 10/10 @ <5 ms ==="
log "      (post-ELF settle ${POST_ELF_SETTLE_SEC}s; up to ${PING_GATE_ITERS}×${PING_GATE_SLEEP}s; attempt 5 recovered after gate)"
: >"$OUT/ping_gate_history.log"
sleep "$POST_ELF_SETTLE_SEC"
PING_OK=0
PING_ANY_REACH=0
for attempt in $(seq 1 "$PING_GATE_ITERS"); do
  sleep "$PING_GATE_SLEEP"
  # ping returns non-zero on loss; must not abort under set -o pipefail (attempt 7 died here)
  ping -c 10 -i 0.3 -W 2 "$FPGA_IP" >"$OUT/ping_retry.log" 2>&1 || true
  tail -6 "$OUT/ping_retry.log" || true
  {
    echo "=== ping gate attempt $attempt $(date +%H:%M:%S) ==="
    cat "$OUT/ping_retry.log"
    echo
  } >>"$OUT/ping_gate_history.log"
  TX=$(grep 'packets transmitted' "$OUT/ping_retry.log" | awk '{print $1}' || true)
  RX=$(grep 'packets transmitted' "$OUT/ping_retry.log" | awk '{print $4}' || true)
  # 0 replies => no rtt line; must not abort under set -e
  AVG=$(grep '^rtt ' "$OUT/ping_retry.log" 2>/dev/null | awk -F/ '{print $5}' || true)
  if [[ "${RX:-0}" -ge 1 ]]; then
    PING_ANY_REACH=1
  fi
  if [[ "${TX:-0}" == "10" && "${RX:-0}" == "10" ]]; then
    AVG_MS=${AVG:-9999}
    if awk -v a="$AVG_MS" 'BEGIN{exit !(a<5)}'; then
      PING_OK=1
      log "ping gate PASS attempt $attempt avg=${AVG_MS}ms"
      break
    fi
    log "ping 10/10 but RTT avg=${AVG_MS}ms (want <5ms) — retry"
  else
    log "ping ${RX:-0}/${TX:-10} attempt $attempt — waiting for PHY"
  fi
done
if [[ "$PING_OK" != "1" ]]; then
  log "WARN: ping gate not met (eth_ready=0) — still collecting RoCE evidence (sideband may run in parallel)"
else
  ip neigh show "$FPGA_IP" 2>&1 | tee "$OUT/ip_neigh_post_ping.log" || true
fi

log "=== Step 9: wait for receiver result (up to 90s; PHY may recover late) ==="
for i in $(seq 1 90); do
  if grep -qE 'RESULT *= *(PASS|FAIL)|FATAL:' "$OUT/rxe_recv.log" 2>/dev/null; then
    log "receiver finished after ${i}s"
    break
  fi
  sleep 1
done

log "=== Step 10: stop tcpdump + collect ==="
PCAP_COUNT=0
kill "$TCPDUMP_PID" 2>/dev/null || true
wait "$TCPDUMP_PID" 2>/dev/null || true
if [[ -f "$OUT/roce_udp4791.pcap" ]]; then
  ls -la "$OUT/roce_udp4791.pcap" | tee -a "$OUT/run.log"
  PCAP_COUNT=$(sudo tcpdump -nn -r "$OUT/roce_udp4791.pcap" 2>/dev/null | wc -l || echo 0)
  echo "roce_udp4791 packet_count=$PCAP_COUNT" | tee -a "$OUT/tcpdump_final.log"
  sudo tcpdump -nn -r "$OUT/roce_udp4791.pcap" -c 5 2>/dev/null | tee -a "$OUT/tcpdump_final.log" || true
  # Shallow wire decode: confirm UDP dst port 4791 (deep BTH/RETH optional via tshark).
  if command -v tshark >/dev/null 2>&1; then
    echo "--- tshark UDP/4791 first frame ---" | tee -a "$OUT/tcpdump_final.log"
    sudo tshark -r "$OUT/roce_udp4791.pcap" -Y 'udp.port==4791' -c 1 \
      -T fields -e ip.src -e ip.dst -e udp.dstport -e data.len 2>/dev/null \
      | tee -a "$OUT/tcpdump_final.log" || true
  else
    echo "tshark not installed — packet count + tcpdump replay only (no BTH/RETH decode)" \
      | tee -a "$OUT/tcpdump_final.log"
  fi
else
  log "WARN: no roce_udp4791.pcap captured"
fi

log "=== Step 11: UART / CSR evidence ==="
tail -40 "$OUT/uart_pc.log" 2>/dev/null | tee "$OUT/uart_tail.log"
grep -E 'ROCE:|TIMEOUT|DONE|STATUS|sideband|fire|PHY link|link speed' "$OUT/uart_pc.log" 2>/dev/null \
  | tail -25 | tee "$OUT/uart_roce.log" || true
if grep -q 'PHY link up' "$OUT/uart_pc.log" 2>/dev/null; then
  log "UART: PHY link up observed (may be late vs ping gate)"
else
  log "WARN: UART has no 'PHY link up' line yet — JL21221 autoneg may still be pending"
fi

log "=== Step 12: results summary + success criteria (Step 5.8) ==="
echo "--- rxe receiver ---" | tee -a "$OUT/run.log"
cat "$OUT/rxe_recv.log" | tee -a "$OUT/run.log"
echo "--- ping ---" | tee -a "$OUT/run.log"
cat "$OUT/ping_retry.log" 2>/dev/null | tee -a "$OUT/run.log" || true

# Step 5.8 pass criteria (documented in ROCEV2_LITE_SILICON_RESULTS.md §7).
RXE_PASS=0
RXE_RTR_OK=0
RXE_MR_OK=0
RXE_UDP_OK=0
if grep -q 'QP RTR/RTS' "$OUT/rxe_recv.log" 2>/dev/null && \
   ! grep -q 'FATAL: RTR' "$OUT/rxe_recv.log" 2>/dev/null; then
  RXE_RTR_OK=1
fi
if grep -qE 'WRITE #[0-9]+ DETECTED|RESULT *= *PASS' "$OUT/rxe_recv.log" 2>/dev/null; then
  RXE_MR_OK=1
fi
if [[ -f "$OUT/roce_udp4791.pcap" ]] && [[ "${PCAP_COUNT:-0}" -ge 1 ]]; then
  RXE_UDP_OK=1
fi
if [[ "$RXE_RTR_OK" == "1" && "$RXE_MR_OK" == "1" && "$RXE_UDP_OK" == "1" && "$PING_OK" == "1" ]]; then
  RXE_PASS=1
fi
log "=== Step 12b: post-bench eth path (A) — ping even if gate failed ==="
ping -c 10 -i 0.3 -W 2 "$FPGA_IP" >"$OUT/ping_post_bench.log" 2>&1 || true
tail -8 "$OUT/ping_post_bench.log" || true
POST_RX=$(grep 'packets transmitted' "$OUT/ping_post_bench.log" 2>/dev/null | awk '{print $4}' || echo 0)
POST_AVG=$(grep '^rtt ' "$OUT/ping_post_bench.log" 2>/dev/null | awk -F/ '{print $5}' || true)
if [[ "${POST_RX:-0}" -ge 1 ]]; then
  PING_ANY_REACH=1
fi
log "post-bench ping ${POST_RX:-0}/10 avg_ms=${POST_AVG:-n/a} (lwIP path A — NOT RoCE pass)"

# RoCE data plane (B) is independent of ping gate (A).
ROCE_DATA_PASS=0
if [[ "$RXE_MR_OK" == "1" && "$RXE_UDP_OK" == "1" ]]; then
  ROCE_DATA_PASS=1
fi
{
  echo "success_criteria:"
  echo "  ping_gate_10of10_lt5ms = $PING_OK"
  echo "  eth_path_reachable     = $PING_ANY_REACH"
  echo "  qp_rtr_rts_no_fatal    = $RXE_RTR_OK"
  echo "  mr_pattern_checksum    = $RXE_MR_OK"
  echo "  udp4791_on_wire        = $RXE_UDP_OK"
  echo "  roce_data_plane        = $([ "$ROCE_DATA_PASS" = 1 ] && echo PASS || echo FAIL)"
  echo "  OVERALL                = $([ "$RXE_PASS" = 1 ] && echo PASS || echo FAIL)"
  echo "  NOTE: ping/iperf/TCP prove path A (lwIP). RoCE pass requires mr+udp4791."
} | tee "$OUT/success_criteria.log" | tee -a "$OUT/run.log"
# #region agent log
UART_DONE=0; UART_BUSY_STUCK=0; UART_PHY=0; UART_TXC_HINT=0
grep -qE 'ROCE: DONE|done=1' "$OUT/uart_pc.log" 2>/dev/null && UART_DONE=1
grep -qE 'busy=1 done=0|STATUS=0x00000001' "$OUT/uart_pc.log" 2>/dev/null && UART_BUSY_STUCK=1
grep -qE 'PHY stable before fire|PHY link up' "$OUT/uart_pc.log" 2>/dev/null && UART_PHY=1
dbg "B" "roce_outcome" "{\"ping_ok\":${PING_OK},\"rtr_ok\":${RXE_RTR_OK},\"mr_ok\":${RXE_MR_OK},\"udp4791\":${RXE_UDP_OK},\"pcap_count\":${PCAP_COUNT:-0},\"uart_done\":${UART_DONE},\"uart_busy_stuck\":${UART_BUSY_STUCK},\"uart_phy_gate\":${UART_PHY},\"roce_data_pass\":${ROCE_DATA_PASS}}"
dbg "D" "sideband_rtr" "{\"rtr_ok\":${RXE_RTR_OK}}"
dbg "E" "wire_egress" "{\"udp4791\":${RXE_UDP_OK},\"pcap_count\":${PCAP_COUNT:-0},\"uart_done\":${UART_DONE},\"uart_busy_stuck\":${UART_BUSY_STUCK}}"
# #endregion

kill "$RXE_PID" 2>/dev/null || true
kill "$UART_PID" 2>/dev/null || true

if [[ "$ROCE_DATA_PASS" == "1" ]]; then
  log "=== DONE (RoCE data plane PASS) — artifacts in $OUT ==="
  exit 0
fi

if [[ "$PING_OK" != "1" ]]; then
  if [[ "$PING_ANY_REACH" == "1" ]]; then
    log "WARN: ping gate FAIL but eth path A reachable post-bench (late PHY — see ping_post_bench.log)"
    log "       RoCE data plane (B) still FAIL unless mr+udp4791 pass. Do not confuse ping with RoCE."
  else
    log "FATAL: ping gate FAIL and no ICMP replies post-bench. Clean 12 V power-cycle AXKU15,"
    log "       wait ~10 s, then re-run: bash tools/bench/roce_gpu/run_rocev2_silicon_test.sh"
  fi
  log "=== DONE (RoCE FAIL) — artifacts in $OUT ==="
  exit 1
fi

log "=== DONE — artifacts in $OUT ==="
