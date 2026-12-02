# AXKU15 Ethernet benchmarks

Host-side tooling for latency / throughput measurements against the MicroBlaze + lwIP stack (default IP `192.168.10.50`).

**Related (RDMA plan stages):**

| Path | Stage |
|------|-------|
| `tools/bench/eth_to_gpu/` | Stage 1 — 1G Ethernet → GPU precursor (not RDMA) |
| `tools/bench/cmac/check_cmac_stage_gate.sh` | Stage 2 — CMAC + stream DMA dry-run gate |
| `tools/bench/roce_gpu/` | Stage 3 — host RNIC / peermem / perftest (blocks gracefully without ConnectX) |

**Prerequisite:** load firmware that exposes ICMP and an lwiperf TCP server on port 5001 (and UDP support if you want UDP iperf). Do not expect useful TCP/UDP numbers with the ICMP-only stub firmware.

## Host packages

```bash
sudo apt-get install -y iperf hping3
iperf --version
hping3 -v
```

`ping` flood (`ping -f`) typically needs root or `CAP_NET_RAW`. Use `--skip-flood` if that is unavailable.

## Run the suite

From the repo root (after the FPGA is reachable at `192.168.10.50`):

```bash
bash tools/bench/run_eth_benchmarks.sh
# or: ./tools/bench/run_eth_benchmarks.sh  (if the filesystem allows +x)
```

Options:

| Flag | Meaning |
|------|---------|
| `--target IP` | Override FPGA address |
| `--skip-flood` | Skip `ping -f` |
| `--quick` | Shorter durations / fewer packets |

Outputs land in:

`docs/axku15/ethernet/bench_results/<YYYYMMDD_HHMMSS>/`

including raw `*.txt` logs, `manifest.json`, and `summary.txt`.

## Plot a dashboard

Prefer the project venv (matplotlib):

```bash
.venv/bin/python3 tools/bench/plot_eth_benchmarks.py \
  --results-dir docs/axku15/ethernet/bench_results/<YYYYMMDD_HHMMSS>
```

Writes `eth_benchmark_dashboard.png` (2×3 grid) into that results directory.

## Notes

- Phase 5 report (`docs/axku15/ethernet/ETH_BENCHMARK_REPORT.md`) should only be written after a real silicon run — do not invent numbers.
- `hping3` is installed for optional advanced probing; the automated suite uses `ping` + `iperf` (iperf2).
