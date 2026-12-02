#!/usr/bin/env bash
# On-silicon Test JC with TRUE FCJ ELF (jumbo 8900B + MB 200MHz BSP + printf gate).
# Round-2 CORRECTION run: previous JC test used FBJ ELF fallback (100MHz BSP on
# 200MHz clock) because the FCJ ELF build failed with a Vitis workspace lock.
# The FCJ ELF was later built successfully on local ext4 (/home/teink/jc_elf_build)
# and copied to the JC worktree. This script re-tests the JC bitstream with the
# TRUE FCJ ELF so observed_oneway reflects the real 200MHz BSP + 8900B jumbo.
#
# Iron Rule: reprogram-recovery (JTAG reprogram + ELF reload), NO power-cycle.
set -uo pipefail
TS=$(date -u +%Y%m%dT%H%M%SZ)
REPO="/media/teink/7B60CECA750C6248/MartriQ-FPGA"
WT_JC="/media/teink/7B60CECA750C6248/MartriQ-FPGA.worktrees/axku15-opt-JC"
JC_BIT="$WT_JC/AXKU15_RTL/build/axku15_roce_opt_JC.bit"
JC_LTX="$WT_JC/AXKU15_RTL/build/axku15_eth_top.ltx"
# TRUE FCJ ELF: 200MHz BSP (XPAR_MICROBLAZE_FREQ=200000000) + 8900B jumbo + printf gate
JC_ELF="$WT_JC/AXKU15_RTL/firmware/build/axku15_rocev2_lite_opt_FCJ.elf"
LOGDIR="$REPO/docs/axku15/ethernet/phase1_bench/logs"
CSV="$REPO/docs/axku15/ethernet/phase1_bench/results/onsilicon_JC_combined_fcj.csv"
PROG=/tmp/jtag_prog_JCfcj.tcl
mkdir -p "$LOGDIR" "$LOGDIR/captures_testJCfcj_${TS}"

echo "=== Test JC+FCJ (jumbo+200MHz TRUE FCJ ELF) $TS ==="
echo "JC_BIT=$JC_BIT ($(sha256sum "$JC_BIT" 2>/dev/null | cut -c1-16)...)"
echo "JC_ELF=$JC_ELF (TRUE FCJ 200MHz BSP; $(sha256sum "$JC_ELF" 2>/dev/null | cut -c1-16)...)"
echo "CSV=$CSV"

# 0. Start UART capture in background
sudo stty -F /dev/ttyUSB0 115200 cs8 -cstopb -parenb -ixon -ixoff raw 2>&1
sudo cat /dev/ttyUSB0 > "$LOGDIR/uart_testJCfcj_${TS}.log" 2>&1 &
UART_PID=$!
sleep 1
echo "UART capture started (pid $UART_PID) -> $LOGDIR/uart_testJCfcj_${TS}.log"

# 1. Program the JC bitstream
cat > "$PROG" <<EOF
open_hw_manager
connect_hw_server -url localhost:3121 -quiet
open_hw_target -quiet
set dev [lindex [get_hw_devices -filter {PART == xcku15p}] 0]
current_hw_device \$dev
set_property PROGRAM.FILE [file normalize "$JC_BIT"] \$dev
catch { set_property PROBES.FILE [file normalize "$JC_LTX"] \$dev }
program_hw_devices \$dev
puts "INFO: programmed \$dev with JC bit"
close_hw_target
disconnect_hw_server
exit
EOF

echo "--- program JC bitstream ---"
source /home/teink/2026.1/Vivado/settings64.sh 2>/dev/null
timeout 120 vivado -mode batch -nojournal -nolog -source "$PROG" 2>&1 | tee "$LOGDIR/testJCfcj_program_${TS}.log" | grep -iE "programmed|End of startup|error|FAIL|INFO:" | head -10
PROG_RC=${PIPESTATUS[0]}

if [ "$PROG_RC" -ne 0 ]; then
  echo "ERROR: JC bitstream program failed (rc=$PROG_RC)"
  sudo kill $UART_PID 2>/dev/null
  exit 1
fi

# 2. Load the TRUE FCJ ELF via xsdb
echo "--- load TRUE FCJ ELF (200MHz BSP + 8900B jumbo) ---"
timeout 90 xsdb "$REPO/AXKU15_RTL/scripts/load_mb_elf.tcl" "$JC_ELF" 2>&1 | tee "$LOGDIR/testJCfcj_elfload_${TS}.log" | grep -iE "INFO:|ERROR:|WARN:|MicroBlaze|dow|con" | head -12
ELF_RC=${PIPESTATUS[0]}

if [ "$ELF_RC" -ne 0 ]; then
  echo "ERROR: FCJ ELF load failed (rc=$ELF_RC)"
  sudo kill $UART_PID 2>/dev/null
  exit 1
