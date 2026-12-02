# KCU116 Soft-RoCE Host Assessment — No Hardware RNIC

**Date:** 2026-07-15
**Author:** Read-only host + source verification pass (no silicon / no JTAG / no RTL-BD-firmware edits / no module load)
**Scope:** Verify a ChatGPT RDMA/RoCE Q&A against the user's actual PC hardware, primary sources (PG138, PG047, PG332, UG1239; Linux `rdma_rxe` / rdma-core docs; Intel + Marvell datasheets), and our KCU116 RoCEv2-lite design. Amend the on-silicon host-side build/test/latency plan. This pass complements (does not supersede) `ROCEV2_LITE_IP_ASSESSMENT.md` (FPGA-side claims A–H).

**Worktree / branch:** `/media/teink/7B60CECA750C6248/MartriQ-FPGA.worktrees/kcu116` (`Teink/KCU116`)
**Policy:** READ-ONLY. No `modprobe rdma_rxe`, no `rdma link add`, no JTAG, no bitgen, no RTL/BD/firmware edits. Did NOT contend the in-flight P2/P3 build.

---

## 1. Central Question — Answer

> **Do we need to test RoCEv2 ONLY with the AXI Ethernet IP, or does our custom RoCEv2-lite/RDMA core also work over limited UDP bandwidth through RJ45 given NO hardware RNIC on the PC?**

**ANSWER: YES — our custom RoCEv2-lite/RDMA core works over the RJ45 link with NO hardware RNIC on the PC. A hardware RNIC is NOT required.** This holds for three independent, source-verified reasons:

1. **Our RoCEv2-lite sits ABOVE the AXI Ethernet MAC, not beside a hardware RNIC.** The FPGA data path is `rocev2_lite_tx_top` (8-bit AXIS, CSR-fired) → `axis_8to32_pack` (8→32) → `axis_tx_mux` (32-bit) → AXI Ethernet TEMAC `s_axis_txd` (32-bit per PG138) → Soft PCS SGMII LVDS → DP83867 → RJ45 (`rocev2_lite_tx_top.sv:49`, `axis_8to32_pack.sv:1-22`, `axis_tx_mux.sv:4-5,53`, PG138 *AXI4-Stream Interface*). RoCEv2-lite emits a complete Eth+IPv4+UDP(4791)+BTH(WRITE_ONLY)+RETH+payload+ICRC frame (`rocev2_lite_tx_top.sv:8-10`) — a standard RoCEv2 frame that any RoCEv2 peer can terminate. The MAC is just an Ethernet MAC; it carries the RoCEv2 UDP datagram like any other UDP traffic.

2. **Soft-RoCE (`rdma_rxe`) on the PC IS the RDMA peer — it emulates RoCEv2 in software over ANY ordinary Ethernet NIC.** Per `rxe(7)`: *"The rdma_rxe kernel module provides a software implementation of the RoCEv2 protocol. The RoCEv2 protocol is an RDMA transport protocol that exists on top of UDP/IPv4 or UDP/IPv6. The InfiniBand (IB) Base Transport Header (BTH) is encapsulated in the UDP packet."* Per Red Hat RHEL 9 docs: *"Soft-RoCE is a software implementation of RDMA over Ethernet (RXE). Use Soft-RoCE on hosts without RoCE host channel adapters (HCA)."* Per NVIDIA/Mellanox HowTo: *"Soft-RoCE emulates and works like Mellanox mlx4 hardware RoCE adapter … test RDMA on software over any 3rd party adapters."* The host stack (`rdma-core` 61.0, `libibverbs`, `ibverbs-utils`, `rdma_rxe.ko` present — `modinfo rdma_rxe` = *"Soft RDMA transport"*) is already installed; only the bind step (`rdma link add rxe0 type rxe netdev enp10s0`) is pending, which we deliberately did NOT run (read-only policy).

3. **No hardware RNIC exists on this PC anyway, and none is needed.** `ibv_devinfo` → *"No IB devices found"*; `rdma link show` → empty; `lspci` shows only Intel I226-V (2.5 GbE, consumer) and Aquantia AQC113 (10 GbE, prosumer) — both confirmed non-RDMA (see §3). Soft-RoCE is specifically designed for this exact situation: RDMA over commodity Ethernet with zero hardware offload.

