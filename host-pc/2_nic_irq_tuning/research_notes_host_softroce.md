# Host-side Soft-RoCE / kernel-bypass / busy-poll latency research notes

**Date:** 2026-07-23
**Scope:** READ-ONLY literature scavenging (arXiv, USENIX, ACM, Linux kernel docs, lwn.net, kernel.org, vendor whitepapers) covering 2022-2026 publications. No JTAG, no silicon, no git commit. MicroBlaze and syndrome-extraction functionality MUST stay.
**Target:** reduce host-side (PC, rxe Soft-RoCE over 1GbE) latency terms for the AXKU15 RoCEv2-lite campaign. Companion to `latency_opt_research_host.md` (tactical) — this doc is theory/methodology/justification focused, with breadth + depth.
**Baseline (champion):** v2_mux2 — `observed_oneway` ~ 5 ms (flat across payloads); `wire_total` = 236 ms @ 18.9 MB; `wpf_mean` ~ 3.1 us. KCU116 champion (doorbell HW burst FSM) = 178 ms. Theoretical 1GbE floor @ 18.9 MB ~ 151 ms.
**Harness context:** `observed_oneway` is a tshark `frame.time_epoch` of the FIRST UDP/4791 frame minus host FIRE send. tshark timestamps at kernel NAPI softirq (`skb->tstamp` via `ktime_get_real_ns()`), so NAPI/IRQ/coalescing/busy-poll knobs move it earlier; rxe-internal knobs only help the CQ-based harness. See `latency_opt_research_host.md` Section 0 for the full decomposition.

---

## 0. Theoretical framework: the host RX latency budget

For a single first-frame event (FIRE -> first RoCE frame), the host-side receive path on a vanilla Linux kernel decomposes (per Cloudflare, kernel NAPI docs, and the netstacklat paper) into:

```
wire_arrival -> NIC RX DMA -> NIC hardirq (coalesced: +rx-usecs wait) -> wake softirq/NAPI
  -> __netif_receive_skb_core (skb->tstamp taken HERE for tshark) -> AF_PACKET clone
  -> rxe tasklet (UDP/4791 demux) -> CQ completion -> app poll
```

Each term has a literature-backed floor and a tunable ceiling:

| Term | Vanilla floor | Tunable ceiling | Primary knob |
|------|---------------|-----------------|--------------|
| NIC RX coalescing wait | 0 us | 50-250 us (default) | `ethtool -C rx-usecs` |
| hardirq -> softirq wake | ~5-10 us | 100-500 us (jitter) | IRQ affinity, busy-poll, threaded NAPI |
| softirq -> skb tstamp | ~1-3 us | ~10 us | C-states, frequency scaling |
| skb tstamp -> app read | ~3-8 us | 50-200 us | `SO_BUSY_POLL`, epoll busy-poll, scheduler |

**Key theoretical insight (Cloudflare 2014, still cited 2024-2026):** "it takes the kernel around 8 us to deliver a packet to an idling application, and only ~4 us to a busy-polling process." Busy-polling roughly halves the host RX term by collapsing the hardirq->softirq->wakeup chain into an in-line poll. The netstacklat paper (Sundberg et al., arXiv 2026) confirms this remains true in 2026 production CDNs and shows host-stack latency can dominate sub-ms network latency.

**Honest scope caveat:** host-side tuning alone cannot reach < 2 ms `observed_oneway` because ~4 ms of the 5 ms is FPGA-side (FIRE->first-frame, owned by the silicon loop). Realistic host headroom is ~100-800 us (NAPI/IRQ/coalescing/C-states) for the tshark harness, plus larger rxe-internal wins for the CQ harness. The options below are still worth doing: they shrink the host RX term, harden measurement fidelity, and (for the CQ harness) unlock larger rxe wins.

---

## 1. Ranking table (1 = highest impact / lowest effort)

Legend for "Helps": T = tshark `observed_oneway` (NAPI softirq tstamp); C = CQ-based `observed_oneway` (rxe completion); F = fidelity/measurement only.

| # | Option | Domain | Helps | Effort | Risk | Rank |
|---|--------|--------|:-----:|--------|------|:----:|
| H1 | rxe `fast_comp/req/resp/arb` tasklet-as-subroutine | Soft-RoCE | C | med | med | 1 |
| H2 | epoll busy-poll `EPIOCSPARAMS` + `SO_PREFER_BUSY_POLL` + IRQ suspend (`irq_suspend_timeout`) | Kernel/NAPI | T | med | med | 2 |
| H3 | io_uring NAPI busy-poll (`IORING_REGISTER_NAPI` + SQPOLL) | Kernel/io_uring | T,C | high | med | 3 |
| H4 | Threaded NAPI busy-poll kthread pinned to RX core (>=6.1) | Kernel/NAPI | T | med | med | 4 |
| H5 | ethtool RX coalescing off (`rx-usecs 0 rx-frames 1`, adaptive-rx off) | Kernel/NIC | T | low | low | 5 |
| H6 | RX IRQ affinity lock + stop `irqbalance` + RPS/RFS/XPS | CPU/IRQ | T | low | low | 6 |
| H7 | `nohz_full` + `rcu_nocbs` + `isolcpus` on RX core | CPU/isolation | T | high | med | 7 |
| H8 | `performance` governor + cap C-states (`intel_idle.max_cstate=1`) | CPU/power | T | low-med | low | 8 |
| H9 | rxe `max_inline_data` up + `crc_disable` (interop permitting) | Soft-RoCE | C | low | med | 9 |
| H10 | rxe `max_packet_per_ack` / `max_skb_per_qp` / `max_req_comp_gap` tuning | Soft-RoCE | C | low | low | 10 |
| H11 | Socket buffer sizing (`rmem_max`/`wmem_max`/`tcp_rmem`/`netdev_max_backlog`) | Kernel/skb | F | low | low | 11 |
| H12 | `TCP_NODELAY` + `TCP_QUICKACK` + `TCP_CORK` discipline on sideband | Kernel/TCP | T | low | low | 12 |
| H13 | NUMA locality: pin process + IRQ + NIC on same NUMA node | CPU/NUMA | T | low | low | 13 |
| H14 | `recvmmsg` + `MSG_DONTWAIT`/`MSG_WAITFORONE` batch receive | App/syscall | C | med | low | 14 |
| H15 | AF_XDP / XDP_REDIRECT zero-copy capture (methodology change) | Kernel-bypass | T,C | high | HIGH | 15 |
| H16 | BURST user-space Soft-RDMA (DPDK data plane) — future path | Kernel-bypass | C | very high | HIGH | 16 |
| H17 | GPUDirect RDMA — N/A for rxe (hardware-offload only) | GPU/RDMA | - | n/a | n/a | 17 |
| H18 | netstacklat eBPF monitoring for measurement fidelity | Measurement | F | med | low | 18 |

Options marked **methodology change** (H15, H16) break apples-to-apples comparison with prior tshark champion CSVs — listed for a future re-baseline, not the current campaign.

---

## 2. Detailed options — Soft-RoCE / rxe internals (H1, H9, H10)

