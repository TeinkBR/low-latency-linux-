# AXKU15 RoCEv2-lite — Round-3 Latency Optimization Research (NEW methods)

**Date:** 2026-07-22
**Author:** Low-latency FPGA networking research (read-only subagent, round 3)
**Scope:** NEW latency methods BEYOND round-1 (fabric/firmware/host/academic/MB-V) and round-2 (R1-R15) and the on-silicon-tested variants (A, B, F, host, J, C, AB, JC).
Read-only: no JTAG, no on-silicon tests, no power-cycle, no git commit. Does not hinder other agents.

## Current champions (baseline to beat)

- **Wire champion (J, jumbo 8900B):** wire_total = 152,538 us @ 18.9 MB full frame. Jumbo-revised floor ~152,000 us. **J is at ~100.3% of the jumbo floor — wire_total is NEAR-OPTIMAL. Remaining wire headroom <1% (sub-millisecond). Further wire optimization has DIMINISHING RETURNS.**
- **Oneway champion (C, MB 200 MHz):** observed_oneway = 235 us @ 18.9 MB. Dominated by firmware arm/fire setup + host-side NAPI softirq stamping. Headroom ~100-200 us.
- **Small-ROI (8B, 32B):** single-frame, no wire_total. Dominated by per-FIRE setup overhead. **This is where the biggest RELATIVE gap remains.**
- **MicroBlaze MUST stay** (classic, not V — fmax higher on XCKU15P). Syndrome-extraction preserved.

## Honest headroom assessment

- **wire_total:** NEAR-FLOOR. J (152,538 us) is ~100.3% of the jumbo floor (~152,000 us). Remaining headroom is <1% (sub-ms) and is dominated by irreducible RGMII PHY transit + framing constants. **Do NOT expect meaningful wire_total gains in round 3.** Focus research where real headroom remains.
- **observed_oneway (235 us):** ~100-200 us headroom. Dominated by (a) MicroBlaze arm/fire setup (CSR writes + payload load + polls), (b) host NAPI softirq wake. Round-3 targets these.
- **Small-ROI (8B-128KB):** biggest relative gap. A 32B ROI sends 1 frame but pays the FULL per-FIRE setup overhead. Collapsing setup toward sub-us is the lever.
- **Host-side:** ~100-800 us bounded headroom (per round-1 host doc). Round-3 finds NEW knobs not in O1-O12.

## Already-explored (DO NOT duplicate)

- Round-1: fabric (A,B,C,L,G,D,E,J,F,K,M,H,I,N), firmware (1-15), host (O1-O12), academic (1-15), MB-V (SKIP).
- Round-2 (R1-R15): R1 TEMAC JUM bit (=J), R2 DMA S2MM burst/width/coalesce, R3 inline-data <=64B, R4 cut-through packer, R5 C_FREQ (=C), R6 TX buffer 16K, R7 interconnect priority, R8 TXCSUM=2 lwIP, R9 DMA IRQ coalesce, R10 ILA audit, R11 PSN (NO-GO), R12 Qbu preemption (NO-GO), R13 CDC FIFO depth, R14 pblocks, R15 per-PCB lwIP.
- On-silicon tested: A (125MHz), B (1440B chunk), F (printf gate+ELF opts), host (kernel tune), J (jumbo), C (MB 200MHz), AB (combined), JC (jumbo+200MHz).

## RTL/BD facts verified this round

- `rocev2_lite_doorbell_fsm.sv`: 6-state FSM (S_IDLE->S_SEED->S_WAIT_IDLE->S_FIRE->S_WAIT_FRAME->S_DONE). `fire_burst` is a 1-cycle pulse from DB_CONTROL[0] CSR write. **No hardware trigger input exists** — the FSM only fires on the MicroBlaze CSR write. Payload REUSED (no DMA read master). Advances `run_addr` by `chunk_size_latch` per chunk. Fires ONE burst of N chunks of ONE ROI (no multi-ROI batching).
- `rocev2_lite_csr.sv`: Doorbell regs 0x11-0x19 (7 separate CSR words: total_length, chunk_size, chunk_count, base_addr_lo, base_addr_hi, base_psn, DB_CONTROL). Payload RAM `pay_ram[0:255]` written one byte at a time (PAY_WR_DATA + PAY_WR_ADDR[8]=wr_en). `db_fire_burst` is a 1-cycle pulse on DB_CONTROL[0] write.
- `create_bd_rocev2_lite.tcl:168-169`: `C_USE_INTERRUPT {1}` (standard, NOT low-latency mode 2), `C_FREQ {100000000}`. **C_USE_BRANCH_TARGET_CACHE, C_USE_PCMP_INSTR, C_USE_REORDER_INSTR, C_USE_FPU NOT SET** (all defaults). MicroBlaze boots from LMB but ALL app code/data is in AXI BRAM @ 0x50 (per firmware doc lscript.ld:39-44), NOT LMB.

## Summary table (ranked; 1 = highest impact/effort)

| Rank | NEW method | Domain | Expected gain | Effort | Marginal (<100us)? |
|---|---|---|---|---|---|
| R16 | Pre-armed doorbell (HW auto-fire on trigger) | RTL+BD | -50 to -150 us observed_oneway + small-ROI setup | RTL (med) | No |
| R17 | Bare-metal doorbell (raw Eth FIRE frame, bypass lwIP) | RTL+FW | -100 to -300 us observed_oneway | RTL+FW (med-high) | No |
| R18 | MicroBlaze C_USE_INTERRUPT=2 (low-latency vectored IRQ) | BD+FW | -20 to -80 us ISR entry | BD+FW (low) | Borderline |
| R19 | MicroBlaze C_USE_BRANCH_TARGET_CACHE=1 | BD | -10 to -50 us branch penalty | BD (1-line) | Yes (marginal) |
| R20 | Doorbell multi-ROI batching/coalescing (N ROIs/FIRE) | RTL+FW | -50 to -500 us small-ROI bursts | RTL+FW (med) | No (small-ROI) |
| R21 | MicroBlaze hot-path in LMB (not AXI BRAM) | BD+LD | -30 to -100 us fetch latency | BD+LD (med-high) | Borderline |
| R22 | Per-epoll context busy poll (EPIOCSPARAMS, 2024) | Host | -20 to -100 us host softirq | Host (low) | Borderline |
| R23 | Zero-copy payload from DDR (AXI-MM read master on RoCE) | RTL+BD | -50 to -100 us payload load (bulk) | RTL+BD (high) | No (bulk) |
| R24 | Linux CONFIG_HZ_1000 (timer tick 4ms->1ms) | Host | -1 to -40 us host jitter | Host (med, reboot) | Yes (marginal) |
| R25 | RFS + ntuple flow steering to CPU 30 | Host | -10 to -50 us cache warmth | Host (low) | Yes (marginal) |
| R26 | recvmmsg + MSG_DONTWAIT (CQ-harness batching) | Host | -10 to -50 us syscall | Harness (low) | Yes (CQ-only) |
| R27 | CSR doorbell descriptor compaction (7 writes -> 2-4) | RTL+FW | -10 to -30 us setup | RTL+FW (med) | Yes (marginal) |
| R28 | Fixed-size frame slotting (deterministic TEMAC S&F) | RTL | determinism, ~0 us median | RTL (med) | Yes (determinism) |
| R29 | PREEMPT_RT + busy poll (2023 kernel commit) | Host | -10 to -50 us preemption jitter | Host (high, kernel) | Yes (marginal) |
| R30 | CTAO-LST blue-rdma reference arch (open-source BSV TX-only RoCEv2) | Research | pattern reference (future) | Research only | n/a |