**Therefore:** RoCEv2-lite over RJ45 is valid at the **protocol / correctness / latency** level. What is NOT valid on 1 GbE is **throughput-class RDMA** (GPUDirect RDMA, line-rate RNIC throughput, zero-copy host offload) — see §6.

---

## 2. Host Diagnostics (read-only, run this pass)

| Probe | Result | Interpretation |
|---|---|---|
| `ibv_devinfo` | *"No IB devices found"* | No hardware RNIC / no Soft-RoCE device bound yet |
| `rdma link show` | (empty) | No `rxe` link created yet (consistent with read-only policy — did NOT load/bind) |
| `lspci` | `0a:00.0 Intel I226-V` (rev 06); `0b:00.0 Aquantia AQC113` (rev 03) | Two ordinary Ethernet controllers; no Mellanox/Broadcom/Chelsio/RNIC |
| `ip -br link` | `enp10s0 UP` (b0:82:e2:38:ad:14); `enp11s0 UP` (a0:ad:9f:1c:e9:11); `wlp9s0 UP` | KCU116 RJ45 → **enp10s0** (per ping log 192.168.10.1 → FPGA 192.168.10.50). PCI naming: `enp10s0` = bus 0x0a = I226-V; `enp11s0` = bus 0x0b = AQC113 |
| `lsmod \| grep -E 'rxe\|rdma\|ib_'` | `ib_core 552960 0` (loaded); **`rdma_rxe` NOT loaded** | Infiniband core present; Soft-RoCE module available but not loaded — did NOT load it (read-only) |
| `dpkg -l \| grep rdma-core/ibverbs` | `rdma-core 61.0-2ubuntu3`, `libibverbs1`, `libibverbs-dev`, `ibverbs-utils`, `ibverbs-providers` | Full Soft-RoCE userspace stack installed and ready |
| `modinfo rdma_rxe` | `/lib/modules/7.0.0-27-generic/.../rxe/rdma_rxe.ko.zst`; *"Soft RDMA transport"*; depends `ib_core,ib_uverbs,udp_tunnel,ip6_udp_tunnel` | Module present, in-tree, loadable on demand |

**Interface-to-PHY mapping (authoritative for the amended plan):**
- `enp10s0` = PCI `0a:00.0` = **Intel I226-V (2.5 GbE)** ← KCU116 RJ45 connects here (ping PASS @ 192.168.10.1 → 192.168.10.50). Auto-negotiates to 1 GbE with the FPGA's DP83867. **`rxe` must bind to `enp10s0`.**
- `enp11s0` = PCI `0b:00.0` = Aquantia AQC113 (10 GbE) — not the KCU116 path.

**Soft-RoCE readiness verdict:** host is *one command away* from an `rxe0` device: `rdma link add rxe0 type rxe netdev enp10s0` (not run this pass — read-only / avoid stepping on P3 host setup).

---

## 3. Claim-by-Claim Verification Table

