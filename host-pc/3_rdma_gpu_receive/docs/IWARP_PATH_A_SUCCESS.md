# iWARP Path A (Case A) — SUCCESS GATE

**Verdict:** **PASSED** (2026-07-14, ~11:50–12:13 UTC+8)  
**Branch:** `Teink/iWARP`  
**Transcript:** `6b0c395f-cf49-440a-9eaf-2224408b23c4`  
**Full terminal proof:** [`IWARP_CASE_A_RESULTS.md`](IWARP_CASE_A_RESULTS.md)  
**Archived raw logs:** [`bench_results/iwarp_path_a_20260714/`](bench_results/iwarp_path_a_20260714/)

> **Naming:** In the Jul 14 bring-up plan, **Path A = Case A** = host Soft-iWARP (`siw`) only.  
> It is **not** QSFP CMAC Path A, and **not** FPGA iWARP. FPGA TOE/RDMA was explicitly out of scope.

---

## 1. What PASSED

| Gate | Criteria | Result |
|------|----------|--------|
| G1 | `siw` module loads; `ib_core` / `ib_uverbs` / `rdma_cm` / `iw_cm` present | **PASS** |
| G2 | RDMA links: `siw0`↔`enp10s0`, `siw_loop`↔`lo`, `siw_a`/`siw_b` on veth netns | **PASS** |
| G3 | iWARP verbs over `rdma_cm`: WRITE / SEND / READ BW @ ≤64 KB | **PASS** |
| G4 | RDMA READ latency usable (typical ≈ 2.6–2.9 µs @ 2–1024 B over veth) | **PASS** |
| G5 | RDMA WRITE into `cudaHostAlloc` MR + `cudaMemcpyAsync` → VRAM + checksum | **PASS** (64 KB / 1 MB / 4 MB) |
| G6 | FPGA as iWARP peer | **N/A** (out of scope; board stayed lwIP TCP-only) |

**Honest ceiling:** This is software iWARP over TCP into **host pinned RAM**, then a CUDA H2D copy. It is **not** GPUDirect RDMA / zero-copy into VRAM (`siw` has no `reg_user_mr_dmabuf` / peermem).

---

## 2. Bench topology & IPs

```
ns_a (siw_a @ 10.0.0.1) ── veth ── ns_b (siw_b @ 10.0.0.2) + CUDA pinned MR + GPU VRAM
                │
enp10s0 siw0 @ 192.168.10.1/24 ── RJ45 ── AXKU15 lwIP 192.168.10.50  (ping only; no iWARP CM)
```

| Role | Interface / device | Address |
|------|--------------------|---------|
| Host NIC (physical) | Intel I226-V `enp10s0` | `192.168.10.1/24` |
| Host Soft-iWARP (physical) | `siw0` | bound to `enp10s0` (not exercised vs FPGA for iWARP) |
| Case A client | `siw_a` in `ns_a` | `10.0.0.1/24` |
| Case A server (GPU side) | `siw_b` in `ns_b` | `10.0.0.2/24` |
| FPGA (non-regression ping) | AXKU15 RGMII + lwIP | `192.168.10.50` |
| GPU | NVIDIA RTX A2000 12 GB | CUDA 12.6 |

**Host:** kernel `7.0.0-27-generic`.

---

## 3. Important inputs

### Host stack
```bash
sudo apt-get install -y ibverbs-utils perftest rdma-core libibverbs-dev librdmacm-dev rdmacm-utils
sudo modprobe siw
sudo rdma link add siw0 type siw netdev enp10s0
# veth + netns pair for loopback (see IWARP_CASE_A_RESULTS.md §T2 / Step 1)
```

### Test software
| Artifact | Path |
|----------|------|
| GPU pinned-MR verifier | `tools/bench/iwarp_gpu/iwarp_gpu_test.c` |
| Makefile (gcc, no nvcc) | `tools/bench/iwarp_gpu/Makefile` |
| Runner | `tools/bench/iwarp_gpu/run_iwarp_gpu.sh` |
| Source SHA256 | `f5875570e9253fc641b2f2b413cc336dec24c31630fcb6b8363551870260363f` |

