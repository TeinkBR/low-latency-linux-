#!/usr/bin/env bash
# On-silicon re-test of the FIXED B variant (ROCE_MAX_PAYLOAD=1500 -> 1440).
# Iron Rule: reprogram-recovery (JTAG reprogram + ELF reload), NO power-cycle.
# JTAG single-owner: program + load + sweep, then release.
set -uo pipefail
TS=$(date -u +%Y%m%dT%H%M%SZ)
REPO="/media/teink/7B60CECA750C6248/MartriQ-FPGA"
B_BIT="/media/teink/7B60CECA750C6248/MartriQ-FPGA.worktrees/axku15-opt-B/AXKU15_RTL/build/axku15_roce_opt_B_chunk1500.bit"
B_LTX="/media/teink/7B60CECA750C6248/MartriQ-FPGA.worktrees/axku15-opt-B/AXKU15_RTL/build/axku15_eth_top.ltx"
FIXED_ELF="/media/teink/7B60CECA750C6248/MartriQ-FPGA.worktrees/axku15-opt-AB/AXKU15_RTL/firmware/build/axku15_rocev2_lite_opt_FB.elf"
LOGDIR="$REPO/docs/axku15/ethernet/phase1_bench/logs"
CSV="$REPO/docs/axku15/ethernet/phase1_bench/results/onsilicon_B_chunk1500_fixed.csv"
PROBE=/tmp/jtag_probe_b.tcl
PROG=/tmp/jtag_prog_b.tcl
XSDB=/tmp/xsdb_load_b.tcl
mkdir -p "$LOGDIR"

echo "=== FIXED-B re-test $TS ==="
echo "B_BIT=$B_BIT ($(sha256sum "$B_BIT" | cut -c1-16)...)"
echo "FIXED_ELF=$FIXED_ELF ($(sha256sum "$FIXED_ELF" | cut -c1-16)...)"
echo "CSV=$CSV"

# 1. Program the B bitstream (JTAG single-owner)
cat > "$PROG" <<EOF
open_hw_manager
connect_hw_server -url localhost:3121 -quiet
open_hw_target -quiet
set dev [lindex [get_hw_devices -filter {PART == xcku15p}] 0]
current_hw_device \$dev
set_property PROGRAM.FILE [file normalize "$B_BIT"] \$dev
catch { set_property PROBES.FILE [file normalize "$B_LTX"] \$dev }
program_hw_devices \$dev
puts "INFO: programmed \$dev with $B_BIT"
close_hw_target
disconnect_hw_server
exit
EOF

echo "--- program B bitstream ---"
source /home/teink/2026.1/Vivado/settings64.sh 2>/dev/null
timeout 120 vivado -mode batch -nojournal -nolog -source "$PROG" 2>&1 | tee "$LOGDIR/testB_fixed_program_${TS}.log" | grep -i -E "programmed|End of startup|error|FAIL" | head -10

# 2. Load the fixed F+B ELF via xsdb (use proven load_mb_elf.tcl)
echo "--- load fixed FB ELF ---"
timeout 90 xsdb /media/teink/7B60CECA750C6248/MartriQ-FPGA/AXKU15_RTL/scripts/load_mb_elf.tcl "$FIXED_ELF" 2>&1 | tee "$LOGDIR/testB_fixed_elfload_${TS}.log" | grep -iE "INFO:|ERROR:|WARN:|MicroBlaze|dow|con" | head -12

# 3. Settle + ping gate
echo "--- settle 25s for lwIP/PHY ---"
sleep 25
echo "--- ping gate ---"
ping -c 20 -i 0.2 -W 2 192.168.10.50 2>&1 | tee "$LOGDIR/testB_fixed_ping_${TS}.log" | tail -4
LOSS=$(ping -c 20 -i 0.2 -W 2 192.168.10.50 2>&1 | grep -oE "[0-9]+% packet loss" | grep -oE "^[0-9]+")
echo "PING_LOSS=${LOSS:-100}"

# 4. 13-ROI sweep
echo "--- 13-ROI sweep ---"
cd "$REPO"
mkdir -p "$LOGDIR/captures_testB_fixed_${TS}"
timeout 900 python3 docs/axku15/ethernet/phase1_bench/build/measure_doorbell_wire_latency.py \
  --csv-out "$CSV" --outdir "$LOGDIR/captures_testB_fixed_${TS}" \
  --burst-cap 32 --mr-len 8388608 --cpu-pin 30 2>&1 | tee "$LOGDIR/testB_fixed_sweep_${TS}.log" | grep -iE "ROI|frames|FAIL|CSV|link down|sideband|RTR|ok\]" | head -40

echo "=== FIXED-B DONE $TS ==="
echo "CSV=$CSV"
cat "$CSV" 2>/dev/null
