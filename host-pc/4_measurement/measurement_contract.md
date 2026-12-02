# Phase-1 measurement contract (frozen)

**Status:** FROZEN 2026-07-22 (Phase A / Loop 0 docs)  
**Campaign plan:** [`docs/AXKU15_PHASE1_TRANSPORT_BENCHMARK_PLAN.md`](../../../../AXKU15_PHASE1_TRANSPORT_BENCHMARK_PLAN.md)  
**Workspace root:** `docs/axku15/ethernet/phase1_bench/`

Do not change this file mid-campaign without an explicit contract amendment note in `notes/` and a matching update to the Phase-1 plan doc.

---

## 1. Topology and link label

| Field | Locked value |
|-------|----------------|
| Board | ALINX AXKU15 (XCKU15P) |
| PHY path | RJ45 **RGMII 1GbE** (JL2121D family per board manual) |
| Peer | PC NIC — expected host iface `enp10s0`; Soft-RoCE `rxe` where RoCE needs a host peer |
| FPGA IP (nominal) | `192.168.10.50/24` (match LKG eth bench unless amended) |
| Host IP (nominal) | `192.168.10.1/24` |

**Mandatory result label:** every CSV row, plot title, and report claim must carry:

```text
LINK=1G_RGMII
```

**Interpretation ban:** numbers under this label are **not** transferable to 25G/100G / NVQLink-class floors. 1GbE serialization is ~1000× worse than 25G — see [`docs/AXKU15_KCU116_CHAIN_REPORT_FEISHU.md`](../../../../AXKU15_KCU116_CHAIN_REPORT_FEISHU.md).

---

## 2. ROI set (13 Hamamatsu sizes)

Same 13 ROIs as [`KCU116_ETH_RTL/docs/HAMAMATSU_ORCA_QUEST2_C15550_ROI_MATRIX.md`](../../../../../KCU116_ETH_RTL/docs/HAMAMATSU_ORCA_QUEST2_C15550_ROI_MATRIX.md).  
Primary axis = **16-bit / 2 B/px** (synthetic frames; no live camera on this bench).

| # | ROI label | W×H (px) | Frame size (bytes) |
|---|-----------|----------|--------------------|
| 1 | Lightsheet minimum | 1×4 | 8 |
| 2 | Sub-array minimum (Area) | 4×4 | 32 |
| 3 | Narrow strip | 256×4 | 2,048 |
| 4 | Narrow strip | 256×8 | 4,096 |
| 5 | Full-width strip | 4096×4 | 32,768 |
| 6 | Full-width strip | 4096×8 | 65,536 |
| 7 | Square | 256×256 | 131,072 |
| 8 | Square | 512×512 | 524,288 |
| 9 | 4×4 binning (full sensor) | 1024×576 | 1,179,648 |
| 10 | Square | 1024×1024 | 2,097,152 |
| 11 | 2×2 binning (full sensor) | 2048×1152 | 4,718,592 |
| 12 | Square | 2048×2048 | 8,388,608 |
| 13 | Full frame | 4096×2304 | 18,874,368 |

---

## 3. Transports in scope

| ID | Mode | Silicon expectation | Output |
|----|------|---------------------|--------|
| **A** | Plain Ethernet / lwIP UDP or TCP echo baseline | Program LKG `AXKU15_RTL/build/axku15_eth.bit` (+ matching ELF) | `results/ethernet_baseline.csv` |
| **B** | RoCEv2-lite doorbell WRITE | First program `AXKU15_RTL/build/axku15_roce_doorbell_v1_tfix.bit` (+ matching ELF); prove BTH+RETH on UDP/4791 | `results/rocev2.csv` |
| **C** | iWARP | **Documented infrastructure blocker** — not a third silicon curve unless a true TOE bitstream appears | `results/iwarp_blocker.md` (≤60 min timebox) |

References:

- Ethernet LKG: [`docs/axku15/ethernet/ETH_BENCHMARK_REPORT.md`](../ETH_BENCHMARK_REPORT.md)
- Prior RoCE lite FAIL context: [`docs/axku15/ethernet/ROCEV2_LITE_SILICON_RESULTS.md`](../ROCEV2_LITE_SILICON_RESULTS.md)
- iWARP honesty: [`docs/axku15/ethernet/IWARP_CASE_B_RESULTS.md`](../IWARP_CASE_B_RESULTS.md)

---

## 4. Timestamp points (identical semantics across modes)

Prefer in this order:

1. **Wire / tshark ns capture** for data-plane (KCU116 doorbell wire methodology — port `measure_doorbell_wire_latency.py` / `measure_oneway_latency.py` from `KCU116_ETH_RTL/scripts/`).
2. **Host CQ / MR land** only if proven equivalent and documented per mode.
3. Optional **free-running FPGA counter** (`timestamp_counter.v` or successor) as cross-check.

**Not in contract for RJ45 Phase-1:** PG210 hardware 1588 — no PG210 HDL on this path today.

---

## 5. Success metrics and gates

| Gate | Criterion |
|------|-----------|
| Link | Stable link before sweeps; PHY/link logged under `logs/` |
| Ping | Loss **&lt; 5%** before ROI sweeps |
| RoCE authenticity | Real **BTH+RETH** on **UDP/4791** (capture under `captures/`) |
| CSV stats | min / mean / p50 / p99 + loss per ROI |
| Plots | New files under `reports/` or `results/`; **never overwrite** prior KCU116 or prior AXKU15 bench artifacts |
| Consistency (Loop 6) | 1 small + 1 medium ROI re-run for Ethernet + RoCE; variance judged OK in summary |

---

## 6. Iron Rule (power-cycle)

Power-cycle is the **last** resort, never the first.

1. Exhaust docs-first, differential diagnostic (known-good bit), MDIO/firmware/RTL/ILA avenues as applicable.
2. Prefer **JTAG reprogram-recovery** (known-good then target) before asking for a physical power-cycle.
3. Only escalate power-cycle when a physical-layer fault is proven and logged.

See fpga-bringup-distilled Iron Rule (power-cycle last / reprogram-recovery first).

---

## 7. Workspace layout

| Dir | Use |
|-----|-----|
| `build/` | Local build scratch for this campaign (if any) |
| `logs/` | UART, xsdb, ping, tool-version, git-hash logs |
| `bitstreams/` | Copies or pointers/hashes of programmed bits (prefer sha256 notes; do not clobber LKG trees) |
| `captures/` | pcap / tshark / ILA exports |
| `results/` | `ethernet_baseline.csv`, `rocev2.csv`, `iwarp_blocker.md`, consistency CSVs |
| `reports/` | `phase1_summary.md`, plots |
| `notes/` | This contract + mid-run amendments |

---

## 8. Out of scope until Phase-1 handoff

- FireBird / P2P / GPUDirect / RC modeling silicon
- QSFP28 SerDes Stages 0–3 (owned by the low-latency chain plan)
- Integrating `iwarp_toe/` into a bitstream inside the 6h window
- Claiming Phase-1 RJ45 curves as 25G/100G floors