### Why veth + netns?
Self-loopback on `siw0`/`siw_loop` fails `rdma_resolve_addr` with `EADDRNOTAVAIL` because local routes prefer `lo`. Two namespaces with a veth cable make `rdma_cm` resolve to real netdevs.

### FPGA / BD (not required for Path A PASS)
Path A intentionally **does not** reprogram AXKU15 or change the block design.  
The eth-equivalent staging BD (`design_iwarp_staging`) was scaffolded in the same transcript for **Case B** later — see [`IWARP_STAGING_BD_DESIGN.md`](IWARP_STAGING_BD_DESIGN.md) and images below.

| Related (Case B scaffold) | Path |
|---------------------------|------|
| Vivado project | `~/vivado_projects/axku15_iwarp_staging/…/axku15_iwarp_staging.xpr` |
| BD | `design_iwarp_staging.bd` |
| Create BD Tcl | `AXKU15_RTL/scripts/create_bd_iwarp_staging.tcl` |
| Top | `AXKU15_RTL/hdl/axku15_iwarp_staging_top.v` |
| Clocks / pins | MartriQ Table 17 **G12/G11** LVDS_25 200 MHz (same as proven eth; **not** vendor AR32) |

---

## 4. Important outputs (key evidence)

### 4.1 Device enumeration (live after Case A)
```
$ rdma dev
2: siw0: node_type rnic protocol iw ...
3: siw_loop: ...
6: siw_a: ...
7: siw_b: ...

$ ibv_devices
    siw0 / siw_loop / siw_a / siw_b
```

### 4.2 Perftest (ns_a → ns_b, `--rdma_cm`)
| Test | Size | BW avg | rc |
|------|-----:|-------:|---:|
| `ib_write_bw` | 64 KB | 1124.49 MiB/s | 0 |
| `ib_send_bw` | 64 KB | 1095.64 MiB/s | 0 |
| `ib_read_bw` | 64 KB | 579.83 MiB/s | 0 |
| `ib_read_lat` | 1024 B | typical 2.89 µs | 0 |
| WRs ≥ 128 KB over veth/siw | — | fail (siw+veth framing; split WRs) | 1 |

### 4.3 GPU path — 4 MB (verbatim PASS)
From archived [`bench_results/iwarp_path_a_20260714/iwgpu_server.log`](bench_results/iwarp_path_a_20260714/iwgpu_server.log):

```
transfer_bytes       = 4194304
rdma_write_Gbps      = 5.786   (into pinned host MR)
h2d_copy_Gbps        = 165.649   (pinned host -> GPU VRAM)
checksum_pinned      = 0x13200000
checksum_gpu         = 0x13200000
checksum_expected    = 0x13200000
byte_match           = YES
RESULT               = PASS
NOTE: This is NOT GPUDirect RDMA / NOT zero-copy to VRAM.
```

| Size | RDMA WRITE Gb/s (pinned) | H2D Gb/s | RESULT |
|-----:|-------------------------:|---------:|:------:|
| 64 KB | 6.375 | 10.20 | PASS |
| 1 MB | 7.633 | 97.06 | PASS |
| 4 MB | 5.816 | 165.65 | PASS |

### 4.4 FPGA non-regression (TCP only)
```
$ ping -c 2 192.168.10.50
2 packets transmitted, 2 received, 0% packet loss
rtt min/avg/max/mdev = 0.257/0.260/0.263/0.003 ms
```
No iWARP CM attempted to the FPGA (lwIP cannot answer MPA/DDP/RDMAP).

RGMII/lwIP silicon foundation (separate branch) remains: worktree  
`MartriQ-FPGA.worktrees/axku-ethernet-rdma` → `docs/axku15/ethernet/ETH_PING_SILICON_PASS_2026-07-14.md`  
(`Teink/AXKU-Ethernet-RDMA`, 10/10 ping @ `192.168.10.50`).