| # | ChatGPT claim | Verdict | Primary source | Cross-check (file:line / probe) |
|---|---|---|---|---|
| **1** | Intel I226-V and Aquantia AQC113 are NOT hardware-RDMA (RoCE/iWARP) | ✅ **CONFIRMED** | Intel RDMA User Guide: *"The following Intel Ethernet devices support RDMA: Intel Ethernet 810 Series and 820 Series (iWARP and RoCEv2); X722 Series (iWARP only)."* I226-V is not listed. Intel ARK I226-V: *"Use Conditions: PC/Client/Tablet"*; Advanced Technologies lists only IEEE 1588 — no RDMA. I225/I226 datasheet (rev2.6): single-port 2.5 GbE integrated MAC+PHY for *"client systems, server systems and dock configurations"* — no RDMA offload block. Marvell AQC113 product brief + kernel `atlantic` driver: features = EEE, PTP/1588v2, SyncE, IPv4/v6/TCP/UDP checksum offload, LRO, UDP GSO — **no RDMA/RoCE/iWARP**; described as a general-purpose Multi-Gig Ethernet MAC+PHY controller. | `lspci` 0a:00.0 I226-V, 0b:00.0 AQC113; `ibv_devinfo` "No IB devices found" |
| **2** | Soft-RoCE (`rdma_rxe`) emulates RoCEv2 over ANY standard Ethernet NIC without hardware offload — KEY enabler | ✅ **CONFIRMED** (KEY) | `rxe(7)`: *"rdma_rxe kernel module provides a software implementation of the RoCEv2 protocol … RoCEv2 … exists on top of UDP/IPv4 or UDP/IPv6. The InfiniBand (IB) Base Transport Header (BTH) is encapsulated in the UDP packet."* Red Hat RHEL 9 §4.3: *"Soft-RoCE is a software implementation of RDMA over Ethernet (RXE). Use Soft-RoCE on hosts without RoCE host channel adapters (HCA)."* NVIDIA HowTo: *"test RDMA on software over any 3rd party adapters."* `rdma-link(8)`: link type `rxe` = *"Soft RoCE driver"*. rdma-core `Documentation/rxe.md`: `rdma link add rxe_eth0 type rxe netdev eth0`. | `modinfo rdma_rxe` = *"Soft RDMA transport"*; `dpkg` rdma-core 61.0 installed; `rocev2_lite_tx_top.sv:8-10` emits UDP(4791)+BTH — the exact frame rxe terminates |
| **3** | The Q&A's RGMII/GMII-to-RGMII/TEMAC workflow | ❌ **REJECTED — IRRELEVANT** | UG1239 (v1.3) p.45: KCU116 RJ45 is *"SGMII mode only"* via TI DP83867ISRGZ with Soft PCS LVDS (Table 3-12). KCU116 has no RGMII path. | `create_bd_p2_sgmii.tcl:240-241` `PHY_TYPE=SGMII`, `Enable_LVDS=true`; `phy_dp83867.c:84` disables RGMII. Already refuted in `ROCEV2_LITE_IP_ASSESSMENT.md` Claim A. |
| **4** | The Q&A's "ERNIC needs AXI-Stream width converter + CDC FIFO" | ❌ **REJECTED — IRRELEVANT** | We do NOT use AMD ERNIC (PG332). Our custom RoCEv2-lite is already 8→32 widened. PG332's 512-bit RNIC datapath concerns do not apply to a TX-only CSR-fired lite core. | `axis_8to32_pack.sv:1-22` (8→32 packer); `axis_tx_mux.sv:4-5` (32-bit mux → TEMAC). Already covered in `ROCEV2_LITE_IP_ASSESSMENT.md` Claims B/D/E. |
| **5** | "1G TEMAC uses 8-bit AXI-Stream @125 MHz" | ❌ **REFUTED — WRONG** (conflates GMII 8-bit with AXI4-Stream 32-bit) | PG138 *AXI4-Stream Interface*: *"This section describes the specific **32-bit** implementation used by the AXI Ethernet Subsystem to transfer transmit and receive Ethernet frame data."* The 8-bit figure refers to the internal GMII/MII client datapath, NOT the AXI4-Stream user interface. | `axis_tx_mux.sv:4-5,53` "32-bit per PG138"; `rocev2_lite_tx_top.sv:49` 8-bit RoCE TX widened by `axis_8to32_pack` to 32-bit. Already refuted in `ROCEV2_LITE_IP_ASSESSMENT.md` Claim E. |
| **6** | "RoCEv2 works at 1GbE protocol-level but not for throughput; latency test is valid" | ✅ **CONFIRMED** | RoCEv2 = IB transport over UDP/4791 over IPv4 over Ethernet (IB Arch Vol.1 Annex A17; PG332 Core Overview). Neither spec mandates a link speed. PG332's 512-bit / 10G+ posture is an *implementation* choice, not a protocol requirement. `rxe(7)` confirms RoCEv2 is purely a UDP-encapsulated transport — link-speed agnostic. | Our `rocev2_lite_hdr_gen`/`rocev2_lite_axis_pack` emit a valid RoCEv2 frame on any Ethernet. Latency goal = CSR-fire → Soft-RoCE MR-land (measurable on 1GbE); GPUDirect/throughput is not. Aligns with `ROCE_VS_ETHERNET_LATENCY_FEASIBILITY.md` §D. |

---

## 4. Accurate parts to ADOPT