> **Headline:** wire_total is NEAR-FLOOR (J at ~100.3% of jumbo floor) — round 3 finds NO meaningful wire_total gains. The real headroom is in (a) **observed_oneway < 235 us** (R16/R17/R18/R19/R21/R22) and (b) **small-ROI per-FIRE setup** (R16/R20/R23/R27). The single highest-impact NEW lever is **R16 (pre-armed doorbell)** — it removes the MicroBlaze FIRE write from the critical path entirely, validated by the 2025 CTAO-LST HEP paper which implements "a dedicated FSM in hardware to ensure low-latency control" for time-critical operations. The cheapest NEW levers are R18/R19 (MicroBlaze low-latency IRQ + branch target cache — both one-line BD edits, NOT covered in rounds 1-2). Host-side R22 (per-epoll busy poll, 2024 kernel) is the best NEW host knob.

---


## R16 — Pre-armed doorbell (HW auto-fire on trigger)

- **Domain:** RTL doorbell FSM + BD (architectural).
- **Source:** CTAO-LST 2025 paper (arXiv:2509.02285, IEEE TNS 2025, DOI:10.1109/TNS.2025.3599615) — "For time-critical operations, such as memory address management and target IP reconfiguration, a dedicated Finite State Machine (FSM) is implemented in hardware to ensure low-latency control and response." ATLAS FELIX L0A-triggered fixed-latency forwarding (arXiv:1806.10667, academic #10). `rocev2_lite_doorbell_fsm.sv` (current FSM fires ONLY on `fire_burst` CSR write — no HW trigger input exists).
- **Mechanism:** The current doorbell FSM (S_IDLE) waits for `fire_burst` — a 1-cycle pulse generated when MicroBlaze writes DB_CONTROL[0]=1. The full per-FIRE chain is: host FIRE cmd (lwIP TCP) -> MicroBlaze lwIP RX parse -> `roce_do_fire` -> 7 doorbell CSR writes + payload load + `roce_wait_tx_dma_idle` poll -> DB_CONTROL[0] FIRE write -> `fire_burst` pulse -> FSM. A pre-armed doorbell adds a new CSR "ARM" state: MicroBlaze programs the descriptor (chunk_size/count/base_addr/psn) ONCE at sideband-setup time, then writes DB_CONTROL[2]=1 (ARM). The FSM enters S_ARMED and waits for a HARDWARE trigger input (e.g. a `syndrome_ready` pulse from the syndrome-extraction pipeline, or a camera VSYNC, or an external GPIO). On the trigger edge, the FSM auto-fires WITHOUT any MicroBlaze CSR write. This removes the entire MicroBlaze arm/fire path (CSR writes + poll + lwIP round-trip) from the critical path for every fire after the first. The trigger is a single new RTL input port on the FSM.
- **Expected improvement:** -50 to -150 us off observed_oneway (removes the 7 CSR writes + DMA-idle poll + lwIP FIRE-cmd round-trip from each fire after the first arm). For small-ROI bursts (e.g. 32 ROIs of 32B each), the per-ROI setup collapses to a single trigger edge (~1 cycle) instead of ~50-100 us of MicroBlaze setup each. For the 18.9 MB bulk frame: ~0 (the bulk is one burst, already armed). Honest caveat: the FIRST arm still pays the full setup; the win is on REPEAT fires and small-ROI bursts.
- **Implementation effort:** RTL (med) — add S_ARMED state to `rocev2_lite_doorbell_fsm.sv`, add a `hw_trigger` input port, add DB_CONTROL[2]=ARM decode in `rocev2_lite_csr.sv`. BD — wire the trigger source (syndrome_ready / GPIO / VSYNC) to the new port. Firmware — write the descriptor + ARM once at setup, then just wait for triggers (or let the HW auto-fire). Re-synth + impl + bitgen.
- **Risk to MicroBlaze/syndrome:** Low-Med. The ARM state must not collide with an in-flight burst (gate: only arm when S_IDLE). The trigger source must be glitch-free (synchronize across clock domains if the trigger is on a different clock). Syndrome-extraction BENEFITS (the syndrome_ready signal becomes the trigger, removing MicroBlaze from the syndrome->network path — exactly the streaming-decoder fixed-delay pattern, academic #9). MicroBlaze stays (it programs the descriptor and arms; it just doesn't fire per-ROI).
- **Rank:** 1 (highest impact for observed_oneway + small-ROI; validated by 2025 HEP paper; medium effort).
- **Additive to J/C?** YES — orthogonal (J is wire, C is MB clock, R16 is the fire-trigger path). Stacks on top of JC.

## R17 — Bare-metal doorbell (raw Ethernet FIRE frame, bypass lwIP)

- **Domain:** RTL RX parser + firmware (architectural).
- **Source:** CTAO-LST 2025 paper (arXiv:2509.02285) — connection management via "reliable register-access capability of the SURF/ROGUE network framework" (software CM, but data path is HW); blue-rdma open-source BSV (https://github.com/datenlord/blue-rdma). Current AXKU15 flow: host FIRE cmd over lwIP TCP sideband (port 9401) -> MicroBlaze lwIP RX parse -> `roce_do_fire`.
- **Mechanism:** The FIRE command currently travels host -> lwIP TCP (full stack: ARP/IP/TCP parse, checksum verify, pbuf alloc, TCP state machine) -> MicroBlaze `roce_do_fire`. lwIP processing on a 100-200 MHz MicroBlaze costs hundreds of us per FIRE. A bare-metal doorbell adds a SMALL raw-Ethernet RX parser (custom ethertype, e.g. 0x88B6) on the TEMAC m_axis_rxd path that recognizes a 16-B FIRE frame and directly asserts the doorbell `fire_burst` (or arms R16). This bypasses lwIP entirely for the FIRE path. The sideband TCP channel can remain for setup/telemetry (one-shot, not per-FIRE). The raw parser is ~50 lines of RTL (ethertype match + opcode + descriptor extract -> CSR write -> fire).
- **Expected improvement:** -100 to -300 us off observed_oneway (removes lwIP TCP RX parse + pbuf + checksum + TCP state from the FIRE path). The host sends a 16-B raw Ethernet frame instead of a TCP segment; the FPGA parses it in ~10 cycles of RTL instead of ~hundreds of us of MicroBlaze lwIP. This is the single biggest observed_oneway lever IF the host can send raw frames (requires root + raw socket or AF_PACKET).
- **Implementation effort:** RTL+FW (med-high) — add a raw-Ethernet RX parser on TEMAC m_axis_rxd (before the DMA S2MM), add a mux so the parser can write the doorbell CSR + assert fire. Firmware — add a host-side raw-socket FIRE sender (or keep lwIP for setup + add a raw path for FIRE). BD — the TEMAC m_axis_rxd is currently DMA'd to DDR; a tap before the DMA is needed (or a second TEMAC AXI-S tap). Re-synth + impl + bitgen. Host harness — add a raw-socket FIRE sender (`socket(AF_PACKET, SOCK_RAW, ...)`).
- **Risk to MicroBlaze/syndrome:** Med-High. The raw parser must NOT steal frames from the DMA S2MM (syndrome RX) path — gate by ethertype (only 0x88B6 FIRE frames go to the parser; all else to DMA). lwIP must still get ARP/ICMP/TCP (so the sideband setup still works). A bug in the ethertype mux could starve lwIP or the syndrome path. Must verify the host raw frame does not collide with RoCE TX (4791) frames. Syndrome-extraction unaffected (separate RX path).
- **Rank:** 2 (biggest observed_oneway lever; med-high effort; architectural change).
- **Additive to J/C?** YES — orthogonal (J is wire, C is MB clock, R17 is the FIRE-delivery path). Pairs with R16 (R17 delivers the arm, R16 auto-fires on HW trigger; or R17 delivers FIRE directly).

## R18 — MicroBlaze C_USE_INTERRUPT=2 (low-latency vectored interrupt)

- **Domain:** MicroBlaze config (BD one-line) + firmware ISR attribute.
- **Source:** UG984 2026.1 "MicroBlaze Core Configurability" (https://docs.amd.com/r/en-US/ug984-vivado-microblaze-ref/MicroBlaze-Core-Configurability) — `C_USE_INTERRUPT 0=No interrupt 1=Standard interrupt 2=Low-latency interrupt`; UG984 "Latency" (https://docs.amd.com/r/en-US/ug984-vivado-microblaze-ref/Latency) — "With low-latency vectored interrupt mode, the time to enter the ISR is significantly reduced, because the interrupt vector for each individual interrupt is directly supplied by the Interrupt Controller. With compiler support for fast interrupts, there is no need for a common ISR at all." GCC MicroBlaze function attributes (https://runebook.dev/en/docs/gcc/microblaze-function-attributes) — `fast_interrupt` attribute: minimal context save/restore, `rtid` return. Current BD `create_bd_rocev2_lite.tcl:168` sets `C_USE_INTERRUPT {1}` (standard).
- **Mechanism:** Standard interrupt mode (C_USE_INTERRUPT=1) routes all interrupts through a common ISR dispatcher (the MicroBlaze jumps to a vector at 0x10, the dispatcher reads the INTC IVR, then calls the handler). This adds ~10-20 cycles of dispatch overhead per IRQ. Low-latency mode (C_USE_INTERRUPT=2) has the INTC directly supply the per-IRQ vector, so MicroBlaze jumps STRAIGHT to the handler — no common dispatcher. Combined with the GCC `fast_interrupt` function attribute on the handler (minimal register save/restore), the ISR entry latency drops from ~20-30 cycles to ~5-10 cycles. The doorbell-done IRQ (DB_STATUS) and the DMA TX/RX IRQs benefit. At 200 MHz (variant C), 10 cycles = 50 us; saving 15 cycles = 75 us per IRQ entry.
- **Expected improvement:** -20 to -80 us off observed_oneway (per doorbell-done IRQ entry; the residual setup path polls DB_STATUS, and the done IRQ fires once per burst). Borderline marginal for the 18.9 MB single-burst case (1 IRQ), but meaningful for small-ROI bursts (1 IRQ per ROI). Honest caveat: the doorbell path is POLL-based (`roce_db_poll_done`), not IRQ-based, in the current firmware — so R18 only helps if the firmware is changed to IRQ-driven done detection. If kept poll-based, R18 is ~0. Flag: the win depends on switching done-detection from poll to IRQ.
- **Implementation effort:** BD (1-line: `CONFIG.C_USE_INTERRUPT {2}`) + firmware (add `__attribute__((fast_interrupt))` to the doorbell-done + DMA ISR handlers; switch `roce_db_poll_done` to `roce_db_wait_irq` if going IRQ-driven). Bitstream + ELF. Low-medium.
- **Risk to MicroBlaze/syndrome:** Low-Med. Low-latency mode requires the INTC to be configured for vectored mode (the AXI INTC IP supports it). The `fast_interrupt` attribute saves fewer registers — the handler must be simple (no deep call chains). If the DMA S2MM (syndrome RX) handler uses `fast_interrupt`, verify it still drains the BD ring correctly. Syndrome-extraction unaffected (separate path).
- **Rank:** 3 (cheap BD edit; NEW param not in rounds 1-2; borderline marginal unless paired with IRQ-driven done).
- **Additive to J/C?** YES — orthogonal (J is wire, C is MB clock, R18 is IRQ entry). Stacks on C.

## R19 — MicroBlaze C_USE_BRANCH_TARGET_CACHE=1 (eliminate branch penalty)

- **Domain:** MicroBlaze config (BD one-line).
- **Source:** UG984 2026.1 "Branch Target Cache" (https://docs.amd.com/r/en-US/ug984-vivado-microblaze-ref/Branch-Target-Cache) — "With the BTC enabled, a correctly predicted immediate branch or return instruction incurs no overhead." `C_USE_BRANCH_TARGET_CACHE 0,1 default 0`; `C_BRANCH_TARGET_CACHE_SIZE 0-7` (0=default, 5=512 entries = 1 BRAM). Current BD does NOT set it (default 0 = disabled).
- **Mechanism:** MicroBlaze has a 5-stage (or 8-stage) pipeline. Without a branch target cache, every taken branch/return incurs a pipeline bubble (~2-3 cycles). The hot path (`roce_do_fire`, `roce_doorbell_burst`, `roce_wait_tx_dma_idle`, `roce_db_poll_done`) is branch-HEAVY (poll loops with branch-on-status, CSR write loops with branch-on-count). At 200 MHz, 2 cycles = 10 us per branch; a poll loop of 50 iterations with 2-cycle branch penalty = 100 us of branch overhead. The BTC makes correctly predicted branches/returns incur ZERO overhead. The default 512-entry BTC (1 BRAM) covers the hot-path loop bodies easily.
- **Expected improvement:** -10 to -50 us off observed_oneway (branch penalty elimination on the poll loops + CSR write sequences). Marginal (<100 us) but CHEAP (one-line BD edit, 1 BRAM). Honest caveat: the gain is speculative on the exact branch count in the hot path; needs a code audit of `roce_do_fire` to count branches. The direction is well-evidenced (UG984: "no overhead" for predicted branches).
- **Implementation effort:** BD (1-line: `CONFIG.C_USE_BRANCH_TARGET_CACHE {1}` + `CONFIG.C_BRANCH_TARGET_CACHE_SIZE {5}` for 512 entries). Bitstream. Low. Verify timing closure (1 BRAM added; the v2_mux2 WNS=1.770 ns has margin).
- **Risk to MicroBlaze/syndrome:** Low. The BTC uses 1 BRAM (verify BRAM budget). BTC must be cleared periodically if `C_FAULT_TOLERANT` (not set here). Syndrome-extraction unaffected.
- **Rank:** 4 (cheapest NEW lever; marginal but free; NEW param not in rounds 1-2).
- **Additive to J/C?** YES — orthogonal (J is wire, C is MB clock, R19 is branch prediction). Stacks on C.

## R20 — Doorbell multi-ROI batching/coalescing (N ROIs per FIRE)

- **Domain:** RTL doorbell FSM + firmware (CSR descriptor extension).
- **Source:** Mellanox TX MPWQE (academic #8, netdevconf slides); RecoNIC batch-read (arXiv:2312.06207); CTAO-LST 2025 (arXiv:2509.02285) event-fragment batching. Current `rocev2_lite_doorbell_fsm.sv` fires ONE burst of N chunks of ONE ROI (single base_addr, single chunk_size, advancing run_addr). No multi-ROI descriptor exists.
- **Mechanism:** For small-ROI bursts (e.g. 32 ROIs of 8-32B each, the syndrome-extraction regime), the current path fires 32 separate doorbells = 32 x (7 CSR writes + payload load + FIRE + poll) = 32 x ~50-100 us = 1.6-3.2 ms of setup. A multi-ROI descriptor extends the doorbell CSR to an array: {n_rois, roi[0].base_addr, roi[0].len, roi[0].psn, roi[1].base_addr, ...} stored in a small BRAM (or DDR). One FIRE walks all N ROIs, emitting N independent Ethernet frames (each with its own BTH/RETH/ICRC), incrementing PSN per ROI. This collapses 32 doorbells into 1. Distinct from R3 (inline data for ONE ROI) and academic #8 (MPWQE concept) — the NEW contribution is the concrete N-ROI descriptor + FSM walk for this CSR map.
- **Expected improvement:** -50 to -500 us off small-ROI bursts (collapses N doorbell setups into 1). For 32 x 32B ROIs: 32 x ~75 us -> 1 x ~75 us + 31 x ~1 us (FSM walk) = ~106 us instead of ~2400 us = -95% setup. For the 18.9 MB bulk: ~0 (one ROI, one burst). This is the biggest small-ROI lever.
- **Implementation effort:** RTL (med) — extend `rocev2_lite_doorbell_fsm.sv` with an ROI array (BRAM-backed), add a `roi_idx` counter, emit a frame_end + re-seed PSN + reload header per ROI. Extend `rocev2_lite_csr.sv` with a ROI-descriptor BRAM write port. Firmware — write the ROI array at setup, fire once. BD — no change (CSR window extension). Re-synth + impl + bitgen.
- **Risk to MicroBlaze/syndrome:** Med. The FSM complexity grows (nested loop: ROI x chunk). The PSN must increment per frame across ROIs (rxe ordering). ICRC must re-fold per frame. Verify against rxe in simulation. Syndrome-extraction BENEFITS (batch N syndrome ROIs in one fire — exactly the high-rate small-frame regime academic #8 targets). MicroBlaze stays (programs the array + fires once).
- **Rank:** 5 (biggest small-ROI lever; medium effort; concrete N-ROI batching).
- **Additive to J/C?** YES — orthogonal (J is wire, C is MB clock, R20 is the multi-ROI descriptor). Pairs with R16 (pre-armed + multi-ROI = auto-fire N ROIs on one trigger).


## R21 — MicroBlaze hot-path in LMB (not AXI BRAM)

- **Domain:** BD memory architecture + linker script.
- **Source:** UG984 2026.1 "Memory Architecture" (https://docs.amd.com/r/en-US/ug984-vivado-microblaze-ref/Memory-Architecture) — "MicroBlaze has a single cycle latency for accesses to local memory (LMB) and for cache read hits... AXI access latency is typically significantly higher than the single-cycle performance of the LMB." JBLopen "MicroBlaze Benchmarks — Memory Bandwidth & Latency" (https://www.jblopen.com/microblaze-benchmarks-part-2-memory-bandwidth-latency/) — AXI BRAM via peripheral port: once working set > L1 cache (16 KiB), access latency goes to ~64 cycles, bandwidth drops to 24 MiB/s. Current firmware doc: ALL code/data in single 512 KB BRAM @ 0x50 via `axi_bram_ctrl` (AXI), icache 8 KB. MicroBlaze boots from LMB but app code is NOT in LMB.
- **Mechanism:** The 8 KB icache covers the hot path (roce_do_fire, doorbell burst, poll loops) IF it fits. But the full ELF text is 115 KB (firmware doc) — far larger than 8 KB. The hot-path functions (roce_do_fire, roce_doorbell_burst, roce_load_payload, roce_wait_tx_dma_idle, roce_db_poll_done) are likely ~2-4 KB and fit in icache, BUT icache misses (on first run or eviction by lwIP code) fetch from AXI BRAM at ~10-20 cycles/word (AXI interconnect + arbitration) vs LMB's 1 cycle/word. Moving the CRITICAL hot-path functions (roce_do_fire + callees) into an LMB-coupled BRAM region (separate from the 512 KB AXI BRAM) gives single-cycle instruction fetch for the hot path, eliminating icache-miss stalls. The JBLopen benchmark shows AXI BRAM latency can hit ~64 cycles when the working set exceeds the cache — this is the risk the current 8 KB icache faces against 115 KB of text.
- **Expected improvement:** -30 to -100 us off observed_oneway (eliminates icache-miss AXI-BRAM-fetch stalls on the hot path). Borderline marginal; the win depends on how often the hot path icache-misses (which needs an ILA/profile). Honest caveat: if the hot path already fits in the 8 KB icache and stays resident, R21 is ~0. The win is real only if lwIP code evicts the hot path.
- **Implementation effort:** BD+LD (med-high) — add a second BRAM coupled via LMB (ILMB) for the hot-path functions; edit `lscript.ld` to place `.text.roce_hot` into the LMB region (e.g. 0x0-0x3FFF, 16 KB); add `__attribute__((section(".roce_hot")))` to `roce_do_fire` + callees. Bitstream + ELF. The LMB BRAM is separate from the AXI BRAM (UG984: "LMB memory address range must not overlap with AXI4 ranges").
- **Risk to MicroBlaze/syndrome:** Med. The LMB region is small (16-32 KB); the hot path must fit. The linker section attribute must not pull in non-hot code. Verify the boot vector still points to LMB (it already does — MicroBlaze boots from LMB). Syndrome-extraction unaffected (separate code).
- **Rank:** 6 (real headroom if icache-miss is happening; med-high effort; needs ILA to confirm).
- **Additive to J/C?** YES — orthogonal (J is wire, C is MB clock, R21 is instruction-fetch latency). Stacks on C.

## R22 — Per-epoll context busy poll (EPIOCSPARAMS, 2024 kernel)

- **Domain:** Host kernel networking (epoll busy poll).
- **Source:** Linux kernel net-next patch "[net-next 0/3] Per epoll context busy poll support" (https://yhbt.net/lore/netdev/20240205115955.5cde5a13@kernel.org/T/) — "Allow busy polling on a per-epoll context basis. The per-epoll context usec timeout value is preferred... via ioctl for getting and setting epoll_params." Commit bf3b9f6372c4 "epoll: Add busy poll support to epoll with socket fds." Round-1 host doc O4 covered `SO_BUSY_POLL` on the socket (50 us) but NOT the per-epoll-context busy poll (EPIOCSPARAMS ioctl), a 2024 feature.
- **Mechanism:** The round-1 host doc set `SO_BUSY_POLL=50us` on the sideband socket + the global `net.core.busy_poll=50`. But the measurement harness (`measure_oneway_latency.py`) uses a CQ busy-poll loop, and `measure_wire_latency.py` uses tshark (AF_PACKET). Neither uses epoll. IF the harness is refactored to an epoll-based receiver (epoll_wait on the CQ eventfd or a socket), the per-epoll busy poll (EPIOCSPARAMS with `busy_poll_usecs=120`, `busy_poll_budget=8`) keeps the NAPI context hot at the epoll level — stronger than the per-socket `SO_BUSY_POLL` because it covers the epoll_wait loop itself, not just the socket. This is a 2024 kernel feature not available when round-1 host doc was written.
- **Expected improvement:** -20 to -100 us off the host softirq wake (if the harness uses epoll). Borderline marginal; the win depends on refactoring the harness to epoll. Honest caveat: if the harness stays tshark-based (the champion methodology), R22 is ~0 (tshark uses AF_PACKET, not epoll). R22 helps ONLY an epoll-based harness.
- **Implementation effort:** Host (low) — `epoll_ctl` + `ioctl(epfd, EPIOCSPARAMS, &params)` with `busy_poll_usecs=120`. Requires kernel >= 6.x with the per-epoll busy poll patch. Harness refactor to epoll (med if changing the receiver architecture).
- **Risk to MicroBlaze/syndrome:** None (host-only). Apples-to-apples preserved IF the harness methodology is unchanged (epoll is just the wait mechanism; the timestamp point stays at NAPI softirq for tshark, or CQ for the CQ-harness).
- **Rank:** 7 (best NEW host knob; 2024 feature; low effort; helps only epoll-based harness).
- **Additive to J/C?** YES — orthogonal (host-side; J/C are FPGA-side).

## R23 — Zero-copy payload from DDR (AXI-MM read master on RoCE core)

- **Domain:** RTL (RoCE core gets an AXI-MM read master).
- **Source:** CTAO-LST 2025 (arXiv:2509.02285) — "The core only needs interfacing with the system's memory" (DMA to system memory, not CPU-loaded payload RAM). RecoNIC (arXiv:2312.06207) — WQEs reside in host/device memory, NIC fetches via DMA. Current `rocev2_lite_doorbell_fsm.sv` comment: "Payload reuse: the FSM has no DMA read master, so every chunk reuses the same 256 B payload RAM content... Per-chunk-distinct DDR payload is a future Option 1b."
- **Mechanism:** The doorbell FSM currently REUSES a 256 B payload RAM loaded byte-by-byte by MicroBlaze (512 AXI-Lite transactions, ~50-100 us per FIRE). For REAL payload (not the latency-metrology counter pattern), the FSM needs to read distinct payload from DDR per chunk. Adding a small AXI-MM read master to the RoCE core lets the doorbell FSM pull payload directly from DDR (base_addr + chunk_offset), eliminating the 512-transaction MicroBlaze payload load AND enabling per-chunk-distinct data. This is the "future Option 1b" the RTL comment already flags. Distinct from fabric M (DDR prefetch hint) and R8 (DMA SG bypass) — this gives the RoCE core its OWN read master.
- **Expected improvement:** -50 to -100 us off per-FIRE payload load (removes the 512-transaction MicroBlaze load). For the 18.9 MB bulk: this enables REAL data (currently the bench uses a counter pattern because payload is reused). For small ROIs with inline data (R3), this is the bulk complement. Honest caveat: for the current latency-metrology bench (payload-reuse), R23 is ~0 on observed_oneway (the load is already done once); the win is on REAL-data throughput and on the first-FIRE load term.
- **Implementation effort:** RTL+BD (high) — add an AXI-MM read master to `rocev2_lite_tx_top` / `rocev2_lite_axis_pack`, wire it to the DDR interconnect (a new M_AXI on the RoCE core), add a payload-fetch FSM state in `rocev2_lite_doorbell_fsm.sv` (S_FETCH_PAY per chunk). BD — connect the new master to the AXI interconnect (a new M_AXI port). Re-synth + impl + bitgen. Multi-variable, high effort.
- **Risk to MicroBlaze/syndrome:** Med-High. The AXI-MM master contends with the DMA S2MM (syndrome RX) and MicroBlaze icache for DDR bandwidth. Must set interconnect priority (R7) so the RoCE read master does not starve syndrome RX. Verify the payload-fetch FSM does not stall the TEMAC (backpressure). Syndrome-extraction could be AFFECTED by DDR bandwidth contention — flag for verification.
- **Rank:** 8 (enables REAL-data bulk; high effort; ~0 on the current metrology bench).
- **Additive to J/C?** YES — orthogonal (J is wire framing, C is MB clock, R23 is the payload source). Enables the production path beyond metrology.

## R24 — Linux CONFIG_HZ_1000 (timer tick 4ms -> 1ms)

- **Domain:** Host kernel timer frequency.
- **Source:** Linux kernel patch "[PATCH v2] Kconfig.hz: Change default HZ to 1000" (https://lists.openwall.net/linux-kernel/2025/02/26/12) — "Historically it was set to 250... By default base_slice ends up being 3ms... due to TICK being 4ms by default, tasks will end up slicing every 4ms." 2025 patch changes default HZ 250->1000. Round-1 host doc O6 mentioned timer tick in the context of `nohz_full` but NOT CONFIG_HZ_1000 specifically.
- **Mechanism:** The default kernel HZ=250 means the timer tick fires every 4 ms. The measurement process (pinned to CPU 30) gets preempted by the timer tick ~every 4 ms, adding up to 4 ms of jitter if a FIRE->frame-arrival lands near a tick boundary. HZ=1000 (1 ms tick) reduces the tick quantization 4x, so the worst-case tick-collision jitter drops from ~4 ms to ~1 ms. For a 235 us observed_oneway, a 4 ms tick is a large jitter source; 1 ms tick tightens it. Note: `nohz_full=30` (round-1 O6) suppresses the tick ENTIRELY on CPU 30 when only one task runs — so O6 + R24 are complementary (O6 removes the tick; R24 reduces it on non-isolated cores).
- **Expected improvement:** -1 to -40 us host jitter (reduces timer-tick-collision jitter 4x). Marginal (<100 us) for the median; mainly p99. Honest caveat: if `nohz_full=30` (O6) is applied, the tick is already suppressed on CPU 30, so R24 is ~0 on the isolated core. R24 helps the NON-isolated housekeeping cores and the case where O6 is not applied.
- **Implementation effort:** Host (med, reboot) — kernel CONFIG_HZ_1000 requires a kernel rebuild OR a kernel built with HZ=1000 (check `uname -r` + `zcat /proc/config.gz | grep CONFIG_HZ`). If the distro kernel is already HZ_1000, no action. If HZ_250, a kernel rebuild + reboot is needed (high effort). Alternatively, `nohz_full=30` (O6) avoids the need.
- **Risk to MicroBlaze/syndrome:** None (host-only). Reboot coordination with the silicon loop (don't reboot mid-campaign).
- **Rank:** 9 (marginal; med-high effort if kernel rebuild needed; O6 is the better alternative).
- **Additive to J/C?** YES — orthogonal (host-side). Pairs with O6 (nohz_full).

## R25 — RFS + ntuple flow steering to CPU 30

- **Domain:** Host kernel RX steering.
- **Source:** Linux kernel "Scaling in the Linux Networking Stack" (https://docs.kernel.org/networking/scaling.html) — "RFS goal is to increase data cache hit rate by steering kernel processing of packets to the CPU where the application thread consuming the packet is running." AWS trading-latency benchmark (https://github.com/aws-samples/trading-latency-benchmark) — "Use ntuple flow steering: Hardware 5-tuple filters steer a trading session's packets to a single RX queue pinned to one core, keeping that core's caches warm." Round-1 host doc mentioned RPS/RFS in sources but NOT as a specific ranked option (O9 was XPS for TX; RFS for RX was not ranked).
- **Mechanism:** RFS steers RX softirq processing to the CPU where the receiving app thread runs (CPU 30). Without RFS, the NIC RX IRQ + NAPI softirq may run on a different core, and the skb is passed cross-core (cache cold) to the app. With RFS, the skb stays on CPU 30's cache. ntuple flow steering (`ethtool -U enp10s0 flow-type udp4 ... action 30`) is the HARDWARE version — the NIC steers the RoCE flow (udp port 4791) to RX queue 0 pinned to CPU 30 at the hardware level, before any software hashing. This is stronger than RFS (software) because it avoids the RPS hash + redirect entirely.
- **Expected improvement:** -10 to -50 us (cache warmth; cross-core skb migration avoided). Marginal for a single flow (the round-1 host doc already pins the IRQ to CPU 30 via O2, which achieves a similar effect). R25 is the refinement: ntuple does it in HW, RFS does it in SW. Honest caveat: if O2 (IRQ pin) is already applied, R25 is largely redundant (the IRQ is already on CPU 30, so NAPI + softirq + app are all on CPU 30). R25 helps if the IRQ pin drifted or multiple queues exist.
- **Implementation effort:** Host (low) — `echo 32768 > /proc/sys/net/core/rps_sock_flow_entries`; `echo 32768 > /sys/class/net/enp10s0/queues/rx-0/rps_flow_cnt`; ntuple: `sudo ethtool -U enp10s0 flow-type udp4 action 30 loc 0` (verify the NIC driver supports ntuple). Low effort.
- **Risk to MicroBlaze/syndrome:** None (host-only). Verify the ntuple filter does not collide with other flows. Apples-to-apples preserved.
- **Rank:** 10 (marginal; low effort; largely redundant with O2).
- **Additive to J/C?** YES — orthogonal (host-side). Refines O2.


## R26 — recvmmsg + MSG_DONTWAIT (CQ-harness syscall batching)

- **Domain:** Host harness (CQ-based receiver syscall batching).
- **Source:** Linux `recvmmsg(2)` man page — batch multiple recvmsg calls into one syscall; `MSG_DONTWAIT` flag — non-blocking recv. Round-1 host doc O10/O11 covered AF_XDP/rxe fast_comp as methodology changes but NOT recvmmsg/MSG_DONTWAIT for the CQ-harness.
- **Mechanism:** The CQ-based harness (`measure_oneway_latency.py`) busy-polls the CQ. Each CQ poll is a `recvmsg` syscall (~1-2 us syscall overhead). For a burst of 32 frames, 32 recvmsg calls = 32-64 us of syscall overhead. `recvmmsg` batches up to N recvmsg into ONE syscall, cutting the syscall overhead N-fold. `MSG_DONTWAIT` avoids the EINTR/retry path. This is a harness-level optimization, not a kernel change.
- **Expected improvement:** -10 to -50 us off the CQ-harness syscall overhead (32 recvmsg -> 1 recvmmsg). Marginal; helps ONLY the CQ-based harness (not the tshark champion). Honest caveat: the champion methodology is tshark, so R26 does NOT move the champion number. It helps a future CQ-based re-baseline.
- **Implementation effort:** Harness (low) — edit `measure_oneway_latency.py` to use `recvmmsg` + `MSG_DONTWAIT` in the CQ poll loop. No kernel, no bitstream.
- **Risk:** None (harness-only). Apples-to-apples preserved within the CQ-harness; do NOT mix CQ + tshark numbers.
- **Rank:** 11 (marginal; CQ-harness only; low effort).
- **Additive to J/C?** YES — orthogonal (host harness).

## R27 — CSR doorbell descriptor compaction (7 writes -> 2-4)

- **Domain:** RTL CSR + firmware (doorbell descriptor compaction).
- **Source:** Kalia ATC'16 "WQE shrinking" (academic #4) — "Reducing WQE size by 1 byte from 129 B to 128 B drops CPU MMIOs from 3 to 2." Current `rocev2_lite_csr.sv` doorbell regs: 7 separate CSR words (0x11 total_length, 0x12 chunk_size, 0x13 chunk_count, 0x14 base_addr_lo, 0x15 base_addr_hi, 0x16 base_psn, 0x17 DB_CONTROL). Firmware writes all 7 per FIRE.
- **Mechanism:** Pack the doorbell descriptor into fewer CSR words. {base_addr_lo, base_addr_hi} can be a single 64-bit write (if the CSR bus supports 64-bit, or two 32-bit writes to adjacent addresses with auto-increment). {chunk_size, chunk_count} can pack into one 32-bit word (16-bit each). {base_psn} stays. {DB_CONTROL fire} stays. So 7 writes -> 4 (or 3 if 64-bit addr). Better: add a "descriptor block" write mode where one write to a block-address auto-increments through the 6 descriptor regs, then the FIRE write. This is the WQE-shrinking pattern instantiated.
- **Expected improvement:** -10 to -30 us off per-FIRE setup (7 CSR writes -> 3-4; at ~2-3 us/write, saves ~6-10 us). Marginal (<100 us). Compounds with R16 (pre-armed: setup is once, so the win is one-time) and R20 (multi-ROI: one descriptor for N ROIs).
- **Implementation effort:** RTL+FW (med) — add a packed-descriptor CSR mode to `rocev2_lite_csr.sv` (auto-increment block write), rewrite `roce_doorbell_burst` to use the packed form. Bitstream + ELF.
- **Risk to MicroBlaze/syndrome:** Low-Med. The packed CSR must not break the legacy single-reg write path (backward compat). Verify the auto-increment addressing. Syndrome-extraction unaffected.
- **Rank:** 12 (marginal; med effort; compounds with R16/R20).
- **Additive to J/C?** YES — orthogonal (setup-path compaction).

## R28 — Fixed-size frame slotting (deterministic TEMAC store-and-forward)

- **Domain:** RTL (determinism).
- **Source:** ATLAS FELIX BCID-indexed fixed-latency forwarding (academic #10, arXiv:1806.10667) — "adjust output at a fixed latency... exactly 42 BCs = 1050 ns." GBT "Latency-Optimized vs Standard" mode (prior GBT doc P2). Current path: variable chunk sizes (1440B or 8900B) -> variable TEMAC store-and-forward time per frame.
- **Mechanism:** The TEMAC store-and-forward FIFO waits for a full frame before TX. The wait time is proportional to frame length. With variable chunk sizes (and the last chunk often shorter), the per-frame store-and-forward time varies -> wpf jitter. Padding every chunk to a FIXED size (e.g. 1440B, pad with zeros) makes the TEMAC store-and-forward time CONSTANT per frame, removing variable-length-induced wpf jitter. This trades a small bandwidth loss (padding bytes) for determinism. This is the FELIX "fixed latency" pattern.
- **Expected improvement:** ~0 us median; reduces wpf p99 jitter (variable frame length -> constant). Determinism, not absolute us. Honest caveat: the current bench already uses fixed chunk_size per burst, so the intra-burst frames are already equal-length; only the LAST chunk varies. R28 helps the last-chunk jitter.
- **Implementation effort:** RTL (med) — add a pad-to-fixed-size in `rocev2_lite_axis_pack.sv` (extend payload to chunk_size with zeros, adjust length field). Bitstream.
- **Risk to MicroBlaze/syndrome:** Low. Padding adds wire bytes (bandwidth loss ~1-5% for small ROIs). Verify rxe tolerates the padded length (it should — the RETH length field is the padded length; the receiver writes zeros). Syndrome-extraction unaffected.
- **Rank:** 13 (determinism not us; med effort; marginal for the current fixed-chunk bench).
- **Additive to J/C?** YES — orthogonal (determinism). Pairs with J (jumbo fixed size).


## R29 — PREEMPT_RT + busy poll (2023 kernel commit)

- **Domain:** Host kernel (real-time preemption + busy poll).
- **Source:** Linux kernel commit c857946 "net/core: Enable socket busy polling on -RT" (https://github.com/josefbacik/linux/commit/c857946a4e262e0f798fe7625fadf85bf1190fc4) — "Allow RX_BUSY_POLL on PREEMPT_RT if NETPOLL is disabled. Don't disable preemption on PREEMPT_RT within the busy poll loop." Tested on v6.1-RT, v6.3-RT, Intel i225 (igc) with AF_XDP/ZC. Round-1 host doc O3/O4 covered busy_poll but NOT PREEMPT_RT (which previously DISABLED busy poll).
- **Mechanism:** PREEMPT_RT makes the kernel fully preemptible (reduces preemption latency from ~100s of us to ~10s of us for most kernel paths). Historically, busy poll was DISABLED on PREEMPT_RT (preempt_disable + sleeping locks conflict). The 2023 commit c857946 RE-ENABLES busy poll on PREEMPT_RT (with NETPOLL disabled). So PREEMPT_RT + busy poll is now a valid combination: RT reduces preemption jitter, busy poll reduces softirq wake. Together they target the host-side observed_oneway tail.
- **Expected improvement:** -10 to -50 us (preemption jitter reduction). Marginal for a single flow on a quiet host. Honest caveat: PREEMPT_RT requires a custom kernel (high effort); the win is mainly p99, not median; and the host is likely already quiet (single flow). The round-1 host doc rated host headroom at ~100-800 us; R29 is at the low end of that.
- **Implementation effort:** Host (high, kernel) — install a PREEMPT_RT kernel (`linux-image-rt`), reboot, set `busy_poll`/`busy_read`, disable NETPOLL. High effort (kernel swap + reboot).
- **Risk:** None to MicroBlaze/syndrome (host-only). Reboot coordination. PREEMPT_RT can reduce throughput on housekeeping cores (acceptable).
- **Rank:** 14 (marginal; high effort; single-flow host is already quiet).
- **Additive to J/C?** YES — orthogonal (host-side). Pairs with R22 (per-epoll busy poll on RT).

## R30 — CTAO-LST blue-rdma reference architecture (open-source BSV TX-only RoCEv2)

- **Domain:** Research / future redesign reference.
- **Source:** CTAO-LST 2025 (arXiv:2509.02285, IEEE TNS, DOI:10.1109/TNS.2025.3599615) — FPGA-Based RoCEv2-RDMA Readout Electronics for the CTAO-LST Advanced Camera. blue-rdma open source (https://github.com/datenlord/blue-rdma) — Bluespec SystemVerilog RoCEv2 core. SURF framework (https://github.com/slaclab/surf).
- **Mechanism (reference, not an immediate change):** The CTAO-LST paper describes a production HEP detector readout using a TX-only RDMA WRITE RoCEv2 core in BSV, targeting 10 Gb/s (achieved 9.7 Gb/s near-line-rate with ConnectX-5). Key architectural parallels to AXKU15: (a) TX-only RDMA WRITE (they removed RDMA READ + entire RX data path to save area — LUT 92475->29802, FF 136599->40902); (b) RC mode for reliability (acks + retransmission — our lite stack lacks this); (c) "a dedicated FSM in hardware to ensure low-latency control" for time-critical operations (= R16 pre-armed doorbell pattern, validated); (d) SURF/ROGUE framework with RUDP bypassed for RoCEv2. This is a PATTERN REFERENCE for a future redesign, not a round-3 change.
- **Expected improvement:** n/a (research reference). The CTAO-LST architecture validates the AXKU15 direction (TX-only, HW-FSM control) and supplies an open-source BSV RoCEv2 core that could inform a Stage-2/3 redesign with RC reliability (acks + retransmission) — the feature gap `rocev2_lite` currently lacks (chain plan Stage 3).
- **Implementation effort:** Research only (no round-3 build). Future: a BSV-based redesign borrowing blue-rdma's TX-only + RC-reliability + HW-FSM-control patterns.
- **Risk to MicroBlaze/syndrome:** None (research only). A future BSV redesign could REPLACE MicroBlaze (the CTAO-LST core is pure HW, no MicroBlaze) — flag that this conflicts with the "MicroBlaze MUST stay" constraint for the CURRENT campaign, but is the Stage-3+ production path.
- **Rank:** 15 (research reference; future; not a round-3 change).
- **Additive to J/C?** n/a (future redesign reference).

---

## Recommended path (round-3 additions to the proven J/C stack)

1. **R16 (pre-armed doorbell)** — highest-impact NEW lever for observed_oneway + small-ROI. Removes MicroBlaze FIRE write from the critical path. Validated by CTAO-LST 2025. Medium effort (RTL + BD). Do FIRST.
2. **R18 (C_USE_INTERRUPT=2) + R19 (C_USE_BRANCH_TARGET_CACHE=1)** — cheapest NEW levers (one-line BD edits each, NOT in rounds 1-2). Low effort, low risk. Do alongside the next bitstream build.
3. **R20 (doorbell multi-ROI batching)** — biggest small-ROI lever. Collapses N doorbell setups into 1. Medium effort. Targets the syndrome-extraction high-rate small-frame regime.
4. **R17 (bare-metal doorbell)** — biggest observed_oneway lever IF the host can send raw frames. Med-high effort. Pairs with R16 (R17 arms, R16 auto-fires).
5. **R22 (per-epoll busy poll)** — best NEW host knob (2024 kernel). Low effort. Helps an epoll-based harness.
6. **R21 (LMB hot path) / R23 (zero-copy DDR)** — medium-high effort; do if ILA confirms icache-miss (R21) or for the REAL-data production path (R23).
7. **R24/R25/R26/R27/R28/R29** — marginal (<100 us) refinements; stack as time permits.

**Honest verdict:** wire_total is NEAR-FLOOR (J at ~100.3% of jumbo floor). Round 3 finds NO meaningful wire_total gains. The real headroom is observed_oneway (235 us -> ~100-150 us via R16/R17/R18/R19) and small-ROI setup (R16/R20). The host-side has ~100-800 us bounded headroom (R22/R24/R25). The cheapest wins are R18/R19 (one-line BD edits). The biggest architectural win is R16 (pre-armed doorbell), validated by the 2025 CTAO-LST HEP paper.

## Additive vs Alternative (vs the proven J/C stack)

- **Additive (orthogonal, stack on top of J/C):** R16 (pre-armed), R17 (bare-metal), R18 (low-lat IRQ), R19 (BTC), R20 (multi-ROI), R21 (LMB), R22 (epoll busy poll), R23 (zero-copy DDR), R24 (HZ_1000), R25 (RFS), R26 (recvmmsg), R27 (CSR compaction), R28 (fixed slotting), R29 (PREEMPT_RT).
- **Enablers:** R16 (pre-armed) enables R20 (multi-ROI auto-fire on trigger). R17 (bare-metal) enables R16 (raw-frame arm delivery).
- **Reference (future):** R30 (CTAO-LST blue-rdma) — Stage-3 redesign pattern.
- **Interop-constrained:** R17 (bare-metal) requires host raw-socket capability + ethertype mux must not starve lwIP/syndrome. R23 (zero-copy DDR) requires interconnect priority (R7) to not starve syndrome RX.

## Speculation flags

- **R16 pre-armed gain** (-50 to -150 us) is REASONED from the per-FIRE setup decomposition (7 CSR writes + poll + lwIP round-trip ~50-100 us); the CTAO-LST 2025 paper validates the HW-FSM-control pattern but does NOT measure the exact us on this RTL. Flag: speculation until on-silicon.
- **R17 bare-metal gain** (-100 to -300 us) is REASONED from lwIP TCP RX processing cost on a 100-200 MHz MicroBlaze (hundreds of us); not measured on this stack. Flag: speculation; depends on host raw-socket capability.
- **R18 C_USE_INTERRUPT=2 gain** (-20 to -80 us) is REASONED from UG984 "significantly reduced" ISR entry; the exact cycle count is not published for XCKU15P. Flag: the win depends on switching done-detection from poll to IRQ (current firmware polls).
- **R19 BTC gain** (-10 to -50 us) is REASONED from UG984 "no overhead" for predicted branches; the exact branch count in the hot path needs a code audit. Flag: marginal, speculation.
- **R20 multi-ROI gain** (-50 to -500 us) is REASONED from collapsing N setups into 1; the FSM walk cost per ROI (~1 us) is estimated. Flag: speculation until on-silicon.
- **R21 LMB gain** (-30 to -100 us) is CONDITIONAL on the hot path icache-missing (needs ILA). If the hot path fits in 8 KB icache and stays resident, R21 is ~0. Flag: needs ILA to confirm.
- **R22/R24/R25/R26/R29** are host-side; gains are bounded by the round-1 host doc's ~100-800 us headroom estimate. R22/R26 help only an epoll/CQ harness (not the tshark champion). Flag: methodology-dependent.
- **R23 zero-copy DDR** is ~0 on the current metrology bench (payload-reuse); the win is on REAL-data throughput. Flag: enables production, not metrology.
- **R28 fixed slotting** is determinism not us; the current bench already uses fixed chunk_size per burst. Flag: marginal for the current bench.
- **R30** is research only; the CTAO-LST BSV core is a future redesign reference, not a round-3 change.
- All expected improvements assume the doorbell HW burst FSM is already driving the AXKU15 burst (per fabric doc). No on-silicon measurement was performed (read-only constraint).

## Sources (round 3)

**Novel 2024-2026 FPGA RDMA / HEP literature:**
- CTAO-LST RoCEv2 readout (Marini 2025, IEEE TNS, DOI:10.1109/TNS.2025.3599615): https://arxiv.org/html/2509.02285v1
- blue-rdma open-source BSV RoCEv2: https://github.com/datenlord/blue-rdma
- SLAC SURF framework: https://github.com/slaclab/surf
- ORNIC out-of-order multipath RDMA (Electronics 14(1):88): https://doi.org/10.3390/electronics14010088
- RecoNIC primer (Zhong 2023): https://arxiv.org/html/2312.06207
- RDMA Doorbell Batching explainer (Sekwon Lee 2024): https://sekwonlee.github.io/posts/2024/07/rdma-doorbell-batching/

**AMD/Xilinx MicroBlaze (UG984 2026.1):**
- MicroBlaze Core Configurability (C_USE_INTERRUPT 0/1/2, C_USE_BRANCH_TARGET_CACHE, C_USE_PCMP_INSTR, C_USE_REORDER_INSTR, C_USE_FPU): https://docs.amd.com/r/en-US/ug984-vivado-microblaze-ref/MicroBlaze-Core-Configurability
- MicroBlaze Latency (low-latency vectored interrupt, fast_interrupt): https://docs.amd.com/r/en-US/ug984-vivado-microblaze-ref/Latency
- Branch Target Cache: https://docs.amd.com/r/en-US/ug984-vivado-microblaze-ref/Branch-Target-Cache
- Memory Architecture (LMB single-cycle vs AXI higher latency): https://docs.amd.com/r/en-US/ug984-vivado-microblaze-ref/Memory-Architecture
- GCC MicroBlaze Function Attributes (fast_interrupt, interrupt_handler, save_volatiles): https://runebook.dev/en/docs/gcc/microblaze-function-attributes

**Host kernel (2023-2025):**
- Per-epoll context busy poll (EPIOCSPARAMS, net-next 2024): https://yhbt.net/lore/netdev/20240205115955.5cde5a13@kernel.org/T/
- PREEMPT_RT + busy poll (commit c857946, 2023): https://github.com/josefbacik/linux/commit/c857946a4e262e0f798fe7625fadf85bf1190fc4
- Kconfig.hz default HZ 250->1000 patch (2025): https://lists.openwall.net/linux-kernel/2025/02/26/12
- Scaling in the Linux Networking Stack (RPS/RFS/ntuple): https://docs.kernel.org/networking/scaling.html
- Erik Rigtorp Low Latency Tuning Guide (isolcpus/nohz_full/busy_poll): https://rigtorp.se/low-latency-guide/
- AWS trading-latency benchmark (ntuple flow steering, busy_poll): https://github.com/aws-samples/trading-latency-benchmark
- JBLopen MicroBlaze Benchmarks (LMB vs AXI BRAM latency, ~64 cycles): https://www.jblopen.com/microblaze-benchmarks-part-2-memory-bandwidth-latency/
- JBLopen MicroBlaze Configuration (LMB memory hierarchy): https://www.jblopen.com/microblaze-configuration-part-1/

**Prior research (this repo, read-only):**
- `latency_opt_research_round2.md` (R1-R15)
- `latency_opt_research_fabric.md`, `latency_opt_research_firmware.md`, `latency_opt_research_host.md`, `latency_opt_research_academic.md`, `latency_opt_research_microblaze_v.md`
- `AXKU15_RTL/hdl/rocev2_lite/rocev2_lite_doorbell_fsm.sv` (6-state FSM, no HW trigger, payload reuse)
- `AXKU15_RTL/hdl/rocev2_lite/rocev2_lite_csr.sv` (doorbell regs 0x11-0x19, payload RAM byte-write)
- `AXKU15_RTL/scripts/create_bd_rocev2_lite.tcl` (C_USE_INTERRUPT=1, C_FREQ=100MHz, no BTC/PCMP/REORDER/FPU set)

---

*End of round-3 research. Read-only; no git commit, no JTAG, no on-silicon tests, no power-cycle performed. Does not hinder other agents. wire_total is near-floor; round 3 focuses on observed_oneway + small-ROI setup + host-side, where real headroom remains.*