fi

# 3. Settle + ping gate (longer settle: 200MHz BSP + jumbo + TEMAC jumbo enable)
echo "--- settle 30s for lwIP/PHY (200 MHz MB BSP + jumbo) ---"
sleep 30
echo "--- UART snapshot (first 50 lines) ---"
sudo head -50 "$LOGDIR/uart_testJCfcj_${TS}.log" 2>/dev/null || true

echo "--- ping gate ---"
ping -c 20 -i 0.2 -W 2 192.168.10.50 2>&1 | tee "$LOGDIR/testJCfcj_ping_${TS}.log" | tail -4
LOSS=$(ping -c 20 -i 0.2 -W 2 192.168.10.50 2>&1 | grep -oE "[0-9]+% packet loss" | grep -oE "^[0-9]+")
echo "PING_LOSS=${LOSS:-100}"

if [ "${LOSS:-100}" -ne 0 ]; then
  echo "WARN: ping loss ${LOSS:-100}% — retry ARP (extra 15s settle)"
  sleep 15
  ping -c 10 -i 0.2 -W 2 192.168.10.50 2>&1 | tee -a "$LOGDIR/testJCfcj_ping_${TS}.log" | tail -4
  LOSS=$(ping -c 10 -i 0.2 -W 2 192.168.10.50 2>&1 | grep -oE "[0-9]+% packet loss" | grep -oE "^[0-9]+")
  echo "PING_LOSS_RETRY=${LOSS:-100}"
fi

if [ "${LOSS:-100}" -ne 0 ]; then
  echo "ERROR: ping gate FAILED (loss ${LOSS:-100}%) — Iron Rule: reprogram-recovery, not power-cycle"
  echo "Attempting reprogram-recovery: reload FCJ ELF (no bitstream rebuild)"
  timeout 90 xsdb "$REPO/AXKU15_RTL/scripts/load_mb_elf.tcl" "$JC_ELF" 2>&1 | tee -a "$LOGDIR/testJCfcj_elfload_${TS}.log" | grep -iE "INFO:|ERROR:" | head -8
  sleep 20
  ping -c 10 -i 0.2 -W 2 192.168.10.50 2>&1 | tee -a "$LOGDIR/testJCfcj_ping_${TS}.log" | tail -4
  LOSS=$(ping -c 10 -i 0.2 -W 2 192.168.10.50 2>&1 | grep -oE "[0-9]+% packet loss" | grep -oE "^[0-9]+")
  echo "PING_LOSS_AFTER_RECOVERY=${LOSS:-100}"
  if [ "${LOSS:-100}" -ne 0 ]; then
    echo "BLOCKER: ping gate still failing after ELF reload — document and stop (Iron Rule: no power-cycle)"
    sudo kill $UART_PID 2>/dev/null
    echo "BLOCKER_PING_LOSS=${LOSS:-100}" > "$LOGDIR/testJCfcj_blocker_${TS}.flag"
    exit 2
  fi
fi

# 4. Apply host tune (default mode = apply; no --apply flag)
echo "--- apply host tune (default apply mode) ---"
sudo bash "$REPO/docs/axku15/ethernet/phase1_bench/build/host_latency_tune.sh" 2>&1 | tee "$LOGDIR/testJCfcj_hosttune_${TS}.log" | grep -iE "ok\]|skip\]|fail\]|busy_poll|governor|IRQ" | head -15

# 5. 13-ROI sweep with chunk-size 8900 (jumbo)
echo "--- 13-ROI sweep (chunk-size 8900 jumbo, MB 200MHz TRUE FCJ BSP) ---"
cd "$REPO"
timeout 900 python3 docs/axku15/ethernet/phase1_bench/build/measure_doorbell_wire_latency.py \
  --csv-out "$CSV" --outdir "$LOGDIR/captures_testJCfcj_${TS}" \
  --burst-cap 32 --mr-len 8388608 --cpu-pin 30 --chunk-size 8900 2>&1 | tee "$LOGDIR/testJCfcj_sweep_${TS}.log" | grep -iE "ROI|frames|FAIL|CSV|link down|sideband|RTR|ok\]" | head -40
SWEEP_RC=${PIPESTATUS[0]}

# 6. Stop UART capture
sudo kill $UART_PID 2>/dev/null
sleep 1

echo "=== Test JC+FCJ DONE $TS (sweep rc=$SWEEP_RC) ==="
echo "CSV=$CSV"
cat "$CSV" 2>/dev/null

# 7. Check frames_captured for multi-chunk ROIs
echo "--- frames_captured audit ---"
awk -F, 'NR>1 && $3>1 {print "ROI="$1" chunks="$3" frames="$4}' "$CSV" 2>/dev/null