1. **Soft-RoCE (`rxe`) is the host RDMA peer — adopt as the primary host path.** It is the only RDMA peer that matches a 1 GbE RJ45 FPGA with no onboard QSFP/IB HCA and no host hardware RNIC. Bind `rxe0` to `enp10s0`.
2. **RoCEv2 over 1 GbE is protocol-valid; latency is the measurable metric.** A CSR-fire → Soft-RoCE MR-WRITE-land interval is a legitimate RDMA latency probe at 1 GbE.
3. **No hardware RNIC is a non-blocker, not a blocker.** The absence of Mellanox/Chelsio/intel-810 is exactly the scenario `rxe` was built for (Red Hat: *"Use Soft-RoCE on hosts without RoCE HCAs"*).
4. **Custom RoCEv2-lite over the AXI Ethernet MAC is the correct FPGA path** (re-affirmed; FPGA-side already proven in `ROCEV2_LITE_IP_ASSESSMENT.md`). RoCEv2-lite rides above the MAC via AXI4-Stream; the MAC is agnostic to the UDP/4791 payload.

## 5. Irrelevant / WRONG parts to REJECT

1. **RGMII/GMII-to-RGMII workflow (claim 3)** — KCU116 is SGMII-only (UG1239). Reject.
2. **ERNIC width-converter + CDC-FIFO guidance (claim 4)** — we use custom RoCEv2-lite, not ERNIC; already 8→32 widened. Reject as not applicable (the CDC concern itself is valid in general and already tracked as the P3 `axis_tx_mux` clock-domain gap — see `ROCEV2_LITE_IP_ASSESSMENT.md` §5.3).
3. **"1G TEMAC uses 8-bit AXI-Stream" (claim 5)** — factually wrong; PG138 TEMAC AXIS is **32-bit**. The 8-bit number conflates the GMII client datapath with the AXI4-Stream user interface. Reject the premise; the "no bottleneck at 1 G" conclusion survives but for 32-bit reasons (32-bit @125 MHz = 4 Gb/s internal ≫ 1 Gb/s line).
4. **Any implied need for a hardware RNIC / ConnectX / GPUDirect class throughput on this track** — out of scope for `KCU116_ETH_RTL` (per `ROCE_VS_ETHERNET_LATENCY_FEASIBILITY.md` §B).

---

## 6. Amended Host-Side Build / Test / Latency Plan

### 6.1 Host Soft-RoCE setup (to run when P3 host-side is cleared — NOT run this pass)

```bash
# 1. Confirm the KCU116-facing link is up (already true: enp10s0 UP).
ip -br link show enp10s0

# 2. Load the Soft-RoCE module (in-tree; depends on ib_core/ib_uverbs/udp_tunnel).
sudo modprobe rdma_rxe

# 3. Bind an rxe device to the KCU116-facing interface (enp10s0 = Intel I226-V,
#    the port cabled to the FPGA DP83867 RJ45 @ 192.168.10.1 <-> 192.168.10.50).
sudo rdma link add rxe0 type rxe netdev enp10s0

# 4. Verify.
rdma link show          # expect: link rxe0/1 state ACTIVE physical_state LINK_UP netdev enp10s0
ibv_devinfo             # expect: hca_id rxe0 ... transport: InfiniBand (0)
ibv_devices             # expect: rxe0 <node GUID>

# 5. (Optional) Soft-iWARP peer siw is also available (rdma link add siw0 type siw netdev enp10s0)
#    but the design target is RoCEv2/UDP-4791, so use rxe, not siw.
```

**Coordination note:** before running step 2–3, confirm the in-flight P3 host agent is not already configuring `rxe` — avoid double-bind. This pass observed `rdma_rxe` NOT loaded and no `rxe` link, so no conflict exists as of this writing.

### 6.2 What is VALID on 1 GbE (adopt as pass criteria)

- ✅ **RoCEv2 protocol correctness:** FPGA emits Eth+IPv4+UDP(4791)+BTH+RETH+payload+ICRC; host `rxe` terminates the RDMA WRITE in a registered MR.
- ✅ **MR-WRITE-land gate:** sideband TCP `:9401` for QP RTR/RTS exchange → CSR fire → ≥1 UDP/4791 frame on wire (`tcpdump -i enp10s0 udp port 4791`) → `rxe_fpga_recv` reports `WRITE #1 DETECTED` / `RESULT=PASS`.
- ✅ **Fire→land latency (sub-ms to few-ms):** timestamp CSR-fire (FPGA GPIO/software) and MR-land (host poll), report µs. Reuse the AXKU15 methodology (transcript `ed105dda…`).
- ✅ **ROI size sweep** from 64 B upward (CSR payload, ≤256 B/fire typical; multi-seg or host `rxe` baseline for larger ROI).

