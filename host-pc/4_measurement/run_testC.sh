#!/usr/bin/env bash
# On-silicon Test C (MicroBlaze 200 MHz, R5) — round-2.
# Iron Rule: reprogram-recovery (JTAG reprogram + ELF reload), NO power-cycle.
# NOTE: FC ELF rebuilt with ROCE_MAX_PAYLOAD=1440U (was 1500U) to avoid TEMAC
#       truncation (C has no jumbo; 1500+42+4+4=1550 > 1518 legal max).
set -uo pipefail
TS=$(date -u +%Y%m%dT%H%M%SZ)
REPO="/media/teink/7B60CECA750C6248/MartriQ-FPGA"
WT="/media/teink/7B60CECA750C6248/MartriQ-FPGA.worktrees/axku15-opt-C"
C_BIT="$WT/AXKU15_RTL/build/axku15_roce_opt_C.bit"
C_LTX="$WT/AXKU15_RTL/build/axku15_eth_top.ltx"
C_ELF="$WT/AXKU15_RTL/firmware/build/axku15_rocev2_lite_opt_FC.elf"
LOGDIR="$REPO/docs/axku15/ethernet/phase1_bench/logs"
CSV="$REPO/docs/axku15/ethernet/phase1_bench/results/onsilicon_C_mb200mhz.csv"
PROG=/tmp/jtag_prog_C.tcl
mkdir -p "$LOGDIR" "$LOGDIR/captures_testC_${TS}"

echo "=== Test C (MB 200MHz) $TS ==="
echo "C_BIT=$C_BIT ($(sha256sum "$C_BIT" | cut -c1-16)...)"
echo "C_ELF=$C_ELF ($(sha256sum "$C_ELF" | cut -c1-16)...)"
echo "CSV=$CSV"

# 0. Start UART capture in background
sudo stty -F /dev/ttyUSB0 115200 cs8 -cstopb -parenb -ixon -ixoff raw 2>&1
sudo cat /dev/ttyUSB0 > "$LOGDIR/uart_testC_${TS}.log" 2>&1 &
UART_PID=$!
sleep 1
echo "UART capture started (pid $UART_PID) -> $LOGDIR/uart_testC_${TS}.log"

# 1. Program the C bitstream
cat > "$PROG" <<EOF
open_hw_manager
connect_hw_server -url localhost:3121 -quiet
open_hw_target -quiet
set dev [lindex [get_hw_devices -filter {PART == xcku15p}] 0]
current_hw_device \$dev
set_property PROGRAM.FILE [file normalize "$C_BIT"] \$dev
catch { set_property PROBES.FILE [file normalize "$C_LTX"] \$dev }
program_hw_devices \$dev
puts "INFO: programmed \$dev with C bit"
close_hw_target
disconnect_hw_server
exit
EOF

echo "--- program C bitstream ---"
source /home/teink/2026.1/Vivado/settings64.sh 2>/dev/null
timeout 120 vivado -mode batch -nojournal -nolog -source "$PROG" 2>&1 | tee "$LOGDIR/testC_program_${TS}.log" | grep -iE "programmed|End of startup|error|FAIL|INFO:" | head -10
PROG_RC=${PIPESTATUS[0]}

if [ "$PROG_RC" -ne 0 ]; then
  echo "ERROR: C bitstream program failed (rc=$PROG_RC)"
  sudo kill $UART_PID 2>/dev/null
  exit 1
fi

# 2. Load the FC ELF via xsdb
echo "--- load FC ELF (ROCE_MAX_PAYLOAD=1440 rebuilt) ---"
timeout 90 xsdb "$REPO/AXKU15_RTL/scripts/load_mb_elf.tcl" "$C_ELF" 2>&1 | tee "$LOGDIR/testC_elfload_${TS}.log" | grep -iE "INFO:|ERROR:|WARN:|MicroBlaze|dow|con" | head -12
ELF_RC=${PIPESTATUS[0]}

if [ "$ELF_RC" -ne 0 ]; then
  echo "ERROR: FC ELF load failed (rc=$ELF_RC)"
  sudo kill $UART_PID 2>/dev/null
  exit 1
fi

# 3. Settle + ping gate
echo "--- settle 25s for lwIP/PHY (200 MHz MB domain) ---"
sleep 25
echo "--- UART snapshot (first 40 lines) ---"
sudo head -40 "$LOGDIR/uart_testC_${TS}.log" 2>/dev/null || true

echo "--- ping gate ---"
ping -c 20 -i 0.2 -W 2 192.168.10.50 2>&1 | tee "$LOGDIR/testC_ping_${TS}.log" | tail -4
LOSS=$(ping -c 20 -i 0.2 -W 2 192.168.10.50 2>&1 | grep -oE "[0-9]+% packet loss" | grep -oE "^[0-9]+")
echo "PING_LOSS=${LOSS:-100}"

if [ "${LOSS:-100}" -ne 0 ]; then
  echo "WARN: ping loss ${LOSS:-100}% — retry ARP (extra 10s settle)"
  sleep 10
  ping -c 10 -i 0.2 -W 2 192.168.10.50 2>&1 | tee -a "$LOGDIR/testC_ping_${TS}.log" | tail -4
  LOSS=$(ping -c 10 -i 0.2 -W 2 192.168.10.50 2>&1 | grep -oE "[0-9]+% packet loss" | grep -oE "^[0-9]+")
  echo "PING_LOSS_RETRY=${LOSS:-100}"
fi

# 4. 13-ROI sweep with chunk-size 1440 (matching FC ELF ROCE_MAX_PAYLOAD=1440)
echo "--- 13-ROI sweep (chunk-size 1440, MB 200 MHz) ---"
cd "$REPO"
timeout 900 python3 docs/axku15/ethernet/phase1_bench/build/measure_doorbell_wire_latency.py \
  --csv-out "$CSV" --outdir "$LOGDIR/captures_testC_${TS}" \
  --burst-cap 32 --mr-len 8388608 --cpu-pin 30 --chunk-size 1440 2>&1 | tee "$LOGDIR/testC_sweep_${TS}.log" | grep -iE "ROI|frames|FAIL|CSV|link down|sideband|RTR|ok\]" | head -40
SWEEP_RC=${PIPESTATUS[0]}

# 5. Stop UART capture
sudo kill $UART_PID 2>/dev/null
sleep 1

echo "=== Test C DONE $TS (sweep rc=$SWEEP_RC) ==="
echo "CSV=$CSV"
cat "$CSV" 2>/dev/null

# 6. Check frames_captured for multi-chunk ROIs
echo "--- frames_captured audit ---"
awk -F, 'NR>1 && $3>1 {print "ROI="$1" chunks="$3" frames="$4}' "$CSV" 2>/dev/null
