# RDMA → GPU over Ethernet — Stage 3 verify report

**Date:** 2026-07-14T10:18:58+08:00  
**Host:** `teink-System-Product-Name`  
**Stage 3 verdict:** **BLOCKED** (no ConnectX / RoCE RNIC)  
**Stage 2 (CMAC + stream DMA):** **OPEN** — see [CMAC_STREAM_DMA_STAGE_GATE.md](CMAC_STREAM_DMA_STAGE_GATE.md)

**Architecture lock (unchanged):**

- No FPGA Soft-RoCE / ERNIC / `rxe` integration  
- RoCE verbs stay on the **host RNIC**  
- Extra FPGA IP for high-rate path = **CMAC US+ + stream DMA** only  

Authority: [../../AXKU15_QSFP28_ROCE_INTEGRATION_PLAN.md](../../AXKU15_QSFP28_ROCE_INTEGRATION_PLAN.md)

---

## Cross-links (Stage 0–2)

| Stage | Document | Status at report time |
|-------|----------|------------------------|
| 0 Inventory | [RDMA_GPU_VERIFY_INVENTORY.md](RDMA_GPU_VERIFY_INVENTORY.md) | **PRESENT** — RNIC EMPTY; GPU PASS; FPGA ping FAIL this capture |
| 1 Precursor (1G → GPU, not RDMA) | [ETH_TO_GPU_PRECURSOR_REPORT.md](ETH_TO_GPU_PRECURSOR_REPORT.md) | Expected path; may land concurrently via sibling agent (`tools/bench/eth_to_gpu/` scaffolding observed) |
| 2 CMAC + stream DMA | [CMAC_STREAM_DMA_STAGE_GATE.md](CMAC_STREAM_DMA_STAGE_GATE.md) | **OPEN** — no Path A `.bit`; BD incomplete; no CMAC program (1G eth JTAG live) |
| Silicon matrix | [DUAL_QSFP_SILICON_MATRIX.md](DUAL_QSFP_SILICON_MATRIX.md) | Path A PENDING_USER; Path B JTAG FAIL |
| GPUDirect host patterns | [../../../ActiveSDK/docs/GPUDIRECT_COMPAT.md](../../../ActiveSDK/docs/GPUDIRECT_COMPAT.md) | peermem install/modprobe checklist |

Tooling: `tools/bench/roce_gpu/`, `tools/bench/cmac/check_cmac_stage_gate.sh`

---

## Host inventory (this capture)

| Item | Result |
|------|--------|
| ConnectX / Mellanox / InfiniBand PCI | **None** (`lspci` empty for those vendors) |
| `/sys/class/infiniband` | Empty / no devices |
| `ibv_devices` | **Not installed** (`ibverbs-utils` missing) |
| `perftest` (`ib_write_bw` / …) | **Not available** (blocked by RNIC + packages) |
| Ethernet NICs | Intel I226-V `0a:00.0`; Aquantia AQC113 `0b:00.0` — **not RoCE RNICs** |
| GPU | NVIDIA RTX A2000 12GB, driver **595.71.05**, bus `00000000:01:00.0` |
| `nvidia-peermem` | Module file present (`nvidia-peermem.ko` 595.71.05); **not loaded** (needs root `modprobe`) |
| `ib_core` | Loaded; no mlx5 / RNIC provider in use |

**perftest BW / latency:** *not run — no RNIC. Numbers are not invented.*

---

## Stage 3 dry-run script output (verbatim summary)

```
STAGE2=OPEN
STAGE3=BLOCKED
ibv_rc=2 peermem_rc=1 perftest_check_rc=2
```

Re-run:

```bash
bash tools/bench/roce_gpu/check_stage_gates.sh
```

---

## Why BLOCKED

Stage 3 pass criteria require a host RoCE-capable NIC, `rdma-core` / verbs, `perftest` numbers, and GPU memory registration via peer-mem / GPUDirect on that **RNIC**.

This host has **no ConnectX-class NIC**. Installing Soft-RoCE on MicroBlaze or claiming RoCE over the JL21221 1G RJ45 path is **explicitly out of scope**.

Stage 2 is also still **OPEN** (CMAC bit + stream DMA missing), so even with an RNIC the FPGA high-rate dataplane is not ready. Host↔host RNIC loopback can still be exercised offline once hardware arrives.

---

## Operator next steps (unblock Stage 3)

1. **Install a dedicated RoCE NIC** (ConnectX or equivalent) in the verification PC; cable to a RoCE-capable segment / peer (or second RNIC for loopback).  
2. Install host stack: `sudo apt-get install -y rdma-core ibverbs-utils perftest` (and OFED / vendor drivers as required for the NIC).  
3. Confirm: `bash tools/bench/roce_gpu/check_ibv_devices.sh` → `STATUS=OK`.  
4. Load peermem: `sudo modprobe nvidia-peermem` → `bash tools/bench/roce_gpu/check_peermem.sh` → `STATUS=LOADED`.  
5. Host↔host (or RNIC loopback) first:  
   `bash tools/bench/roce_gpu/run_perftest_host.sh --server --test ib_write_bw`  
   and client on peer — **paste real logs** into this report (replace BLOCKED section).  
6. Complete Stage 2 silicon ([CMAC_STREAM_DMA_STAGE_GATE.md](CMAC_STREAM_DMA_STAGE_GATE.md)) before claiming FPGA-facing multi-gig + RoCE fabric verification.  
7. Re-check Stage 0/1: [RDMA_GPU_VERIFY_INVENTORY.md](RDMA_GPU_VERIFY_INVENTORY.md), [ETH_TO_GPU_PRECURSOR_REPORT.md](ETH_TO_GPU_PRECURSOR_REPORT.md).

---

## Pass criteria (for when RNIC exists)

| Check | Required evidence |
|-------|-------------------|
| `ibv_devices` non-empty | Real device list |
| `nvidia-peermem` loaded | `lsmod` + Stage 3 GPU landing path |
| `perftest` | Measured BW/lat from **actual** run logs under `docs/axku15/ethernet/bench_results/roce_gpu_*` |
| GPU buffer | Verified contents / checksum after NIC→GPU path |
| FPGA role | Packet producer/consumer on CMAC after Stage 2 PASS — still not Soft-RoCE |

Until then: **Stage 3 = BLOCKED**.