### 6.3 What is NOT valid on 1 GbE (explicitly out of scope)

- ❌ **GPUDirect RDMA / `nvidia-peermem`** throughput to a host GPU — no hardware RNIC, no P2P DMA, 1 GbE caps wire rate.
- ❌ **Line-rate RNIC throughput** — Soft-RoCE is host-CPU software; it will not hit hardware-RNIC class bandwidth.
- ❌ **Zero-copy host offload** — `rxe` does CPU copy; the latency win vs lwIP comes from bypassing MicroBlaze/pbuf on the *fire* TX path, not from host-side zero-copy.
- ❌ **ERNIC / QSFP / CMAC / MIG DDR** on this track (per plan `kcu116_mb_rocev2_87d8bee8.plan.md`).

### 6.4 Latency-vs-ROI expectations (amended)

| Layer | Path A (ping/UDP via lwIP) | Path B (RoCEv2-lite → Soft-RoCE) | Valid on 1GbE? |
|---|---|---|---|
| PHY SERDES / Soft PCS | ~µs | ~µs | yes (both) |
| MAC / DMA / AXIS | ~µs–10s µs | ~µs (HW FSM TX; RX still host NIC) | yes |
| FPGA CPU / lwIP | **Dominant** (AXKU15 ~145 µs of ~161 µs UDP-echo) | **Bypassed on fire TX** (CSR/HW FSM) | yes |
| Host stack | ICMP/UDP sockets | Soft-RoCE `rxe` (CPU) + MR poll | yes (CPU-bound, not HW offload) |
| Throughput class | n/a | ❌ not GPUDirect / not line-rate | **no** |

**Expected ROI:** Path B fire→land latency should beat Path A lwIP RTT (MicroBlaze pbuf/checksum removed from the measured interval) but will NOT approach ConnectX/`peermem` class. This is the correct, honest expectation for a 1 GbE Soft-RoCE peer.

### 6.5 Gated execution order (unchanged gates, host side now concretized)

1. **(blocked)** P2 ping **stable** PASS (≥10/10 sustained) — current state is intermittent PCS RX-sync (`P2_SGMII_SILICON_STATUS.md`). Do NOT start host `rxe` bench until link is stable.
2. **(host prep, no JTAG contention)** Install/verify `rdma-core` (done) + `modprobe rdma_rxe` + `rdma link add rxe0 type rxe netdev enp10s0` + `ibv_devinfo` shows `rxe0`.
3. **(P3 FPGA)** Reconcile `axis_tx_mux` CDC (§5.3 of IP assessment) → BD-integrate `rocev2_lite` → build P3 bit.
4. **(P3 land)** Port AXKU15 `:9401` sideband + `rxe_fpga_recv` → CSR fire → UDP/4791 on wire → MR WRITE detected.
5. **(P4)** Fire→land ROI sweep from 64 B; reuse AXKU15 `run_rocev2_roi_latency_silicon.sh` / `plot_rocev2lite_latency_roi.py` (retarget bit/ELF).

---

## 7. Source Citations