---

## 5. Block design assets

Path A itself has **no FPGA BD**. The staging BD (eth rename + iWARP insertion placeholders) created the same day is exported here for architecture context / Case B handoff:

| Asset | Path |
|-------|------|
| PNG | [`images/design_iwarp_staging_block_design.png`](images/design_iwarp_staging_block_design.png) |
| PDF | [`images/design_iwarp_staging_block_design.pdf`](images/design_iwarp_staging_block_design.pdf) |
| SVG | [`images/design_iwarp_staging_block_design.svg`](images/design_iwarp_staging_block_design.svg) |
| Export Tcl | [`images/export_iwarp_staging_bd.tcl`](images/export_iwarp_staging_bd.tcl) (needs Vivado GUI / `xvfb-run`) |

![design_iwarp_staging block design](images/design_iwarp_staging_block_design.png)

Narrative + clock/reset/IP/address map: [`IWARP_STAGING_BD_DESIGN.md`](IWARP_STAGING_BD_DESIGN.md).

---

## 6. Design logic (Path A vs Case B)

```mermaid
flowchart LR
  subgraph PathA ["Path A / Case A — PASSED"]
    C[siw client ns_a] -->|RDMA WRITE rdma_cm| S[siw server ns_b]
    S --> P[cudaHostAlloc pinned MR]
    P -->|cudaMemcpyAsync| G[GPU VRAM]
  end
  subgraph OutOfScope ["Out of Path A scope"]
    F[AXKU15 lwIP RGMII] -->|ICMP/TCP only| H[enp10s0]
  end
  subgraph CaseB ["Case B — staging / future"]
    BD[design_iwarp_staging eth-equivalent BD] --> TOE["future iWARP TOE placeholder"]
  end
```

| Path | Meaning | FPGA change? | Outcome 2026-07-14 |
|------|---------|--------------|--------------------|
| **A / Case A** | Host `siw` verbs + pinned→VRAM | **No** | **PASS** |
| **Case B** | Staging bitstream = eth rename; true iWARP IP still absent | Yes (staging build) | See [`IWARP_CASE_B_RESULTS.md`](IWARP_CASE_B_RESULTS.md) (PARTIAL) |
| True FPGA iWARP | TOE + MPA/DDP/RDMAP in PL | Large IP effort | Research: **no days-scale core** — [`AXKU15_IWARP_RJ45_FEASIBILITY.md`](AXKU15_IWARP_RJ45_FEASIBILITY.md) |
| GPUDirect Case B (vocab) | ConnectX + peermem / dmabuf | Host NIC class change | **Blocked** on I226+siw |

---

## 7. Known gaps & next steps

- **Not GPUDirect.** Need ConnectX-class RNIC + `nvidia-peermem` / `ibv_reg_mr_dmabuf` for zero-copy VRAM.
- **Not FPGA iWARP.** Staging BD still lwIP; insert real TOE only when IP exists (§4 of staging BD doc).
- **veth/siw limits:** single WR ≥128 KB fails; `ib_write_lat`/`ib_send_lat` hang — use `ib_read_lat` and ≤64 KB WRs (GPU test already chunks).
- **Case B:** prove staging bit + ELF on silicon (ping + UART `IWARP STAGING` banner) after power-cycle; do not confuse with Path A PASS.

---

## 8. Chronology (transcript `6b0c395f-cf49-440a-9eaf-2224408b23c4`)

| Time (UTC+8) | Event |
|--------------|-------|
| ~11:44 | Branch `Teink/iWARP` created; iWARP plan execution starts |
| ~11:50 | User: start **Case A first**; Case B only after Case A passes |
| ~11:51 | Research: siw OK on I226; GPUDirect via siw **blocked** |
| ~11:52–12:13 | Case A implement: siw + perftest + `iwarp_gpu_test` → **PASS** |
| ~12:51 | User confirms Case A proof in report; power-cycles board for Case B |

---

*Primary deliverable for Path A success gating on `Teink/iWARP`.*
