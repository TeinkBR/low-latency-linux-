#!/usr/bin/env bash
# On-silicon Test J (jumbo 8900B chunks, TEMAC R1+R6) — round-2.
# Iron Rule: reprogram-recovery (JTAG reprogram + ELF reload), NO power-cycle.
set -uo pipefail
TS=$(date -u +%Y%m%dT%H%M%SZ)
REPO="/media/teink/7B60CECA750C6248/MartriQ-FPGA"
WT="/media/teink/7B60CECA750C6248/MartriQ-FPGA.worktrees/axku15-opt-J"
J_BIT="$WT/AXKU15_RTL/build/axku15_roce_opt_J.bit"
J_LTX="$WT/AXKU15_RTL/build/axku15_eth_top.ltx"
J_ELF="$WT/AXKU15_RTL/firmware/build/axku15_rocev2_lite_opt_FBJ.elf"
LOGDIR="$REPO/docs/axku15/ethernet/phase1_bench/logs"
CSV="$REPO/docs/axku15/ethernet/phase1_bench/results/onsilicon_J_jumbo.csv"
PROG=/tmp/jtag_prog_J.tcl
mkdir -p "$LOGDIR" "$LOGDIR/captures_testJ_${TS}"

echo "=== Test J (jumbo 8900B) $TS ==="
echo "J_BIT=$J_BIT ($(sha256sum "$J_BIT" | cut -c1-16)...)"
echo "J_ELF=$J_ELF ($(sha256sum "$J_ELF" | cut -c1-16)...)"
echo "CSV=$CSV"

# 0. Start UART capture in background
sudo stty -F /dev/ttyUSB0 115200 cs8 -cstopb -parenb -ixon -ixoff raw 2>&1
sudo cat /dev/ttyUSB0 > "$LOGDIR/uart_testJ_${TS}.log" 2>&1 &
UART_PID=$!
sleep 1
echo "UART capture started (pid $UART_PID) -> $LOGDIR/uart_testJ_${TS}.log"

# 1. Program the J bitstream
cat > "$PROG" <<EOF
open_hw_manager
connect_hw_server -url localhost:3121 -quiet
open_hw_target -quiet
set dev [lindex [get_hw_devices -filter {PART == xcku15p}] 0]
current_hw_device \$dev
set_property PROGRAM.FILE [file normalize "$J_BIT"] \$dev
catch { set_property PROBES.FILE [file normalize "$J_LTX"] \$dev }
program_hw_devices \$dev
puts "INFO: programmed \$dev with J bit"
close_hw_target
disconnect_hw_server
exit
EOF

echo "--- program J bitstream ---"
source /home/teink/2026.1/Vivado/settings64.sh 2>/dev/null
timeout 120 vivado -mode batch -nojournal -nolog -source "$PROG" 2>&1 | tee "$LOGDIR/testJ_program_${TS}.log" | grep -iE "programmed|End of startup|error|FAIL|INFO:" | head -10
PROG_RC=${PIPESTATUS[0]}

if [ "$PROG_RC" -ne 0 ]; then
  echo "ERROR: J bitstream program failed (rc=$PROG_RC)"
  sudo kill $UART_PID 2>/dev/null
  exit 1
fi

# 2. Load the FBJ ELF via xsdb
echo "--- load FBJ ELF ---"
timeout 90 xsdb "$REPO/AXKU15_RTL/scripts/load_mb_elf.tcl" "$J_ELF" 2>&1 | tee "$LOGDIR/testJ_elfload_${TS}.log" | grep -iE "INFO:|ERROR:|WARN:|MicroBlaze|dow|con" | head -12
ELF_RC=${PIPESTATUS[0]}

if [ "$ELF_RC" -ne 0 ]; then
  echo "ERROR: FBJ ELF load failed (rc=$ELF_RC)"
  sudo kill $UART_PID 2>/dev/null
  exit 1
fi

# 3. Settle + ping gate
echo "--- settle 25s for lwIP/PHY + TEMAC jumbo enable ---"
sleep 25
echo "--- UART snapshot (first 40 lines) ---"
sudo head -40 "$LOGDIR/uart_testJ_${TS}.log" 2>/dev/null || true

echo "--- ping gate ---"
ping -c 20 -i 0.2 -W 2 192.168.10.50 2>&1 | tee "$LOGDIR/testJ_ping_${TS}.log" | tail -4
LOSS=$(ping -c 20 -i 0.2 -W 2 192.168.10.50 2>&1 | grep -oE "[0-9]+% packet loss" | grep -oE "^[0-9]+")
echo "PING_LOSS=${LOSS:-100}"

if [ "${LOSS:-100}" -ne 0 ]; then
  echo "WARN: ping loss ${LOSS:-100}% — retry ARP (extra 10s settle)"
  sleep 10
  ping -c 10 -i 0.2 -W 2 192.168.10.50 2>&1 | tee -a "$LOGDIR/testJ_ping_${TS}.log" | tail -4
  LOSS=$(ping -c 10 -i 0.2 -W 2 192.168.10.50 2>&1 | grep -oE "[0-9]+% packet loss" | grep -oE "^[0-9]+")
  echo "PING_LOSS_RETRY=${LOSS:-100}"
fi

# 4. 13-ROI sweep with chunk-size 8900 (jumbo)
echo "--- 13-ROI sweep (chunk-size 8900 jumbo) ---"
cd "$REPO"
timeout 900 python3 docs/axku15/ethernet/phase1_bench/build/measure_doorbell_wire_latency.py \
  --csv-out "$CSV" --outdir "$LOGDIR/captures_testJ_${TS}" \
  --burst-cap 32 --mr-len 8388608 --cpu-pin 30 --chunk-size 8900 2>&1 | tee "$LOGDIR/testJ_sweep_${TS}.log" | grep -iE "ROI|frames|FAIL|CSV|link down|sideband|RTR|ok\]" | head -40
SWEEP_RC=${PIPESTATUS[0]}

# 5. Stop UART capture
sudo kill $UART_PID 2>/dev/null
sleep 1

echo "=== Test J DONE $TS (sweep rc=$SWEEP_RC) ==="
echo "CSV=$CSV"
cat "$CSV" 2>/dev/null

# 6. Check frames_captured for multi-chunk ROIs
echo "--- frames_captured audit ---"
awk -F, 'NR>1 && $3>1 {print "ROI="$1" chunks="$3" frames="$4}' "$CSV" 2>/dev/null