**Primary sources (web):**
- PG138 AXI 1G/2.5G Ethernet Subsystem — *AXI4-Stream Interface*: https://docs.amd.com/r/en-US/pg138-axi-ethernet/AXI4-Stream-Interface — *"the specific **32-bit** implementation used by the AXI Ethernet Subsystem"* (refutes claim 5).
- `rxe(7)` Linux man page — https://man7.org/linux/man-pages/man7/rxe.7.html — *"rdma_rxe kernel module provides a software implementation of the RoCEv2 protocol … exists on top of UDP/IPv4 or UDP/IPv6. The InfiniBand (IB) Base Transport Header (BTH) is encapsulated in the UDP packet."* (confirms claim 2 + central question).
- `rdma-link(8)` Linux man page — https://www.man7.org/linux/man-pages/man8/rdma-link.8.html — `rdma link add NAME type rxe netdev NETDEV`; *"rxe - Soft RoCE driver"*.
- rdma-core `Documentation/rxe.md` — https://github.com/linux-rdma/rdma-core/blob/master/Documentation/rxe.md — `rdma link add rxe_eth0 type rxe netdev eth0`.
- Red Hat RHEL 9 *Configuring RoCE* §4.3 — https://docs.redhat.com/en/documentation/red_hat_enterprise_linux/9/html/configuring_infiniband_and_rdma_networks/configuring-roce_configuring-infiniband-and-rdma-networks — *"Soft-RoCE … Use Soft-RoCE on hosts without RoCE host channel adapters (HCA)."*
- NVIDIA Enterprise Support *HowTo Configure Soft-RoCE* — https://enterprise-support.nvidia.com/s/article/howto-configure-soft-roce — *"test RDMA on software over any 3rd party adapters."*
- Intel RDMA User Guide (ID:705831) — https://edc.intel.com/content/www/us/en/design/products/ethernet/adapters-and-devices-user-guide/remote-direct-memory-access-rdma/ — *"Intel Ethernet 810 Series and 820 Series (iWARP and RoCEv2); X722 Series (iWARP only)"* — I226-V not listed (confirms claim 1).
- Intel ARK I226-V specifications — https://www.intel.com/content/www/us/en/products/sku/210599/intel-ethernet-controller-i226v/specifications.html — *"Use Conditions: PC/Client/Tablet"*; no RDMA in Advanced Technologies.
- Intel I225/I226 Datasheet rev2.6 — single-port 2.5 GbE integrated MAC+PHY; no RDMA offload block.
- Marvell AQC113 product brief / Linux `atlantic` driver — https://docs.kernel.org/6.10/networking/device_drivers/ethernet/aquantia/atlantic.html — features: EEE, PTP/1588v2, SyncE, checksum offload, LRO, UDP GSO; **no RDMA** (confirms claim 1).
- UG1239 (v1.3) KCU116 Eval Board UG p.45 — KCU116 RJ45 = SGMII-only via DP83867 (rejects claim 3). Local: `/home/teink/Downloads/ug1239-kcu116-eval-bd.pdf`.
- PG332 ERNIC Core Overview — RoCEv2 = IB transport over UDP/4791, no link-speed mandate (confirms claim 6).

**Our design files (worktree `/media/teink/7B60CECA750C6248/MartriQ-FPGA.worktrees/kcu116`):**
- `KCU116_ETH_RTL/hdl/rocev2_lite/rocev2_lite_tx_top.sv:8-10,49` — TX-only RDMA WRITE_ONLY; 8-bit AXIS; frame = Eth|IPv4|UDP(4791)|BTH|RETH|payload|ICRC.
- `KCU116_ETH_RTL/hdl/rocev2_lite/axis_8to32_pack.sv:1-22` — 8→32-bit packer, LSB-first PG138 TX-client convention.
- `KCU116_ETH_RTL/hdl/rocev2_lite/axis_tx_mux.sv:4-5,53` — 32-bit 2:1 mux → TEMAC `s_axis_txd` (32-bit per PG138).
- `KCU116_ETH_RTL/scripts/create_bd_p2_sgmii.tcl:240-241` — `PHY_TYPE=SGMII`, `Enable_LVDS=true`.
- `KCU116_ETH_RTL/firmware/src/p2/phy_dp83867.c:84` — disables RGMII (SGMII board).
- `KCU116_ETH_RTL/docs/ROCEV2_LITE_IP_ASSESSMENT.md` — FPGA-side claims A–H (companion assessment).
- `KCU116_ETH_RTL/docs/ROCE_VS_ETHERNET_LATENCY_FEASIBILITY.md` — feasibility + gated plan (§B/D/F).

**Plan + transcripts:**
- Plan: `/home/teink/.cursor/plans/kcu116_mb_rocev2_87d8bee8.plan.md` (P1→P4).
- AXKU15 RoCEv2-lite methodology transcript: `ed105dda-41a5-41f3-9636-e4b3ae36e3b9` (`:9401` sideband, `rxe_fpga_recv`, MR-write detection, latency pass criteria).

**Claims that could NOT be fully verified:** None. All six claims were verified against primary sources and the live host. The *silicon* proof that KCU116 RJ45 carries RoCEv2 end-to-end (CSR fire → `rxe` MR-land) remains pending P3 (not in scope of this read-only pass; gated on stable P2 ping).
