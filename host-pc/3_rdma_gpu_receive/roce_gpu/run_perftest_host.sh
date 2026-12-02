#!/usr/bin/env bash
# Host perftest wrapper (ib_write_bw / ib_read_bw / ib_send_bw).
# Fails gracefully when RNIC or perftest tools are missing.
# Does NOT invent bandwidth numbers — only records tool output when run.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
OUT_DIR="${REPO_ROOT}/docs/axku15/ethernet/bench_results/roce_gpu_$(date +%Y%m%d_%H%M%S)"
MODE="check"   # check | server | client
TEST="ib_write_bw"
HOST=""
EXTRA=()

usage() {
  cat <<EOF
Usage: $0 [--check|--server|--client HOST] [--test ib_write_bw|ib_read_bw|ib_send_bw] [-- ...]

  --check          Verify tools + RNIC only (default; no fabricated numbers)
  --server         Run perftest server locally
  --client HOST    Run perftest client against HOST
  --test NAME      Which perftest binary (default: ib_write_bw)
  --               Extra args passed to perftest

Examples:
  $0 --check
  $0 --server --test ib_write_bw
  $0 --client 192.168.20.10 --test ib_write_bw -- -d mlx5_0 -F
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --check) MODE=check; shift ;;
    --server) MODE=server; shift ;;
    --client) MODE=client; HOST="${2:-}"; shift 2 ;;
    --test) TEST="${2:-}"; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    --) shift; EXTRA+=("$@"); break ;;
    *) EXTRA+=("$1"); shift ;;
  esac
done

echo "=== perftest host wrapper ==="
echo "mode=${MODE} test=${TEST}"
echo "time: $(date -Iseconds)"

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
if ! bash "${SCRIPT_DIR}/check_ibv_devices.sh"; then
  echo
  echo "PERFTEST_STATUS=BLOCKED"
  echo "reason: no usable RDMA device / ibverbs tools"
  echo "Stage 3 requires a ConnectX-class (or equivalent) RoCE NIC on the host."
  exit 2
fi

if ! command -v "${TEST}" >/dev/null 2>&1; then
  echo "PERFTEST_STATUS=BLOCKED"
  echo "reason: ${TEST} not found"
  echo "hint: sudo apt-get install -y perftest"
  exit 2
fi

if [[ "${MODE}" == "check" ]]; then
  echo "PERFTEST_STATUS=TOOLS_OK"
  echo "note: no bandwidth run in --check mode (refusing to invent numbers)"
  command -v ib_write_bw ib_read_bw ib_send_bw 2>/dev/null || true
  exit 0
fi

mkdir -p "${OUT_DIR}"
LOG="${OUT_DIR}/${TEST}_${MODE}.log"
{
  echo "time=$(date -Iseconds)"
  echo "mode=${MODE} test=${TEST} host=${HOST}"
  echo "extra=${EXTRA[*]:-}"
  echo "----"
} | tee "${LOG}"

set +e
if [[ "${MODE}" == "server" ]]; then
  "${TEST}" "${EXTRA[@]}" 2>&1 | tee -a "${LOG}"
  rc=${PIPESTATUS[0]}
elif [[ "${MODE}" == "client" ]]; then
  if [[ -z "${HOST}" ]]; then
    echo "PERFTEST_STATUS=BLOCKED"
    echo "reason: --client requires HOST"
    exit 2
  fi
  "${TEST}" "${EXTRA[@]}" "${HOST}" 2>&1 | tee -a "${LOG}"
  rc=${PIPESTATUS[0]}
else
  echo "PERFTEST_STATUS=BLOCKED"
  echo "reason: unknown mode ${MODE}"
  exit 2
fi
set -e

echo "log=${LOG}"
if [[ "${rc}" -eq 0 ]]; then
  echo "PERFTEST_STATUS=RAN_OK"
else
  echo "PERFTEST_STATUS=RAN_FAIL rc=${rc}"
fi
exit "${rc}"