### H1 — rxe `fast_comp` / `fast_req` / `fast_resp` / `fast_arb` tasklet-as-subroutine
- **Domain:** Soft-RoCE kernel module (`rdma_rxe`) internals.
- **Source:** `rxe(7)` man page (https://man7.org/linux/man-pages/man7/rxe.7.html); rdma-core Debian manpage (https://manpages.debian.org/testing/rdma-core/rxe.7.en.html); Soft-RoCE whitepaper (https://www.roceinitiative.org/wp-content/uploads/2016/11/SoftRoCE_Paper_FINAL.pdf). Kernel source: `drivers/infiniband/sw/rxe/`.
- **Theory / mechanism:** rxe processes RDMA verbs (send/recv/write/completion) via kernel tasklets scheduled on each CPU. By default, a tasklet is *scheduled* (deferred to next softirq cycle), which adds a context-switch + scheduling latency on every verb. The four sysfs knobs (`fast_comp`, `fast_req`, `fast_resp`, `fast_arb`) change the tasklet invocation from "schedule for later" to "call as a subroutine inline" — i.e. the completion/request/responder/arbitration tasklet runs *synchronously* in the caller's context instead of being deferred. This removes one full tasklet-scheduling round-trip per verb on the hot path.
- **Methodological approach:** Set all four before creating the rxe device (they only take effect on new instances): `echo 1 > /sys/module/rdma_rxe/parameters/fast_comp`, `.../fast_req`, `.../fast_resp`, `.../fast_arb`, then `rmmod rdma_rxe; modprobe rdma_rxe` and `rdma link add rxe0 type rxe netdev enp10s0`. Benchmark with `ibv_rc_pingpong -d rxe0` and the CQ-based harness. Compare CQ-completion latency before/after.
- **Expected improvement:** ~5-30 us per verb on the CQ-harness completion path. Reasoning: a tasklet schedule + wake is ~5-15 us on a modern x86; eliminating it on the responder + completion path removes one such hop for the first-frame completion. This is a *per-verb* constant, so it does NOT scale with payload, but it shifts the fixed overhead floor. **Speculation flag:** the man page says "reduce latency" but gives no numbers; no published benchmark isolates these four knobs. The 5-30 us range is inferred from generic tasklet-scheduling costs.
- **Justification:** This is the single most direct rxe-internal latency knob. It targets exactly the rxe completion term that the CQ-based `measure_oneway_latency.py` harness captures. It does NOT move the tshark softirq timestamp (AF_PACKET clones before rxe's tasklet), so it is neutral for the tshark harness.
- **Risk to MicroBlaze / syndrome-extraction:** NONE. Pure host-side kernel module parameter; the FPGA bitstream and MicroBlaze ELF are untouched. The RoCEv2 wire protocol is unchanged (these knobs only affect host-side tasklet scheduling).
- **Rank:** 1 (highest impact on CQ harness, low-medium effort, zero FPGA risk).

### H9 — rxe `max_inline_data` up + `crc_disable`
- **Domain:** Soft-RoCE kernel module — inline data and ICRC.
- **Source:** `rxe(7)` man page (`max_inline_data`, `crc_disable`); Soft-RoCE whitepaper (zero-copy send, one-copy receive).
- **Theory / mechanism:** (a) `max_inline_data` sets the max bytes carried inline in a Work Request (WR) instead of via a separate RDMA READ/DMA. Inline data avoids one memory registration + DMA descriptor hop for small control messages. Raising it lets small RoCE control frames (e.g. the FIRE trigger ACK, small syndrome headers) travel inline, cutting a DMA + MR lookup. (b) `crc_disable` skips the InfiniBand ICRC computation on every packet. ICRC is a per-packet CRC over the IB headers+payload; on a 1GbE software path it is a measurable CPU term (CRC32 of up to MTU bytes per packet). Disabling it trades error detection for CPU/latency.
- **Methodological approach:** `echo 1 > /sys/module/rdma_rxe/parameters/crc_disable`; raise `max_inline_data` (default often 0 or 32; try 256-512 for small control frames). Reload rxe. Benchmark small-payload (8 B - 1 KB) CQ latency.
- **Expected improvement:** (a) `max_inline_data`: ~2-10 us for small control messages (avoids one MR/DMA hop). (b) `crc_disable`: ~1-5 us per packet on the rxe software path (CRC32 of ~1 KB at ~1 GB/s memory bandwidth ~ 1 us, plus instruction overhead). **Speculation flag:** magnitudes are inferred from CRC32 throughput, not a published rxe-specific benchmark.
- **Justification:** Both target the rxe software overhead that hardware RoCE offloads for free. On a 1GbE link where the wire floor is ~151 ms for 18.9 MB, these are negligible for bulk transfer but matter for the *fixed* per-operation overhead (the 5 ms flat term) on small control frames.
- **Risk to MicroBlaze / syndrome-extraction:** LOW-MEDIUM. `crc_disable` removes an error-detection layer — if the FPGA-side RoCE stack checks ICRC (unlikely for a lite implementation, but verify), packets may be dropped. `max_inline_data` is purely host-side. Neither touches the FPGA. **Verify FPGA RoCEv2-lite does not enforce ICRC before enabling `crc_disable` in production.**
- **Rank:** 9.

### H10 — rxe `max_packet_per_ack` / `max_skb_per_qp` / `max_req_comp_gap` tuning
- **Domain:** Soft-RoCE kernel module — ACK pacing and queue depth.
- **Source:** `rxe(7)` man page.
- **Theory / mechanism:** (a) `max_packet_per_ack` controls how often the responder emits ACKs during a long message (default every N packets). More frequent ACKs = faster BTH-PSN progression = less stall on the requester, at the cost of more reverse-direction traffic. (b) `max_skb_per_qp` caps how many skbs a requester can queue internally — too low stalls the requester on backpressure; too high risks memory pressure. (c) `max_req_comp_gap` caps the PSN gap between sent request and received ACK before forcing a completion — too large delays completion notification, too small floods CQ.
- **Methodological approach:** For a burst-of-N-frames-per-ROI workload (32 frames max), set `max_packet_per_ack` low (e.g. 4-8) so the requester gets prompt ACKs and the CQ fires early; raise `max_skb_per_qp` (e.g. 256-512) to avoid backpressure stalls; keep `max_req_comp_gap` moderate. Benchmark `wire_total` and `wpf_mean` across the 13 ROI sizes.
- **Expected improvement:** ~5-50 us on `wpf_mean` for mid-size ROIs by avoiding backpressure stalls and late ACKs. Reasoning: at 1GbE with 32-frame bursts, a single missed/late ACK can stall the requester for a full RTT (~50-100 us). This is a *throughput/jitter* optimizer more than a first-frame latency optimizer.
- **Justification:** These knobs tune the rxe transport's reliability/flow control. They are the rxe analog of TCP window/ACK tuning. Most relevant to `wire_total` (the 236 ms bulk term) and `wpf_mean` (per-frame jitter), less to the fixed 5 ms first-frame term.
- **Risk to MicroBlaze / syndrome-extraction:** NONE. Pure host-side rxe transport tuning; wire protocol unchanged.
- **Rank:** 10.

---

## 3. Detailed options — busy-poll / epoll / io_uring / NAPI (H2, H3, H4)

### H2 — epoll busy-poll `EPIOCSPARAMS` + `SO_PREFER_BUSY_POLL` + IRQ suspend (`irq_suspend_timeout`)
- **Domain:** Kernel networking / NAPI / epoll (Linux 6.1+ for `EPIOCSPARAMS`; 6.10+ for IRQ suspend).
- **Source:** NAPI kernel docs (https://docs.kernel.org/networking/napi.html); LWN "Suspend IRQs during application busy periods" (https://lwn.net/Articles/997491/); Patchew "Suspend IRQs during preferred busy poll" (https://patchew.org/linux/20240812125717.413108-1-jdamato@fastly.com/); LWN "Introduce preferred busy-polling" (https://lwn.net/Articles/837010/); Netdev 0x18 tutorial "Real world tips, tricks, and notes of using epoll-based busy polling" (https://netdevconf.info/0x18/sessions/tutorial/real-world-tips-tricks-and-notes-of-using-epoll-based-busy-polling-to-reduce-latency.html).
- **Theory / mechanism:** Three layered mechanisms:
  1. **`SO_BUSY_POLL` (per-socket, since 3.11):** the kernel polls the NAPI device queue for up to N us inside `recv`/`poll`/`epoll_wait` instead of sleeping on a wakeup. Avoids the hardirq->softirq->wakeup chain. Cloudflare measured ~7 us min-latency reduction on 10GbE UDP.
  2. **`SO_PREFER_BUSY_POLL` + `EPIOCSPARAMS` (per-epoll-context, 6.1+):** the app *pledges* to busy-poll periodically; in return the kernel keeps device IRQs permanently masked and softirq NAPI processing *yields* to the user busy-poll. This is stronger than `SO_BUSY_POLL` because it prevents softirq interference entirely. LWN benchmark: throughput 155Kpps->420Kpps (2.7x) with *better* tail latency on a single core.
  3. **IRQ suspension (`irq_suspend_timeout`, 6.10+, Joe Damato/Fastly 2024):** while `epoll_wait` is retrieving events, device IRQs AND softirq processing stay suspended for up to `irq_suspend_timeout` ns. When traffic subsides, it falls back to `gro_flush_timeout`+`napi_defer_hard_irqs` IRQ deferral. This is the 2024 state-of-the-art: an *alternating* mode that busy-polls during bursts and IRQ-defers during idle, balancing CPU and latency.
- **Methodological approach:** (a) Set `net.core.busy_poll=50`, `net.core.busy_read=50` (already done per harness). (b) On the sideband socket set `SO_BUSY_POLL=50` (already done). (c) **NEW:** create an epoll context, issue `EPIOCSPARAMS` with `prefer_busy_poll=1` and `busy_poll_budget=64`. (d) Set `napi_defer_hard_irqs=2`, `gro_flush_timeout=10000` (ns) on the NIC queue. (e) On kernel >=6.10 set `irq_suspend_timeout=100000` (ns) via netdev-genl. Requires rewriting the harness to use epoll instead of blocking `recv`.
- **Expected improvement:** ~50-300 us on `observed_oneway` (tshark harness). Reasoning: the tshark timestamp is taken at softirq `__netif_receive_skb_core`; `SO_PREFER_BUSY_POLL`+IRQ suspend moves packet processing into the busy-poll path and suppresses the softirq that the tshark timestamp waits on, but the *timestamp itself* is still taken early in the stack — the win is that the hardirq->softirq wake latency (tens to hundreds of us of jitter) is eliminated. LWN's 2.7x throughput + better p99 is the strongest published evidence. **Speculation flag:** the exact us delta depends on the current hardirq->softirq wake latency on this specific NIC/CPU, which is unmeasured.
- **Justification:** This is the 2024-2026 recommended production busy-poll stack (Fastly deployed it). It directly targets the NAPI scheduling term inside the tshark `observed_oneway`. It is the single most impactful *applicable* host knob for the tshark harness short of switching to io_uring (H3) or threaded NAPI (H4).
- **Risk to MicroBlaze / syndrome-extraction:** NONE. Pure host-side. Requires kernel >=6.1 (check `uname -r`); IRQ suspend needs >=6.10. If the kernel is older, only `SO_BUSY_POLL` (already on) applies. The harness must be rewritten to use epoll — a code change, not an FPGA change.
- **Rank:** 2.

### H3 — io_uring NAPI busy-poll (`IORING_REGISTER_NAPI` + SQPOLL)
- **Domain:** Kernel / io_uring / NAPI (Linux 6.6+).
- **Source:** LWN "io_uring: add napi busy polling support" (https://lwn.net/Articles/934031/); kernel NAPI docs (io_uring API section); liburing issue #1190 (https://github.com/axboe/liburing/issues/1190) — real-world tuning; arXiv "io_uring for High-Performance DBMSs" (https://arxiv.org/html/2512.04859v2) — DeferTR+NAPI latency measurements.
- **Theory / mechanism:** io_uring (Linux 5.1+) batches syscalls via shared ring buffers, amortizing the kernel-crossing overhead. The NAPI busy-poll extension (6.6+, Stefan Roesch) lets an io_uring context register a set of NAPI IDs to busy-poll *inside* the io_uring worker (or SQPOLL kernel thread), so completion queue entries are produced without the NIC hardirq->softirq wake. The published benchmark: **round-trip times reduced from 55 us to 38 us** (17 us, ~31% reduction) with a 100 us busy-poll timeout. The arXiv DBMS paper (2025) finds DeferTR+NAPI yields the best overall latency, outperforming SQPOLL once NAPI is enabled, and that NAPI polling makes remote-queue pinning negligible (<1% increase vs 14-21% without NAPI).
- **Methodological approach:** (a) Build the harness on liburing. (b) `io_uring_queue_init` with `IORING_SETUP_SQPOLL` (and `IORING_SETUP_ATTACH_WQ` if multiple rings — liburing #1190 shows this is *required* to avoid spurious 20-50 us interrupts on isolated cores). (c) `io_uring_register_napi` with `busy_poll_to=100` and `prefer_busy_poll=1`. (d) Pin the SQPOLL kthread to the RX core. (e) Set `napi_defer_hard_irqs` high (e.g. 1000) + small `gro_flush_timeout` (e.g. 10000 ns) to stop NIC interrupts (per liburing #1190 practitioner findings). **Caveat from #1190:** on `nohz_full` isolated cores, networking softirqs never fire — must NOT isolate the RX core if using IRQ-defer, or must use pure busy-poll.
- **Expected improvement:** ~15-50 us on RTT-equivalent terms; for the tshark first-frame harness, the hardirq->softirq wake term (~50-200 us jitter) is eliminated because the SQPOLL thread is already polling the NAPI when the frame arrives. **Speculation flag:** the 55->38 us figure is a microbenchmark RTT; the first-frame `observed_oneway` win is the softirq-wake component only.
- **Justification:** io_uring+NAPI is the 2024-2026 lowest-latency *kernel-resident* path (below DPDK/AF_XDP which bypass the kernel entirely). It is the natural successor to H2 if the harness can be ported to liburing. The arXiv DBMS paper provides the strongest academic evidence that NAPI polling dominates other io_uring modes for latency.
- **Risk to MicroBlaze / syndrome-extraction:** NONE. Pure host-side. HIGH effort (harness rewrite to liburing). MEDIUM operational risk: liburing #1190 documents subtle failures (spurious interrupts, multi-ring starvation) that require careful `napi_defer_hard_irqs`/`gro_flush_timeout`/`sq_thread_idle` tuning.
- **Rank:** 3.

### H4 — Threaded NAPI busy-poll kthread pinned to RX core (>=6.1)
- **Domain:** Kernel networking / NAPI (Linux 5.11 threaded NAPI; 6.1+ threaded busy-poll).
- **Source:** NAPI kernel docs (https://docs.kernel.org/networking/napi.html) "Threaded NAPI" + "Threaded NAPI busy polling"; LWN "Add support to do threaded napi busy poll" (https://lwn.net/Articles/1034942/); amzn-drivers issue #312 (real-world ENA threaded busy-poll).
- **Theory / mechanism:** Threaded NAPI moves the NAPI poll loop out of softirq context into a dedicated per-queue kthread (`napi/<iface>-<id>`). Threaded *busy-poll* (6.1+, Samiullah Khawaja) makes that kthread continuously busy-poll the device RX/TX queues with IRQs masked, providing consistent P5-P99 latency. Unlike `SO_BUSY_POLL` (which polls in the app context), this dedicates a *core* to polling — the kthread can be CPU-pinned and SCHED_FIFO prioritized. It is the strongest NAPI latency knob because it eliminates both the hardirq AND the softirq wake.
- **Methodological approach:** Enable per-NAPI via netlink: `ynl --family netdev --do napi-set --json='{"id": <napi-id>, "threaded": 1}'` (or device-wide via `echo 1 > /sys/class/net/enp10s0/napi_threaded`). Retrieve the kthread PID via netlink, pin it to the RX core (CPU 30) via `/proc/<pid>/...`, set `SCHED_FIFO` priority. The doc explicitly warns: "the NAPI threaded busy polling would keep the CPU core busy at 100% usage."
- **Expected improvement:** ~100-300 us on `observed_oneway` (tshark harness). Reasoning: this removes the entire hardirq->softirq wake chain — the kthread is already polling when the frame arrives, so the skb tstamp is taken within microseconds of DMA completion. This is the most aggressive NAPI knob and targets exactly the term the tshark timestamp captures.
- **Justification:** This is the kernel's built-in equivalent of a DPDK poll-mode driver — a dedicated core spinning on the RX queue. It is the single most direct way to shrink the NAPI scheduling term without leaving the kernel. The amzn-drivers #312 issue confirms it works in production once `napi_defer_hard_irqs` is tuned.
- **Risk to MicroBlaze / syndrome-extraction:** NONE. Pure host-side. MEDIUM operational risk: (a) needs kernel >=6.1 for busy-poll mode; (b) consumes a full core at 100%; (c) the RTX A2000 NIC driver must expose the `napi_threaded` sysfs knob — verify before relying on it. If the driver lacks it, fall back to H2 (`SO_PREFER_BUSY_POLL`).
- **Rank:** 4.

---

## 4. Detailed options — IRQ affinity / CPU isolation / coalescing / power (H5, H6, H7, H8)

### H5 — ethtool RX interrupt coalescing off (lowest-latency RX IRQ)
- **Domain:** Kernel networking / NAPI / NIC driver.
- **Source:** Red Hat RHEL 10 "Tuning interrupt coalescence settings" (https://docs.redhat.com/en/documentation/red_hat_enterprise_linux/10/html/network_troubleshooting_and_performance_tuning/tuning-interrupt-coalescence-settings); Red Hat RHEL 8 RT "Network determinism tips"; Aniket Kumar "OS tuning for ultra-low latency networking" (https://cmmon.medium.com/os-tuning-for-ultra-low-latency-networking-b550e3225699); LinkedIn "Linux Interrupt Coalescing Explained".
- **Theory / mechanism:** RX coalescing delays the hardirq until `rx-usecs` elapse OR `rx-frames` arrive. For a single first-frame event (FIRE->first-RoCE-frame is a low-rate, burst-of-1 event), coalescing adds up to `rx-usecs` (often 50-250 us default) of pure wait before NAPI is scheduled -> before the tshark `skb->tstamp` is taken. Setting `rx-usecs 0 rx-frames 1` and `adaptive-rx off` makes the hardirq fire immediately on the first frame, pulling the softirq/timestamp earlier by up to the coalesce budget. Adaptive-rx dynamically raises coalescing under load — bad for latency; Red Hat explicitly: "If you prioritize low latency (sub-50us), do not enable Adaptive-RX."
- **Methodological approach:** `sudo ethtool -C enp10s0 adaptive-rx off rx-usecs 0 rx-frames 1 tx-usecs 0 tx-frames 1` (verify with `ethtool -c enp10s0`). One shell command; idempotent. Persist via NetworkManager: `nmcli connection modify enp10s0 ethtool.coalesce-adaptive-rx off ethtool.coalesce-rx-usecs 0`.
- **Expected improvement:** ~50-250 us (whatever the current `rx-usecs` is). Reasoning: the 5 ms is fixed overhead; the NIC coalesce delay is a fixed additive term on the first frame. This is the single most likely host-side term > 100 us. **Verify current value with `ethtool -c enp10s0` first** — if already 0, no gain.
- **Justification:** Coalescing is the textbook first knob for low-latency RX. It is a pure fixed-delay term on the first frame, exactly matching the flat 5 ms `observed_oneway` profile. Red Hat, Cloudflare, and the HFT literature all rank it #1.
- **Risk to MicroBlaze / syndrome-extraction:** LOW. Pure host config; does not change the timestamp point or harness -> apples-to-apples preserved. Trade-off: higher CPU (more IRQs) — irrelevant at the low pps of this bench (32 frames/ROI max).
- **Rank:** 5.

### H6 — RX IRQ affinity lock + stop `irqbalance` + RPS/RFS/XPS
- **Domain:** CPU / IRQ affinity / packet steering.
- **Source:** kernel "Scaling in the Linux Networking Stack" (https://docs.kernel.org/networking/scaling.html); kernel "SMP IRQ affinity" (https://docs.kernel.org/core-api/irq/irq-affinity.html); kernel-internals.org "IRQ Affinity and CPU Isolation" (https://kernel-internals.org/interrupts/irq-affinity/); oneuptime "How to Configure IRQ Affinity" (2026).
- **Theory / mechanism:** If the NIC RX IRQ fires on a different CPU than the measurement process, the softirq runs elsewhere and the skb timestamp is taken on another core; cache warmth + IPI/scheduling add tens-hundreds of us of jitter. Pinning the RX IRQ to the same core as the pinned process and the NAPI context minimizes the hardirq->softirq->timestamp gap. `irqbalance` must be stopped or it overwrites the pin. RPS (software steering for NICs with fewer queues than CPUs), RFS (steer to the CPU where the app socket last ran — cache-hot), and XPS (map CPUs to TX queues so TX completions happen on the app CPU) are the complementary software-steering knobs.
- **Methodological approach:** (a) `grep enp10s0 /proc/interrupts` to find RX IRQs. (b) For each: `echo 30 > /proc/irq/<n>/smp_affinity_list` (CPU 30, matching the harness `--cpu-pin 30`). (c) `sudo systemctl stop irqbalance && sudo systemctl disable irqbalance`. (d) RFS: `echo 4096 > /sys/class/net/enp10s0/queues/rx-0/rps_flow_cnt; echo 4096 > /proc/sys/net/core/rps_sock_flow_entries`. (e) XPS: `echo 30 > /sys/class/net/enp10s0/queues/tx-0/xps_cpus`. The harness docstring says IRQ pinning is "done by host-prep" — **verify it is actually on CPU 30 and irqbalance is stopped**; if it drifted, re-pin.
- **Expected improvement:** ~20-200 us (jitter reduction; median may drop modestly, p99 drops more). Reasoning: cross-core softirq + IPI is ~20-50 us; cache-cold timestamp path adds more. The kernel docs: "should be enabled when latency is a concern."
- **Justification:** IRQ affinity is the #2 textbook low-latency knob after coalescing. It is a prerequisite for H2/H3/H4 (busy-poll assumes the NAPI context is on the right core). RFS/XPS matter for the sideband TCP FIRE TX path.
- **Risk to MicroBlaze / syndrome-extraction:** NONE. Pure host-side. LOW effort. Verify-only if already applied.
- **Rank:** 6.

### H7 — `nohz_full` + `rcu_nocbs` + `isolcpus` on RX core
- **Domain:** CPU isolation / OS jitter reduction (kernel boot params).
- **Source:** Ubuntu "Tuning a real-time kernel" (https://ubuntu.com/blog/real-time-kernel-tuning); Dantali0n "LinuxCNC latency and jitter improvements with PREEMPT_RT" (2024, https://dantalion.nl/2024/09/29/linuxcnc-latency-jitter-kernel-parameter-tuning.html); ProteanOS "Real-Time Linux in 2026" (https://proteanos.com/doc/real-time-linux-preempt-rt-latency-2026/); ROS 2 RT WG "Build a Linux Real-Time kernel"; Chalmers thesis on PREEMPT_RT + NOHZ (https://odr.chalmers.se/bitstreams/ca5355ef-cdba-4463-98f5-28f062ce2d61/download).
- **Theory / mechanism:** These boot parameters remove the RX core from the general scheduler and kill OS jitter sources: (a) `isolcpus=managed_irq,domain,<core>` removes the core from the scheduler so only explicitly-pinned tasks run there (kernel 6.6+ needs `managed_irq,domain` form). (b) `nohz_full=<core>` makes the core tickless — no periodic timer interrupts when only one task runs. (c) `rcu_nocbs=<core> rcu_nocb_poll` offloads RCU callbacks to other cores so no RCU softirqs hit the RX core. (d) Optional `PREEMPT_RT` makes kernel spinlocks sleepable and threads IRQ handlers (hard real-time). Dantali0n measured latency in the "1000s of nanoseconds with jitter ~100 ns" range on tuned PREEMPT_RT.
- **Methodological approach:** Edit `/etc/default/grub`: `GRUB_CMDLINE_LINUX_DEFAULT="... isolcpus=managed_irq,domain,30 nohz_full=30 rcu_nocbs=30 rcu_nocb_poll irqaffinity=0-29 kthread_cpus=0-29 skew_tick=1 intel_pstate=disable idle=poll cpufreq.off=1 cpuidle.off=1 intel_idle.max_cstate=1 nowatchdog nosoftlockup"`. `update-grub && reboot`. Pin the harness process to CPU 30 (`taskset -c 30` or `sched_setaffinity`). **Caveat (amzn-drivers #312):** on `nohz_full` isolated cores, networking softirqs never fire — if using `napi_defer_hard_irqs` IRQ-defer, do NOT isolate the RX core; use pure busy-poll (H4) instead, or do not isolate.
- **Expected improvement:** ~50-500 us of *jitter* reduction (p99, not median). Reasoning: OS jitter (timer ticks, RCU, scheduler) can cause 100-500 us tail spikes on a vanilla kernel; isolation flattens these. The ProteanOS 2026 guide: "isolated cores handle only your real-time threads and their explicitly assigned IRQs."
- **Justification:** This is the HFT/telecom-grade OS jitter elimination stack. It does not lower the median much but dramatically tightens p99 — critical for a flat 5 ms that is likely jitter-bounded. It is the prerequisite for trusting any sub-ms measurement.
- **Risk to MicroBlaze / syndrome-extraction:** NONE. Pure host-side. MEDIUM operational risk: requires grub reboot; if misconfigured (e.g. isolating the wrong core, or isolating + IRQ-defer conflict per #312) the harness can hang or starve. Test on a non-bench boot first.
- **Rank:** 7.

### H8 — `performance` governor + cap C-states (`intel_idle.max_cstate=1`)
- **Domain:** CPU power management / C-states / frequency.
- **Source:** ProteanOS 2026 ("Disabling CPU frequency scaling and deep idle states eliminates two major sources of latency jitter"); Ubuntu RT tuning; Dantali0n 2024 (`intel_pstate=disable amd_pstate=disable idle=poll cpufreq.off=1 cpuidle.off=1 intel_idle.max_cstate=1`).
- **Theory / mechanism:** Deep C-states (C2/C3+) save power but add a wake latency of tens of us when a packet arrives (the CPU must transition back to C0). The `performance` governor pins frequency at max (avoids DVFS ramp delay). Capping C-states to C1 (`intel_idle.max_cstate=1`) keeps the core in a shallow idle that wakes in ~1-5 us. `idle=poll` (most aggressive) makes the core never enter C-states at all — it spins — which pairs naturally with busy-poll (H2/H4).
- **Methodological approach:** Governor (no reboot): `sudo cpupower frequency-set -g performance` or `echo performance | sudo tee /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor`. C-states (reboot): add `intel_idle.max_cstate=1` (or `idle=poll` + `cpuidle.off=1`) to grub cmdline.
- **Expected improvement:** ~20-100 us of jitter (p99). Reasoning: a C3->C0 transition is ~30-80 us on modern Intel; eliminating it removes that tail spike. The median is unaffected unless the core was deep-idling before the first frame.
- **Justification:** Power management is a well-documented source of network tail latency. Pairs with H7 (isolation) and H4 (busy-poll, which already spins the core so C-states are moot). The ProteanOS 2026 guide is the clearest recent statement.
- **Risk to MicroBlaze / syndrome-extraction:** NONE. Pure host-side. LOW risk. Governor change is reversible without reboot; C-state cap needs reboot.
- **Rank:** 8.

---

## 5. Detailed options — socket buffers / TCP / NUMA / recvmmsg (H11, H12, H13, H14)

### H11 — Socket buffer sizing (`rmem_max`/`wmem_max`/`tcp_rmem`/`netdev_max_backlog`)
- **Domain:** Kernel / skb queues / TCP auto-tuning.
- **Source:** Red Hat RHEL 6 perf guide "Optimized Network Settings"; Alibaba Cloud "Resolve TCP socket buffer overruns"; oneuptime "How to Tune TCP Buffer Sizes" (2026); `tcp(7)` man page (https://man7.org/linux/man-pages/man7/tcp.7.html); kernel `/proc/sys/net/core/` docs.
- **Theory / mechanism:** Socket receive buffers and the netdev backlog are queues between the NIC softirq and the app. If too small, packets drop at high burst rates -> retransmits -> latency spikes. Linux TCP auto-tunes buffers between `tcp_rmem` min/default/max, bounded by `rmem_max`. For the sideband TCP FIRE path (small) this is low-impact, but for large-ROI RoCE bursts the netdev backlog (`netdev_max_backlog`) and rxe internal skb queues can drop. The rule (oneuptime 2026): set max buffer to >= 2x Bandwidth-Delay Product. At 1GbE with ~1 ms RTT, BDP ~ 125 KB — so default `rmem_max` 212 KB is borderline; raising to 4-8 MB gives headroom.
- **Methodological approach:** `sysctl -w net.core.rmem_max=8388608 net.core.wmem_max=8388608 net.core.netdev_max_backlog=10000 net.ipv4.tcp_rmem="4096 262144 8388608" net.ipv4.tcp_wmem="4096 262144 8388608"`. Persist in `/etc/sysctl.d/`. **Do NOT** call `setsockopt(SO_RCVBUF)` — that disables auto-tuning (Alibaba doc).
- **Expected improvement:** ~0 us on median; prevents p99 spikes of 100 us-ms during large-ROI bursts. Reasoning: this is a *fidelity/throughput* optimizer, not a first-frame latency optimizer. It matters for `wire_total` (236 ms bulk) and for avoiding drops in the 18.9 MB ROI.
- **Justification:** Bufferbloat/drop prevention is standard. The default `rmem_max` (212 KB) is tuned for generic servers, not for sustained 1GbE bursts. Raising it is low-risk insurance for the large-ROI end of the 13-ROI sweep.
- **Risk to MicroBlaze / syndrome-extraction:** NONE. Pure host-side. LOW risk. Memory cost: ~16 MB per connection worst case — negligible on a bench PC.
- **Rank:** 11.

### H12 — `TCP_NODELAY` + `TCP_QUICKACK` + `TCP_CORK` discipline on sideband
- **Domain:** Kernel / TCP socket options (sideband FIRE trigger path).
- **Source:** Red Hat RHEL 8 RT "Improving network latency using TCP_NODELAY"; Red Hat RHEL 7 RT "TCP_NODELAY and Small Buffer Writes"; catonmat "What is TCP_CORK?" (https://catonmat.net/tcp-cork); catonmat "What is TCP_QUICKACK?" (https://catonmat.net/tcp-quickack); `tcp(7)` man page.
- **Theory / mechanism:** Three complementary TCP knobs for the sideband TCP FIRE trigger (host->FPGA, 16 B): (a) `TCP_NODELAY` disables Nagle's algorithm so the 16 B FIRE byte is sent immediately, not buffered for MSS-coalescing (Nagle can add up to 40 ms of delay for a single small write). (b) `TCP_QUICKACK` disables delayed-ACK on the *receive* side so the FPGA's lwIP gets prompt ACKs (lwIP's delayed-ACK default can stall the FIRE handshake). (c) `TCP_CORK` is the *manual* coalesce — cork, write header+payload, uncork to flush as one segment. `TCP_NODELAY` and `TCP_CORK` are mutually exclusive (Linux 2.6+ lets CORK take precedence when both set).
- **Methodological approach:** `setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one))` (already on per harness). **NEW:** add `TCP_QUICKACK` after each `recv` on the sideband socket (it's one-shot — re-set after each receive). For multi-part sideband writes, use `TCP_CORK` then uncork. The harness already sets `TCP_NODELAY`; add `TCP_QUICKACK`.
- **Expected improvement:** ~40 us-40 ms on the FIRE trigger round-trip (Nagle/delayed-ACK worst case). Reasoning: a single 16 B FIRE byte under Nagle + delayed-ACK can wait up to ~40 ms (Nagle waits for ACK, delayed-ACK waits 40-200 ms). With `TCP_NODELAY` already on, the main remaining win is `TCP_QUICKACK` for the FPGA->host ACK direction.
- **Justification:** The FIRE sideband is a classic request/response small-packet pattern — exactly where Nagle/delayed-ACK hurt most. Red Hat RT docs and the catonmat guides all prescribe this combination for low-latency control channels.
- **Risk to MicroBlaze / syndrome-extraction:** NONE. Pure host-side TCP. `TCP_QUICKACK` is one-shot and benign. `TCP_CORK` only affects the sideband, not the RoCE data path.
- **Rank:** 12.

### H13 — NUMA locality: pin process + IRQ + NIC on same NUMA node
- **Domain:** CPU / NUMA / PCIe topology.
- **Source:** Frank Denneman "PCIe Device NUMA Node Locality" (https://frankdenneman.ai/2020-01-10-pcie-device-numa-node-locality/); AlgoPoint "The Hidden Bottleneck in AI Clusters: PCIe, NUMA & GPU-NIC Locality" (2026); systemoverflow "NUMA Memory Locality and Cross-Socket Access Costs"; Oracle "Multi-NUMA Node Environments".
- **Theory / mechanism:** On a multi-socket PC, the NIC is physically wired to one CPU socket's PCIe root complex. If the measurement process or the RX IRQ lands on the *other* socket, every packet DMA + descriptor read crosses the inter-socket interconnect (UPI/Infinity Fabric), adding ~70-200 ns per access and, more importantly, *jitter* from interconnect contention. The systemoverflow data: local memory ~80-100 ns, remote ~150-300 ns (1.5-3x NUMA factor). Oracle: "If a NIC is assigned to NUMA Node 0, but the SBC process is on NUMA Node 1, every packet transfer incurs an inter-socket latency."
- **Methodological approach:** (a) `lspci -t` or `cat /sys/class/net/enp10s0/device/numa_node` to find the NIC's NUMA node. (b) `numactl --cpunodebind=<nic_node> --membind=<nic_node> <harness>` to pin the process. (c) Pin the RX IRQ (H6) to a core on the same NUMA node. (d) Verify with `numastat -p <pid>` that there are no remote accesses.
- **Expected improvement:** ~20-200 us of jitter (p99). Reasoning: cross-socket descriptor reads + DMA add ~70-200 ns per access, and a packet path has several; the cumulative jitter on a busy interconnect can spike to hundreds of us. This is a jitter (not median) optimizer.
- **Justification:** NUMA locality is the #1 overlooked host-networking jitter source on multi-socket systems. The AlgoPoint 2026 and Frank Denneman guides are the standard references. It is a prerequisite for trusting sub-ms measurements on a dual-socket bench PC.
- **Risk to MicroBlaze / syndrome-extraction:** NONE. Pure host-side. LOW effort. If the bench PC is single-socket, this is a no-op — verify topology first with `lscpu`.
- **Rank:** 13.

### H14 — `recvmmsg` + `MSG_DONTWAIT`/`MSG_WAITFORONE` batch receive
- **Domain:** Application / syscall batching.
- **Source:** `recvmmsg(2)` man page (https://man7.org/linux/man-pages/man2/recvmmsg.2.html); Ubuntu/Debian manpages.
- **Theory / mechanism:** `recvmmsg` receives up to `vlen` messages in a single syscall, amortizing the kernel-crossing overhead across a batch. `MSG_DONTWAIT` makes the call non-blocking (returns what's available immediately). `MSG_WAITFORONE` turns on `MSG_DONTWAIT` after the first message arrives — useful for a "wait for first, then drain" pattern. For a CQ-completion harness polling many completions per ROI, `recvmmsg` cuts N syscalls to 1.
- **Methodological approach:** Replace a `recv`/`recvmsg` loop with a `recvmmsg` loop in the CQ-based harness, with `MSG_DONTWAIT` and a batch of 32-64. **Caveat:** the `recvmmsg` timeout param has a known bug (blocks forever if vlen-1 arrive then none) — use `SO_RCVTIMEO` via `setsockopt` as a backstop, not the `timeout` arg.
- **Expected improvement:** ~1-5 us per saved syscall on the CQ harness; for a 32-completion ROI, ~30-150 us. Reasoning: a syscall is ~1-3 us; batching 32 saves ~30-90 us. This is a *throughput/overhead* optimizer, not a first-frame latency optimizer.
- **Justification:** `recvmmsg` is the standard syscall-batching primitive. It pairs with H1 (rxe fast_comp) and H3 (io_uring) as the "reduce per-completion overhead" family. Most relevant to `wpf_mean` (per-frame) and `wire_total` (bulk).
- **Risk to MicroBlaze / syndrome-extraction:** NONE. Pure host-side app code. LOW risk. The timeout bug is the only gotcha — work around with `SO_RCVTIMEO`.
- **Rank:** 14.

---

## 6. Detailed options — kernel-bypass / AF_XDP / BURST / GPUDirect / measurement (H15, H16, H17, H18)

### H15 — AF_XDP / XDP_REDIRECT zero-copy capture (methodology change)
- **Domain:** Kernel-bypass / eBPF / XDP (Linux 4.18+).
- **Source:** eBPF Docs "AF_XDP" (https://docs.ebpf.io/linux/concepts/af_xdp/); Red Hat Developer "Achieving high-performance, low-latency networking with XDP"; oneuptime "How to Configure AF_XDP" (2026); IJRPR "High IO Performance User Space Networking with eBPF/XDP and AF_XDP" (https://ijrpr.com/uploads/V6ISSUE8/IJRPR51974.pdf); ACM eBPF'25 "Performance Implications at the Intersection of AF_XDP and Programmable NICs" (Mole et al., 2025, https://cs.nyu.edu/~apanda/assets/papers/ebpf25.pdf); arXiv "Fast Userspace Networking for the Rest of Us" (Machnet, 2025, https://arxiv.org/html/2502.09281v1); DAMON'25 "A Wake-Up Call for Kernel-Bypass on Modern Hardware" (https://www.cs.cit.tum.de/fileadmin/w00cfj/dis/papers/damon25_wake_up_call.pdf).
- **Theory / mechanism:** XDP runs an eBPF program at the *earliest* kernel hook — inside the NIC driver's NAPI poll loop, *before* an skb is allocated. `bpf_redirect_map` to a `BPF_MAP_TYPE_XSKMAP` sends the packet to an AF_XDP socket (XSK) bound to a UMEM region in user space, bypassing the entire kernel network stack. With `XDP_ZEROCOPY` the NIC DMAs directly into the UMEM — zero copies. The Machnet paper (arXiv 2025): "DPDK achieves 4.1x and 5.6x lower latency at 99.9th percentile compared to AF_XDP ZC and Linux." DAMON'25: AF_XDP is "comparable to or worse than standard UDP" in typical DB scenarios where user-space processing is needed, but excellent when processing can stay in eBPF. The eBPF'25 paper shows eBPF extensibility reduces effort for FPGA-based NICs (OpenNIC).
- **Methodological approach:** Write an XDP program that redirects UDP/4791 (RoCEv2) frames to an XSK; the harness reads frames from the UMEM and timestamps them at the *XDP hook* (before skb alloc) instead of at softirq `__netif_receive_skb_core`. This moves the timestamp point earlier by the skb-alloc + stack-traversal cost.
- **Expected improvement:** ~5-30 us on the timestamp point (skb alloc + early stack traversal). **BUT** this is a *methodology change* — the new timestamp is not comparable to the tshark `frame.time_epoch`. Reasoning: AF_XDP zero-copy can reach 10-40 Mpps/core with sub-us per-packet overhead; the win is the earlier timestamp + no skb overhead.
- **Justification:** AF_XDP is the kernel-resident kernel-bypass path (vs DPDK which takes over the NIC entirely). It is the natural "next step" if H2/H3/H4 hit their floor. The eBPF'25 and Machnet papers are the 2025 academic state-of-the-art references.
- **Risk to MicroBlaze / syndrome-extraction:** NONE to FPGA. **HIGH to measurement comparability** — breaks apples-to-apples with prior tshark champion CSVs. This is a *future re-baseline* option, not for the current campaign. Also: zero-copy AF_XDP requires NIC flow-steering support (Machnet: "zero-copy AF_XDP requires flow-steering support in the NIC as a security measure") — verify the RTX A2000 NIC driver supports it.
- **Rank:** 15.

### H16 — BURST user-space Soft-RDMA (DPDK data plane) — future path
- **Domain:** Kernel-bypass / user-space RDMA stack.
- **Source:** USENIX NSDI'26 "BURST: Seeking High-performance, Interoperability and Scalability in Soft-RDMA" (Shen et al., 2026, https://www.usenix.org/conference/nsdi26/presentation/shen); Soft-RoCE whitepaper; NVIDIA "HowTo Configure Soft-RoCE".
- **Theory / mechanism:** BURST (ByteDance/Hunan, NSDI 2026) is a user-space software RDMA stack that replaces kernel rxe. It runs as an independent process, maintains full RDMA Verbs API compatibility (unmodified apps), uses a lock-free DPDK data plane for line-rate packet processing, Intel DSA for CPU offload, and a kernel-bypass connection manager. Results: **98.7% line-rate on 400G NICs; 3.2-6.3x throughput improvement over kernel RXE; LLM inference latency to 25.2% of TCP's; connection setup 12x faster than native RDMA CM.** The motivation: "Existing software RDMA solutions, RXE (SoftRoCE implementation in Linux kernel), suffer from prohibitive CPU overhead, making them unsuitable for high-speed networks."
- **Methodological approach:** Replace `rdma_rxe` with BURST on the host. This is a *major* stack change — the harness would use BURST's Verbs provider instead of `librxe`. Not viable for the current campaign (BURST is research-stage, 2026, not packaged for the bench distro).
- **Expected improvement:** Per BURST paper, 3-6x throughput and large latency reduction over kernel rxe. **Speculation flag:** BURST targets 400G NICs and LLM inference; the 1GbE AXKU15 link is wire-bound at 151 ms for 18.9 MB, so the throughput win is capped by the link. The *latency* win (per-verb fixed overhead) could still help the 5 ms flat term if BURST's per-verb overhead is lower than rxe's.
- **Justification:** BURST is the 2026 academic frontier for software RDMA. It is the strongest published evidence that kernel rxe has a large fixed CPU-overhead headroom. Listed as a *future path* — if the campaign exhausts kernel-side knobs (H1-H14) and still needs more, BURST is the next leap.
- **Risk to MicroBlaze / syndrome-extraction:** NONE to FPGA (wire protocol is RoCEv2 either way). **HIGH effort/availability** — BURST is not a packaged distro component. **Speculation** on the 1GbE applicability.
- **Rank:** 16.

### H17 — GPUDirect RDMA — N/A for rxe (hardware-offload only)
- **Domain:** GPU / RDMA.
- **Source:** Emergentmind "GPU Direct RDMA Overview" (https://www.emergentmind.com/topics/gpu-direct-rdma); WEKA "What is GPUDirect RDMA?"; eizorugged "Understanding RDMA: Deploying GPUs with NVIDIA GPUDirect"; NVIDIA ConnectX-4 forum thread.
- **Theory / mechanism:** GPUDirect RDMA enables direct DMA between GPU memory and the NIC, bypassing CPU + system memory, halving small-message latency (8.2 us vs 17.4 us CPU-mediated IB per Ammendola 2013). **Critically: it requires a hardware RDMA NIC (RNIC)** — Soft-RoCE (rxe) is a software implementation that "lacks the hardware offload capabilities required for true zero-copy GPU transfers" (Emergentmind). GPUDirect is a *peer* to hardware RoCE, not to rxe.
- **Methodological approach:** N/A for the current rxe-based campaign. Only relevant if the host later upgrades to a hardware RoCE NIC (ConnectX) AND the syndrome-extraction pipeline moves to a GPU.
- **Expected improvement:** N/A for rxe. If hardware RoCE + GPU: ~2x small-message latency reduction and removal of a CPU-staging copy.
- **Justification:** Documented here to *rule out* GPUDirect for the current rxe path and to flag it as a future option if the host NIC changes. The eizorugged Condor AGX-ORIN + ConnectX-7 + GPUDirect RoCE example is the closest production analog.
- **Risk to MicroBlaze / syndrome-extraction:** NONE (not applicable). If adopted later with hardware RoCE, the FPGA RoCEv2-lite wire protocol is unchanged — only the host NIC changes.
- **Rank:** 17 (N/A for now).

### H18 — netstacklat eBPF monitoring for measurement fidelity
- **Domain:** Measurement / eBPF observability.
- **Source:** arXiv "Waiting at the front door: Continuous monitoring of latency in the host network stack" (Sundberg et al., 2026, https://arxiv.org/pdf/2606.02057); Red Hat Developer "Boosting speed: Use eBPF and netstacklat to troubleshoot latency" (2026, https://developers.redhat.com/articles/2026/04/29/boosting-speed-use-ebpf-and-netstacklat-troubleshoot-latency).
- **Theory / mechanism:** netstacklat attaches eBPF probes at multiple kernel network-stack points (ip-start, tcp-start, tcp-socket-enqueued, tcp-socket-read) and uses `SOF_TIMESTAMPING_RX_SOFTWARE` to timestamp each packet early, then computes per-point latency via exponential base-2 histograms. Overhead <6% tail-latency inflation (vs >100% for prior tools). Deployed in Cloudflare's global CDN. It *decomposes* the host RX latency budget into per-stage terms — exactly the diagnostic needed to know which of H1-H14 is the binding constraint.
- **Methodological approach:** Run netstacklat alongside the harness to measure where the 5 ms `observed_oneway` actually sits (NIC->softirq? softirq->rxe? rxe->CQ? CQ->app?). Use its histograms to confirm whether H5 (coalescing), H2 (busy-poll), or H1 (rxe fast_comp) is the right lever.
- **Expected improvement:** 0 us direct; it is a *measurement* tool. Indirect value: it tells you which knob to turn, avoiding wasted effort. The Red Hat article: "great for detecting when your 99th percentile jumps from a handful of microseconds to multiple seconds."
- **Justification:** Before applying H1-H14 blindly, netstacklat decomposes the host latency so the campaign applies the highest-impact knob first. It is the 2026 state-of-the-art for this exact question. The arXiv paper is the primary academic source.
- **Risk to MicroBlaze / syndrome-extraction:** NONE. Pure host-side observability. LOW risk (eBPF is sandboxed; <6% overhead).
- **Rank:** 18 (enabler, not a direct optimizer).

---

## 7. Academic context — adjacent literature (not direct knobs, but informs methodology)

### 7.1 RDMA doorbell batching (HFT + LLM dispatch, 2024-2025)
- **Source:** Sekwon Lee "RDMA Doorbell Batching" (https://sekwonlee.github.io/posts/2024/07/rdma-doorbell-batching/); arXiv 2510.27656 (DeepEP-style WR chaining via `next` pointer, IBV_ACCESS_RELAXED_ORDERING); Scholar-Press "RDMA-based Zero-Copy Message Middleware for HFT" (2025).
- **Relevance:** Doorbell batching reduces MMIO doorbell-ring count by linking up to 4 WRs via `ibv_send_wr.next`. This is a *local* (host) optimization complementary to network round-trip reduction. The HFT paper recommends *adaptive* batch thresholds (8-16 msgs stable, 1-4 msgs volatile) to bound queueing delay vs p99 latency. **For the AXKU15 campaign:** the FPGA-side doorbell FSM (KCU116 champion) is the analog; on the host side, if the harness posts many Recv WRs, batching them into fewer doorbells cuts per-WR overhead. This is a *host-side* lever that pairs with H1 (rxe fast_comp) and H14 (recvmmsg).
- **Expected delta:** ~1-5 us per saved doorbell ring (MMIO write is ~1-3 us). Speculation: not isolated for rxe specifically.

### 7.2 FELIX / GBT-FPGA — HEP detector readout with RDMA (ATLAS, 2018-2024)
- **Source:** INSPIRE "FELIX: The New Readout System for the ATLAS Detector" (https://inspirehep.net/literature/1793681); FELIX RealTime 2018 slides (https://indico.global/event/6795/contributions/56827/attachments/28636/50149/FELIX_21thRealTimeConference_JUN2018_vz.pdf); arXiv "Optimization on fixed low latency implementation of the GBT core in FPGA" (https://arxiv.org/abs/1608.08916); IOP "FELIX" (https://iopscience.iop.org/article/10.1088/1748-0221/17/05/C05022).
- **Relevance:** FELIX is the closest production analog to the AXKU15 campaign — an FPGA (Kintex UltraScale) PCIe card that routes detector data to a commodity network, using GBT-FPGA IP cores with *fixed low latency* (Tx 27.8-32 ns, Rx 43.9-56.4 ns) and actively studying RDMA to replace TCP/IP ("RDMA completely eliminates the copy. RDMA technology is already supported by NetIO and being actively studied by the FELIX team... Measurements show significantly reduced CPU consumption"). The GBT-FPGA optimization paper is the canonical reference for fixed-latency FPGA link encoding.
- **Methodological lesson:** FELIX's approach — separate the *fixed-latency trigger path* (GBT, hardware) from the *data path* (RDMA, software) — mirrors the AXKU15 split between the RoCEv2-lite data path and the syndrome-extraction control path. The FELIX team's TCP->RDMA migration evidence (reduced CPU, eliminated copy) directly motivates the AXKU15 rxe path. **This is the strongest "RDMA-over-Ethernet for detector readout is a proven pattern" justification.**

### 7.3 TCP Small Queues (TSQ) — transmit-side latency spikes (2026)
- **Source:** didi-thesysadmin "TCP Small Queues and Latency Spikes in Linux" (https://didi-thesysadmin.com/2026/05/01/tcp-small-queues-latency-linux/).
- **Relevance:** TSQ is a per-socket TX limiter that can cause burst-stall patterns and p99+ latency spikes when misaligned with the workload. For the sideband TCP FIRE path, if the harness does large writes, TSQ can induce jitter. Monitor `TCPWriteQueueLimit` / `TCPCorking` counters. **For the AXKU15 campaign:** the sideband FIRE is 16 B (tiny), so TSQ is unlikely to bite, but verify if large-ROI sideband acks are used.

### 7.4 TuxBot — LLM-based OS tuning (2026)
- **Source:** arXiv "TuxBot: Semantic-Aware Online OS Tuning with Large Language Models" (https://arxiv.org/html/2605.15026v2).
- **Relevance:** TuxBot shows that the 8 core Linux latency knobs (CFS `min_granularity_ns`/`latency_ns`/`wakeup_granularity_ns`/`migration_cost_ns`, `cstate_max`, `napi_busy_poll`, `min_perf_pct`/`max_perf_pct`) are *coupled* — e.g. "aggressive NAPI polling can negate deeper idle-state savings." This warns that H2 (busy-poll) + H8 (C-states) interact: busy-polling already pins the core at C0, so capping C-states is redundant when busy-poll is on. **Methodological lesson:** tune knobs in *groups*, not independently, and measure the combination.

### 7.5 HeteroPod U-NAPI — user-space NAPI (2025)
- **Source:** arXiv "HeteroPod: XPU-Accelerated Infrastructure Offloading" (https://arxiv.org/html/2503.23952v1).
- **Relevance:** HeteroPod's U-NAPI is a user-space adaptation of Linux NAPI that "dynamically switches between interrupt and polling modes based on traffic patterns, mirroring NAPI's adaptive behavior." This is the *future* of H4 (threaded NAPI) — moving the poll loop into user space. Relevant only if the campaign later moves to a kernel-bypass stack (H15/H16).

### 7.6 KeepON — deterministic traffic on standard NICs (2025)
- **Source:** arXiv "Supporting Deterministic Traffic on Standard NICs" (https://arxiv.org/html/2506.17877v1).
- **Relevance:** KeepON achieves 2.9 ns PDV / 3.7 ns inter-arrival jitter on standard NICs by reworking the driver model — 4x better than hardware-scheduling offload. **For the AXKU15 campaign:** this is the extreme of determinism (ns-level), far beyond the 5 ms target. It informs the *methodology* of measuring jitter, not a practical knob here.

---

## 8. Top 5 ideas with expected deltas (executive summary)

| Rank | Idea | Expected delta | Confidence | Effort | Why top-5 |
|:----:|------|-----------------|:----------:|--------|-----------|
| 1 | **H1: rxe `fast_comp/req/resp/arb` tasklet-as-subroutine** | ~5-30 us/verb on CQ harness | Medium (man page says "reduce latency"; no published isolated benchmark) | Medium (rmmod+reload rxe, set 4 sysfs) | Most direct rxe-internal knob; targets the CQ-harness completion term; zero FPGA risk |
| 2 | **H2: epoll `EPIOCSPARAMS` + `SO_PREFER_BUSY_POLL` + IRQ suspend** | ~50-300 us on tshark `observed_oneway` | High (LWN: 2.7x throughput + better p99; Fastly production) | Medium (harness rewrite to epoll; kernel >=6.1, >=6.10 for IRQ suspend) | 2024 state-of-the-art busy-poll; directly targets the NAPI term inside the tshark timestamp |
| 3 | **H3: io_uring NAPI busy-poll (`IORING_REGISTER_NAPI` + SQPOLL)** | ~15-50 us RTT-equivalent; eliminates hardirq->softirq wake | High (published 55->38 us RTT; arXiv DBMS confirms DeferTR+NAPI best) | High (harness rewrite to liburing; subtle tuning per liburing #1190) | Lowest-latency kernel-resident path; natural successor to H2 |
| 4 | **H4: Threaded NAPI busy-poll kthread pinned to RX core** | ~100-300 us on tshark `observed_oneway` | Medium-High (kernel docs; amzn #312 production confirm) | Medium (sysfs/netlink; kernel >=6.1; full core at 100%) | Kernel's built-in DPDK-equivalent; eliminates both hardirq AND softirq wake |
| 5 | **H5: ethtool RX coalescing off (`rx-usecs 0 rx-frames 1`)** | ~50-250 us on tshark `observed_oneway` | High (Red Hat, Cloudflare, HFT all rank #1) | Low (one ethtool command) | Textbook first knob; pure fixed-delay term on first frame; verify current value first |

**Honest aggregate:** H1+H2+H4+H5 together could plausibly remove ~200-600 us from the 5 ms `observed_oneway` (tshark harness) and ~5-30 us/verb (CQ harness). The remaining ~4 ms is FPGA-side (FIRE->first-frame), owned by the silicon loop. Host-side tuning is necessary but not sufficient to reach < 2 ms — it shrinks the host RX term, hardens measurement fidelity, and (for the CQ harness) unlocks larger rxe wins.

---

## 9. Sources cited (consolidated)

**Kernel docs:** NAPI (https://docs.kernel.org/networking/napi.html); Scaling (https://docs.kernel.org/networking/scaling.html); SMP IRQ affinity (https://docs.kernel.org/core-api/irq/irq-affinity.html); sysctl/net (https://docs.kernel.org/admin-guide/sysctl/net.html); AF_XDP (https://www.kernel.org/doc/html/next/networking/af_xdp.html).
**Man pages:** rxe(7) (https://man7.org/linux/man-pages/man7/rxe.7.html); tcp(7) (https://man7.org/linux/man-pages/man7/tcp.7.html); recvmmsg(2) (https://man7.org/linux/man-pages/man2/recvmmsg.2.html).
**LWN:** Suspend IRQs (https://lwn.net/Articles/997491/); preferred busy-poll (https://lwn.net/Articles/837010/); threaded NAPI busy-poll (https://lwn.net/Articles/1034942/); io_uring NAPI (https://lwn.net/Articles/934031/).
**Academic (2024-2026):** BURST NSDI'26 (https://www.usenix.org/conference/nsdi26/presentation/shen); netstacklat arXiv 2026 (https://arxiv.org/pdf/2606.02057); io_uring DBMS arXiv 2025 (https://arxiv.org/html/2512.04859v2); Machnet arXiv 2025 (https://arxiv.org/html/2502.09281v1); DAMON'25 (https://www.cs.cit.tum.de/fileadmin/w00cfj/dis/papers/damon25_wake_up_call.pdf); eBPF'25 AF_XDP+NICs (https://cs.nyu.edu/~apanda/assets/papers/ebpf25.pdf); TuxBot arXiv 2026 (https://arxiv.org/html/2605.15026v2); HeteroPod arXiv 2025 (https://arxiv.org/html/2503.23952v1); KeepON arXiv 2025 (https://arxiv.org/html/2506.17877v1); GBT-FPGA arXiv 2016 (https://arxiv.org/abs/1608.08916); FELIX INSPIRE (https://inspirehep.net/literature/1793681); HFT RDMA middleware Scholar-Press 2025.
**Vendor/blogs:** NVIDIA Soft-RoCE (https://enterprise-support.nvidia.com/s/article/howto-configure-soft-roce); Soft-RoCE whitepaper (https://www.roceinitiative.org/wp-content/uploads/2016/11/SoftRoCE_Paper_FINAL.pdf); Red Hat RHEL 8/10 RT tuning; Cloudflare low-latency 10GbE (https://blog.cloudflare.com/how-to-achieve-low-latency/); Cloudflare epoll busy-poll netdev 0x18; Aniket Kumar OS tuning; Frank Denneman NUMA; catonmat TCP_CORK/QUICKACK.
**Practitioner issues:** amzn-drivers #312 (ENA NAPI busy-poll); liburing #1190 (RCU/SQPOLL tuning).

---

## 10. Speculation flags and gaps

- **H1 (fast_comp/req/resp/arb):** man page says "reduce latency" but no published benchmark isolates these four knobs. The 5-30 us/verb range is inferred from generic tasklet-scheduling costs, not rxe-specific measurement. **Action: benchmark with `ibv_rc_pingpong` before/after on the bench PC.**
- **H3 (io_uring):** the 55->38 us figure is a microbenchmark RTT, not a first-frame `observed_oneway`. The win on the tshark harness is the softirq-wake component only. **Action: port harness to liburing and measure.**
- **H9 (crc_disable):** magnitude inferred from CRC32 throughput, not rxe-specific. **Action: verify FPGA RoCEv2-lite does not enforce ICRC before production use.**
- **H16 (BURST):** targets 400G NICs/LLM; 1GbE wire-bound applicability is speculative. **Action: only consider if kernel-side knobs are exhausted.**
- **All host knobs:** the 5 ms is *flat across payloads*, so it is a fixed per-operation overhead, ~4 ms of which is FPGA-side. Host tuning alone cannot reach < 2 ms. **Action: coordinate with the silicon loop's R2/R3/R4 for the FPGA-side term.**

**End of notes.**
