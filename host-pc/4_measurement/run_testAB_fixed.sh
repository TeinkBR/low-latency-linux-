#!/usr/bin/env bash
# On-silicon re-test of the FIXED AB combined variant (A 125MHz + B chunk1440 + F printf + host tune).
# Iron Rule: reprogram-recovery (JTAG reprogram + ELF reload), NO power-cycle.
set -uo pipefail
TS=$(date -u +%Y%m%dT%H%M%SZ)
REPO="/media/teink/7B60CECA750C6248/MartriQ-FPGA"
AB_BIT="/media/teink/7B60CECA750C6248/MartriQ-FPGA.worktrees/axku15-opt-AB/AXKU15_RTL/build/axku15_roce_opt_AB.bit"
AB_LTX="/media/teink/7B60CECA750C6248/MartriQ-FPGA.worktrees/axku15-opt-AB/AXKU15_RTL/build/axku15_eth_top.ltx"
FIXED_ELF="/media/teink/7B60CECA750C6248/MartriQ-FPGA.worktrees/axku15-opt-AB/AXKU15_RTL/firmware/build/axku15_rocev2_lite_opt_FB.elf"
LOGDIR="$REPO/docs/axku15/ethernet/phase1_bench/logs"
CSV="$REPO/docs/axku15/ethernet/phase1_bench/results/onsilicon_AB_combined_fixed.csv"
PROG=/tmp/jtag_prog_ab.tcl
mkdir -p "$LOGDIR"

echo "=== FIXED-AB re-test $TS ==="
echo "AB_BIT=$AB_BIT ($(sha256sum "$AB_BIT" | cut -c1-16)...)"
echo "FIXED_ELF=$FIXED_ELF ($(sha256sum "$FIXED_ELF" | cut -c1-16)...)"
echo "CSV=$CSV"

# 1. Program the AB bitstream
cat > "$PROG" <<EOF
open_hw_manager
connect_hw_server -url localhost:3121 -quiet
open_hw_target -quiet
set dev [lindex [get_hw_devices -filter {PART == xcku15p}] 0]
current_hw_device \$dev
set_property PROGRAM.FILE [file normalize "$AB_BIT"] \$dev
catch { set_property PROBES.FILE [file normalize "$AB_LTX"] \$dev }
program_hw_devices \$dev
puts "INFO: programmed \$dev with AB bit"
close_hw_target
disconnect_hw_server
exit
EOF

echo "--- program AB bitstream ---"
source /home/teink/2026.1/Vivado/settings64.sh 2>/dev/null
timeout 120 vivado -mode batch -nojournal -nolog -source "$PROG" 2>&1 | tee "$LOGDIR/testAB_fixed_program_${TS}.log" | grep -iE "programmed|End of startup|error|FAIL" | head -10

# 2. Load the fixed F+B ELF via xsdb (proven load_mb_elf.tcl)
echo "--- load fixed FB ELF ---"
timeout 90 xsdb /media/teink/7B60CECA750C6248/MartriQ-FPGA/AXKU15_RTL/scripts/load_mb_elf.tcl "$FIXED_ELF" 2>&1 | tee "$LOGDIR/testAB_fixed_elfload_${TS}.log" | grep -iE "INFO:|ERROR:|WARN:|MicroBlaze|dow|con" | head -12

# 3. Settle + ping gate
echo "--- settle 25s for lwIP/PHY ---"
sleep 25
echo "--- ping gate ---"
ping -c 20 -i 0.2 -W 2 192.168.10.50 2>&1 | tee "$LOGDIR/testAB_fixed_ping_${TS}.log" | tail -4
LOSS=$(ping -c 20 -i 0.2 -W 2 192.168.10.50 2>&1 | grep -oE "[0-9]+% packet loss" | grep -oE "^[0-9]+")
echo "PING_LOSS=${LOSS:-100}"

# 4. Apply host tune
echo "--- apply host tune ---"
sudo bash "$REPO/docs/axku15/ethernet/phase1_bench/build/host_latency_tune.sh" 2>&1 | tee "$LOGDIR/testAB_fixed_hosttune_${TS}.log" | grep -iE "apply|ok|skip|fail|busy_poll|governor" | head -15

# 5. 13-ROI sweep with chunk-size 1440
echo "--- 13-ROI sweep (chunk-size 1440) ---"
cd "$REPO"
mkdir -p "$LOGDIR/captures_testAB_fixed_${TS}"
timeout 900 python3 docs/axku15/ethernet/phase1_bench/build/measure_doorbell_wire_latency.py \
  --csv-out "$CSV" --outdir "$LOGDIR/captures_testAB_fixed_${TS}" \
  --burst-cap 32 --mr-len 8388608 --cpu-pin 30 --chunk-size 1440 2>&1 | tee "$LOGDIR/testAB_fixed_sweep_${TS}.log" | grep -iE "ROI|frames|FAIL|CSV|link down|sideband|RTR|ok\]" | head -40

echo "=== FIXED-AB DONE $TS ==="
echo "CSV=$CSV"
cat "$CSV" 2>/dev/null
