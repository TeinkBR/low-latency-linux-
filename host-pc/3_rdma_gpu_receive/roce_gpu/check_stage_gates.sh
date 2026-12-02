#!/usr/bin/env bash
# Print Stage 2 (CMAC) + Stage 3 (host RoCE/GPU) gate status. Dry-run friendly.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

echo "========== RDMA GPU Ethernet stage gates =========="
echo "repo: ${REPO_ROOT}"
echo "time: $(date -Iseconds)"
echo

echo "---------- Stage 0 / 1 expected docs ----------"
for f in \
  docs/axku15/ethernet/RDMA_GPU_VERIFY_INVENTORY.md \
  docs/axku15/ethernet/ETH_TO_GPU_PRECURSOR_REPORT.md
do
  if [[ -f "${REPO_ROOT}/${f}" ]]; then
    echo "[PRESENT] ${f}"
  else
    echo "[PENDING] ${f} (sibling agent / Stage 0–1)"
  fi
done

echo
echo "---------- Stage 2 (CMAC + stream DMA) ----------"
if bash "${REPO_ROOT}/tools/bench/cmac/check_cmac_stage_gate.sh"; then
  STAGE2=READY_TO_BENCH
else
  STAGE2=OPEN
fi

echo
echo "---------- Stage 3 (host RNIC + peermem + perftest) ----------"
set +e
bash "${SCRIPT_DIR}/check_ibv_devices.sh"
IBV_RC=$?
echo
bash "${SCRIPT_DIR}/check_peermem.sh"
PEER_RC=$?
echo
bash "${SCRIPT_DIR}/run_perftest_host.sh" --check
PERF_RC=$?
set -e

STAGE3=BLOCKED
if [[ "${IBV_RC}" -eq 0 && "${PERF_RC}" -eq 0 ]]; then
  if [[ "${PEER_RC}" -eq 0 || "${PEER_RC}" -eq 1 ]]; then
    STAGE3=RNIC_PRESENT_RUN_PERFTEST
  fi
fi

REPORT="${REPO_ROOT}/docs/axku15/ethernet/RDMA_GPU_ETHERNET_VERIFY_REPORT.md"
if [[ -f "${REPORT}" ]]; then
  echo "[PRESENT] ${REPORT}"
else
  echo "[MISSING] ${REPORT}"
fi

echo
echo "========== Verdict =========="
echo "STAGE2=${STAGE2}"
echo "STAGE3=${STAGE3}"
echo "ibv_rc=${IBV_RC} peermem_rc=${PEER_RC} perftest_check_rc=${PERF_RC}"
echo
echo "Architecture lock: no FPGA Soft-RoCE/ERNIC; RoCE on host RNIC; Stage 2 IP = CMAC + stream DMA."

if [[ "${STAGE3}" == "BLOCKED" ]]; then
  exit 2
fi
exit 0
