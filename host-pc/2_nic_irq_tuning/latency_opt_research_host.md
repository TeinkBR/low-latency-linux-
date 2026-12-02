# Host-side / Soft-RoCE / kernel latency optimization research

**Date:** 2026-07-22
**Scope:** READ-ONLY research (kernel docs, published literature, repo). No JTAG, no silicon, no git commit.
**Target:** reduce `observed_oneway` (champion v2_mux2 ≈ 5 ms) toward < 2 ms, and protect measurement fidelity.
**Baseline (champion):** `results/rocev2_opt_v2mux2_run3_20260722.csv` — `observed_oneway` ≈ 4966–5011 µs **flat across all 13 payloads** (8 B → 18.9 MB); `wire_total` scales 27 µs → 228 ms.
**Harness:** `build/measure_wire_latency.py` (tshark) + `build/measure_oneway_latency.py` (CQ busy-poll).

---

## 0. The one insight that drives everything

The champion CSV columns (`roi_name,payload_bytes,chunks,frames_captured,observed_oneway_us,wire_per_frame_us,wire_total_us,theoretical_floor_us`) **exactly match `measure_wire_latency.py`'s CSV header**, not `measure_oneway_latency.py`'s. So the 5 ms `observed_oneway` is:

```
observed_oneway = tshark(frame.time_epoch of FIRST UDP/4791 frame) - host_FIRE_send (MONOTONIC→REALTIME)
```

Two consequences:

1. **tshark timestamps at the kernel NAPI softirq** (`__netif_receive_skb_core` sets `skb->tstamp` via `ktime_get_real_ns()`; `SO_TIMESTAMPNS` software mode, no hwtstamp configured in the harness). So **NAPI scheduling latency (hardirq→softirq wake) IS inside the 5 ms**, but **rxe/CQ completion processing is NOT** (AF_PACKET clones the skb before rxe's tasklet runs). Therefore:
   - NAPI / IRQ-affinity / coalescing / busy-poll knobs **do** reduce the tshark-measured `observed_oneway` (they move the softirq timestamp earlier).
   - rxe-internal knobs (`fast_comp`, `crc_disable`, CQ busy-poll) do **NOT** reduce the tshark `observed_oneway` — they only help the *other* harness (`measure_oneway_latency.py`, CQ-based). Those are flagged below as **methodology-changing**.

2. **The 5 ms is flat across payloads** → it is a **fixed per-operation overhead**, not wire serialization. Decomposition (best estimate from repo evidence):
   - TCP sideband FIRE TX (host→FPGA, 16 B over 1GbE) + FPGA lwIP TCP RX parse: ~hundreds of µs
   - **FPGA firmware FIRE→first-RoCE-frame** (doorbell FSM + DMA + `axis_pack` 74+N cyc @ 100 MHz): **likely the bulk** — the v2_mux2 RTL fix already cut ~9.2 ms→~5 ms (per `reports/phase1_summary.md`), i.e. ~4 ms of the original was FPGA-side.
   - Wire transit back (first frame ~2 µs) + host NAPI softirq wake → tshark timestamp: ~50–500 µs (the only part host RX tuning can shrink)

**Honest verdict:** host-side tuning alone is unlikely to reach < 2 ms. Realistic host headroom is **~100–800 µs** (NAPI/IRQ/coalescing/C-states). The remaining ~4 ms is FPGA-side (FIRE→first-frame), owned by the silicon loop's R2/R3/R4 (`axku15_6h_optimization_prep.md`). The options below are still worth doing — they shrink the host RX term, harden measurement fidelity, and (for the CQ-based harness) unlock larger rxe wins.

---

## 1. Already applied (per harness docstring — do not re-apply)

| Knob | Value | Source |
|------|-------|--------|
| `net.core.busy_poll` / `net.core.busy_read` | 50 µs | host-prep; `measure_oneway_latency.py:22-28` |
| NIC RX IRQ affinity | pinned to CPU 30 | host-prep; `--cpu-pin 30` "matches IRQ pinning" |
| Process CPU pin | CPU 30 (`sched_setaffinity`) | `measure_oneway_latency.py:256-271,648` |
| `SO_BUSY_POLL` on sideband TCP socket | 50 µs | `measure_oneway_latency.py:243-254,466-467` |
| `TCP_NODELAY` on sideband socket | on | `measure_oneway_latency.py:465` |
| tshark BPF capture filter | `udp port 4791 and host 192.168.10.50` | `measure_wire_latency.py:65` |
| Clock offset REALTIME−MONOTONIC | 64-sample median | `measure_wire_latency.py:51-61` |

---

## 2. Ranking table (1 = highest impact / lowest effort)

| # | Option | Domain | Helps tshark `observed_oneway`? | Effort | Risk | Rank |
|---|--------|--------|:---:|--------|------|:---:|
| O1 | ethtool RX coalescing off (`rx-usecs 0 rx-frames 1`, adaptive-rx off) | Kernel/NAPI | YES | low (ethtool) | low | 1 |
| O2 | Lock NIC RX IRQ to CPU 30 + stop `irqbalance` | CPU/IRQ | YES | low (sysfs) | low | 2 |
| O3 | Threaded NAPI + busy-poll kthread pinned to CPU 30 (≥5.11/6.1) | Kernel/NAPI | YES | medium (sysfs+sysctl) | medium | 3 |
| O4 | Bump `busy_poll`/`busy_read` 50→120 µs + `SO_PREFER_BUSY_POLL` on sideband | Kernel/NAPI | YES | low (sysctl) | low | 4 |
| O5 | CPU governor `performance` + cap C-states (`intel_idle.max_cstate=1`) | CPU/power | YES (jitter) | low (no reboot for governor; reboot for cstate) | low | 5 |
| O6 | `nohz_full` + `rcu_nocbs` + `isolcpus` on CPU 30 | CPU/isolation | YES (jitter) | high (grub reboot) | medium | 6 |
| O7 | tshark `-B` buffer ↑ + `-s` snaplen ↓ (e.g. 128 B) | Measurement | NO (fidelity) | low (cmdline) | none (neutral) | 7 |
| O8 | `rmem_max`/`wmem_max`/`netdev_max_backlog` ↑ | Kernel/skb | NO (large-ROI fidelity) | low (sysctl) | low | 8 |
| O9 | XPS: pin sideband TX queue to CPU 30 | Kernel/TX | YES (small, FIRE TX) | low (sysfs) | low | 9 |
| O10 | **[METHODOLOGY CHANGE]** AF_XDP / XDP_REDIRECT capture instead of tshark | Measurement | YES (earlier ts) | high | **HIGH — breaks apples-to-apples** | 10 |
| O11 | **[METHODOLOGY CHANGE]** rxe `fast_comp`/`fast_req`/`fast_resp`/`fast_arb` tasklet-as-subroutine | Soft-RoCE | NO (tshark); YES (CQ-harness) | medium (rmmod+reload rxe) | **HIGH — drops rxe0; different harness** | 11 |
| O12 | **[METHODOLOGY CHANGE]** rxe `crc_disable` + `rxe_cfg crc disable` | Soft-RoCE | NO (tshark); YES (CQ-harness) | low (rxe_cfg) | medium (FPGA ICRC interop) | 12 |

Options marked **[METHODOLOGY CHANGE]** either switch the timestamp point or the harness — they **break** apples-to-apples comparison with the prior tshark champion CSVs. They are listed for completeness and for a *future* re-baseline, not for the current campaign.

---

## 3. Detailed options

### O1 — ethtool RX interrupt coalescing off (lowest-latency RX IRQ)
- **Domain:** Kernel networking / NAPI / NIC driver.
- **Source:** `ethtool -C` semantics; Packagecloud "Monitoring and Tuning the Linux Networking Stack" (https://blog.packagecloud.io/monitoring-tuning-linux-networking-stack-receiving-data/); lucaberton Linux NIC Tuning table "Tuned (Latency): Coalescing 0 usecs, 1 frame".
- **Mechanism:** RX coalescing delays the hardirq until `rx-usecs` elapse or `rx-frames` arrive. For a single first-frame event (the FIRE→first-RoCE-frame is a low-rate, burst-of-1 event), coalescing adds up to `rx-usecs` (often 50–250 µs default) of pure wait before NAPI is scheduled → before the tshark `skb->tstamp` is taken. Setting `rx-usecs 0 rx-frames 1` and `adaptive-rx off` makes the hardirq fire immediately on the first frame, pulling the softirq/timestamp earlier by up to the coalesce budget.
- **Expected improvement:** ~50–250 µs (whatever the current `rx-usecs` is). Reasoning: the 5 ms is fixed overhead; the NIC coalesce delay is a fixed additive term on the first frame. This is the single most likely host-side term > 100 µs.
- **Implementation:** `sudo ethtool -C enp10s0 adaptive-rx off rx-usecs 0 rx-frames 1 tx-usecs 0 tx-frames 1` (verify with `ethtool -c enp10s0`). One shell command; idempotent. Add to host-prep.
- **Risk:** LOW. Pure host config; does not change the timestamp point or harness → **apples-to-apples preserved**. Trade-off: higher CPU (more IRQs) — irrelevant at the low pps of this bench (32 frames/ROI max).
- **Rank:** 1

### O2 — Lock NIC RX IRQ to CPU 30 + stop `irqbalance`
- **Domain:** CPU / IRQ affinity.
- **Source:** kernel `/proc/irq/<n>/smp_affinity`; Packagecloud "Adjusting IRQ affinities"; oneuptime blog "How to Configure IRQ Affinity" (2026).
- **Mechanism:** If the NIC RX IRQ fires on a different CPU than the measurement process (CPU 30), the softirq runs elsewhere and the skb timestamp is taken on another core; cache warmth + IPI/scheduling add tens–hundreds of µs of jitter. Pinning the RX IRQ to CPU 30 (same core as the pinned process and, by extension, the NAPI context that timestamps the frame) minimizes the hardirq→softirq→timestamp gap. `irqbalance` must be stopped or it overwrites the pin.
- **Expected improvement:** ~20–200 µs (jitter reduction; the median may drop modestly, p99 drops more). The harness docstring says IRQ pinning is "done by the host-prep" — **verify it is actually on CPU 30 and that irqbalance is stopped**; if it drifted, re-pin.
- **Implementation:** find IRQs: `grep enp10s0 /proc/interrupts`; for each, `echo 30 > /proc/irq/<n>/smp_affinity` (mask `04000000` for CPU 30) and `sudo systemctl stop irqbalance && sudo systemctl disable irqbalance`.
- **Risk:** LOW. Same harness/timestamp point → **apples-to-apples preserved**. Verify-only if already applied.
- **Rank:** 2

### O3 — Threaded NAPI + busy-poll kthread pinned to CPU 30 (kernel ≥5.11, best ≥6.1)
- **Domain:** Kernel networking / NAPI.
- **Source:** kernel NAPI docs (https://docs.kernel.org/networking/napi.html) "threaded polling of NAPI" + "threaded busy polling"; Amer Ather "Optimizing Linux Networking: The New Interrupt Suppression Mechanism" (Linux 6.1+ `irq_suspend_timeout` + `EPIOCSPARAMS`).
- **Mechanism:** Threaded NAPI moves the NAPI poll loop out of softirq into a dedicated per-queue kthread that can be CPU-pinned and run busy-polling with IRQs masked. This eliminates the hardirq→softirq wake latency for the first frame entirely (the kthread is already polling). Stronger than the global `busy_poll` sysctl because it dedicates a core to the queue.
- **Expected improvement:** ~100–300 µs (removes softirq wake scheduling). Reasoning: this is the most aggressive NAPI latency knob; it targets exactly the hardirq→softirq term that the tshark timestamp captures.
- **Implementation:** `echo 2 > /sys/class/net/enp10s0/queues/rx-0/napi_defer_hard_irqs` (or the threaded path: `echo 1 > .../napi_threaded` + pin the kthread `napi/<iface>-rx-0` to CPU 30 via `/proc/<pid>/...` or `ps`). Requires kernel ≥5.11 for threaded NAPI; ≥6.1 for `irq_suspend_timeout`/`SO_PREFER_BUSY_POLL` IRQ-masking pledge.
- **Risk:** MEDIUM. Same harness/timestamp point → **apples-to-apples preserved**. But: (a) needs a recent kernel (check `uname -r`); (b) dedicating a kthread to busy-poll consumes a full core; (c) if the RTX A2000 NIC driver (likely `r8169`/`igb`/`mlx5`?) lacks threaded-NAPI support, the sysfs knob is absent. Verify the knob exists before relying on it.
- **Rank:** 3

### O4 — Bump `busy_poll`/`busy_read` 50→120 µs + `SO_PREFER_BUSY_POLL` on sideband
- **Domain:** Kernel networking / NAPI busy-poll.
- **Source:** kernel `/proc/sys/net/core/busy_poll` docs (https://www.kernel.org/doc/html/latest/admin-guide/sysctl/net.html): "value of 50 is recommended"; NAPI docs `SO_PREFER_BUSY_POLL` + `SO_BUSY_POLL_BUDGET`.
- **Mechanism:** `busy_poll`/`busy_read` (already 50 µs) set how long socket/poll calls busy-loop in NAPI before yielding. Raising to ~120 µs keeps the NAPI context hot longer, reducing the probability that the first RoCE frame arrives during a yielded (non-polling) window. `SO_PREFER_BUSY_POLL` (newer) pledges the app will poll periodically so the driver keeps IRQs masked — a stronger, app-directed version of the sysctl. The sideband TCP socket already sets `SO_BUSY_POLL`; adding `SO_PREFER_BUSY_POLL` is incremental.
- **Expected improvement:** ~20–100 µs (marginal over the already-applied 50 µs). Diminishing returns; mainly reduces p99 jitter.
- **Implementation:** `sudo sysctl -w net.core.busy_poll=120 net.core.busy_read=120`; in `Sideband.establish()` add `sock.setsockopt(SOL_SOCKET, SO_PREFER_BUSY_POLL, 1)` (constant ~185 on recent kernels — verify). Low effort.
- **Risk:** LOW. Same harness/timestamp point → **apples-to-apples preserved**. More CPU burn on the sideband socket (acceptable).
- **Rank:** 4

### O5 — CPU governor `performance` + cap C-states (`intel_idle.max_cstate=1`)
- **Domain:** CPU / power management.
- **Source:** CubePath "Extreme Performance Tuning for Low-Latency"; SUSE Edge telco config; kernel CPU Isolation docs (https://docs.kernel.org/admin-guide/cpu-isolation.html) "Deep C-states may result in latency issues upon wake-up".
- **Mechanism:** If CPU 30 drops into a deep C-state between FIRE-send and frame-arrival, the wake latency (tens–>100 µs for deep C-states) is added to the hardirq→softirq path → added to the tshark timestamp. `performance` governor pins frequency; capping C-states keeps the core in C0/C1 so wake is near-instant.
- **Expected improvement:** ~10–100 µs (jitter/p99 more than median). The 5 ms flatness suggests C-state wake is not the dominant term, but it is a free jitter reduction.
- **Implementation:** governor (no reboot): `echo performance | sudo tee /sys/devices/system/cpu/cpu30/cpufreq/scaling_governor` (and all cpus). C-states (reboot): add `intel_idle.max_cstate=1 processor.max_cstate=1` to grub `GRUB_CMDLINE_LINUX`, or at runtime `echo 1 | sudo tee /sys/devices/system/cpu/cpu*/cpuidle/state*/disable` per state.
- **Risk:** LOW. Same harness/timestamp point → **apples-to-apples preserved**. Governor change is reversible; C-state cap needs a reboot (so batch with O6 if rebooting anyway). More power draw.
- **Rank:** 5

### O6 — `nohz_full` + `rcu_nocbs` + `isolcpus` on CPU 30 (full dynticks isolation)
- **Domain:** CPU isolation.
- **Source:** Nikhil Padala "CPU Isolation for HFT: The isolcpus Lie" (isolcpus alone is insufficient — need all three); kernel CPU Isolation docs (https://docs.kernel.org/admin-guide/cpu-isolation.html).
- **Mechanism:** `isolcpus=30` alone only removes scheduler load-balancing; the timer tick (CONFIG_HZ, ~250/1000 Hz → 1–4 ms periodic jitter) and RCU callbacks still fire on CPU 30. `nohz_full=30` stops the timer tick when only one task runs; `rcu_nocbs=30` offloads RCU callbacks to housekeeping cores. Together they make CPU 30 deterministic for the busy-poll loop.
- **Expected improvement:** ~1–5 µs per tick-hit avoided; main value is **p99/jitter reduction** (removes the 4 ms-period timer-tick spikes). For a 5 ms measurement that lands near a tick boundary, this can remove a multi-µs spike.
- **Implementation:** grub: `GRUB_CMDLINE_LINUX="... isolcpus=domain,managed_irq,30 nohz_full=30 rcu_nocbs=30"`; reboot. Then the measurement process must be the *only* task on CPU 30 (already pinned). High effort (reboot + grub).
- **Risk:** MEDIUM. Same harness/timestamp point → **apples-to-apples preserved**. But: requires a reboot (coordinate with the silicon-loop agent — JTAG/silicon runs may be in progress); `nohz_full` only works with exactly one task on the core; misconfig can starve housekeeping. **Do not** do this mid-campaign; batch with a planned reboot.
- **Rank:** 6

### O7 — tshark capture fidelity: `-B` buffer ↑ + `-s` snaplen ↓
- **Domain:** Measurement methodology (fidelity, not latency reduction).
- **Source:** `dumpcap(1)` / `tshark(1)` man pages — `-B|--buffer-size` (default 2 MiB), `-s|--snapshot-length` (default 262144 B); Wireshark Q&A on tshark drops (raise `-B` to 100 MiB); serverfault "tshark packet capture performance" (TPACKET_V3).
- **Mechanism:** tshark/dumpcap use `AF_PACKET` + TPACKET_V3 mmap ring. A small 2 MiB buffer under a burst of 32 frames/ROI (or 73,728 frames for the full-frame proxy) can drop frames or stall user-space draining, which **biases** `wire_per_frame` and can lose the first frame (corrupting `observed_oneway`). Raising `-B` to ~50–100 MiB prevents drops. Reducing `-s` snaplen to ~128 B (we only need `frame.time_epoch` + `frame.len` + `udp.dstport`, all in the header) cuts per-frame copy cost ~50×, letting the ring hold far more frames.
- **Expected improvement:** 0 µs on the latency value (the `skb->tstamp` is taken at kernel ingress regardless), but **prevents drop-induced bias and timestamp jitter** — i.e. protects the honesty of the 5 ms number and the `wire_total` curve for large ROIs.
- **Implementation:** in `measure_wire_latency.py:start_tshark()` add `"-B", "50", "-s", "128"` to the `cmd` list (after `-i`). One-line harness edit.
- **Risk:** NONE for apples-to-apples — the timestamp point and semantics are unchanged; we only change how much of each frame is copied and how big the ring is. **Caveat:** record the `-B`/`-s` values in the CSV metadata (the contract's N5 metadata field) so a future reader knows the capture config. This is a fidelity hardening, not a methodology change.
- **Rank:** 7

### O8 — Socket/kernel buffers: `rmem_max` / `wmem_max` / `netdev_max_backlog` ↑
- **Domain:** Kernel networking / skb buffers.
- **Source:** kernel `/proc/sys/net/core` docs (`rmem_max`, `netdev_max_backlog`); lucaberton tuned table (rmem_max 134217728, netdev_max_backlog 250000 for latency).
- **Mechanism:** For large-ROI sweeps the FPGA emits up to 73,728 frames (full 4096×2304). If `netdev_max_backlog` (default 1000) or the AF_PACKET ring is too small, frames are dropped at the softirq/backlog layer → lost arrivals → biased `wire_per_frame` median and possibly a missing first frame. Raising `netdev_max_backlog` to 250,000 and `rmem_max`/`wmem_max` to 128 MiB gives headroom. Does not affect the first-frame `observed_oneway` (low pps), but protects `wire_total` fidelity for the big ROIs.
- **Expected improvement:** 0 µs on `observed_oneway`; prevents drop-induced `wire_total` bias for ≥512×512 ROIs.
- **Implementation:** `sudo sysctl -w net.core.rmem_max=134217728 net.core.wmem_max=134217728 net.core.netdev_max_backlog=250000`. Add to host-prep. Low effort.
- **Risk:** LOW. Same harness/timestamp point → **apples-to-apples preserved**. Only memory headroom.
- **Rank:** 8

### O9 — XPS: pin the sideband TCP TX queue to CPU 30
- **Domain:** Kernel networking / TX path (the FIRE command).
- **Source:** kernel `XPS` docs (https://docs.kernel.org/networking/napi.html context); lucaberton "Enable Transmit Packet Steering (XPS)".
- **Mechanism:** The FIRE command is a 16 B TCP segment sent host→FPGA over `enp10s0`. Its TX queue selection, if not pinned, may land on a queue/CPU far from CPU 30, adding TX-scheduling latency to the `t_fire`→wire-departure term (which is inside `observed_oneway`). XPS pins a TX queue to CPU 30 so the FIRE egress is local and immediate.
- **Expected improvement:** ~10–50 µs (small; the FIRE TX is one segment). Marginal but free.
- **Implementation:** `echo 04000000 | sudo tee /sys/class/net/enp10s0/queues/tx-0/xps_cpus` (mask for CPU 30). Verify with `cat .../xps_cpus`. Low effort.
- **Risk:** LOW. Same harness/timestamp point → **apples-to-apples preserved**.
- **Rank:** 9

### O10 — [METHODOLOGY CHANGE] AF_XDP / XDP_REDIRECT capture instead of tshark
- **Domain:** Kernel bypass / measurement.
- **Source:** kernel AF_XDP docs (https://www.kernel.org/doc/html/latest/networking/af_xdp.html); xdp-project tutorial `advanced03-AF_XDP`; xdp-project issue #24 (AF_XDP vs raw socket — XDP runs *before* `sk_buff` alloc, AF_PACKET runs after).
- **Mechanism:** tshark/dumpcap capture via `AF_PACKET` clones an `sk_buff` and timestamps at `__netif_receive_skb` (NAPI softirq). AF_XDP with `XDP_REDIRECT` delivers the raw frame to user space *before* the `sk_buff` is allocated, at the earliest driver point. This both (a) gives an earlier timestamp (closer to true wire arrival) and (b) removes the AF_PACKET clone cost that can cause drops at high pps. A custom XDP program can stamp `ktime_get_real_ns()` at XDP pass and redirect to a UMEM ring.
- **Expected improvement:** ~10–100 µs earlier timestamp (removes the softirq-wake portion of the tshark timestamp); near-zero drop rate. Could move `observed_oneway` down by the NAPI softirq-wake term.
- **Implementation:** HIGH effort — write an XDP BPF program + AF_XDP user-space consumer that emits `(timestamp_ns, frame_len, dstport)` to a TSV matching `measure_wire_latency.py:parse_arrivals()`. Requires libbpf/xdp-tools, root, and a driver supporting `XDP_DRV` (zero-copy) or `XDP_SKB` (copy) mode. The RTX A2000's NIC driver must support XDP — verify (`ethtool -i enp10s0` + `ethtool --show-xdp`).
- **Risk:** **HIGH — METHODOLOGY CHANGE.** The timestamp point moves from `__netif_receive_skb` (softirq) to XDP (driver, pre-skb). This is a *different* measurement of `observed_oneway` and is **NOT apples-to-apples** with the prior tshark champion CSVs. If adopted, it must be labeled as a new methodology and the baseline re-captured under the same XDP harness for fair comparison. Do **not** mix XDP and tshark numbers in the same curve.
- **Rank:** 10

### O11 — [METHODOLOGY CHANGE] rxe `fast_comp`/`fast_req`/`fast_resp`/`fast_arb` tasklet-as-subroutine
- **Domain:** Soft-RoCE (rxe) kernel module.
- **Source:** `rxe(7)` man page (https://man7.org/linux/man-pages/man7/rxe.7.html): "`/sys/module/rdma_rxe/parameters/fast_comp|req|resp|arb` — Read/Write file that enables calling kernel tasklets as subroutines to reduce latency."; NVIDIA/Red Hat Soft-RoCE config docs.
- **Mechanism:** rxe processes RDMA completions via kernel tasklets (scheduled asynchronously). `fast_comp`/`fast_req`/`fast_resp`/`fast_arb` make the driver call those tasklets *inline as subroutines* instead of scheduling them, removing the tasklet-scheduling delay on the completion path. This directly shrinks the CQ-completion latency in the **CQ-based** harness (`measure_oneway_latency.py`, which busy-polls the CQ).
- **Expected improvement:** ~50–500 µs on the **CQ-based** `observed_oneway` (tasklet scheduling is typically tens–hundreds of µs). **No effect on the tshark `observed_oneway`** because tshark timestamps at AF_PACKET (before rxe's tasklet runs).
- **Implementation:** `echo 1 | sudo tee /sys/module/rdma_rxe/parameters/fast_comp /sys/module/rdma_rxe/parameters/fast_req /sys/module/rdma_rxe/parameters/fast_resp /sys/module/rdma_rxe/parameters/fast_arb`. **Caveat from the man page: these only affect a new rxe instance at creation time** — so you must `rxe_cfg stop` / `rxe_cfg remove` / re-`add` enp10s0, which **drops rxe0** and re-establishes the QP/MR (the harness re-exchanges the sideband, so it survives, but the link must come back up). Medium effort.
- **Risk:** **HIGH — METHODOLOGY CHANGE.** This only helps the *CQ-based* harness, not the tshark champion. Mixing the two harnesses' `observed_oneway` numbers breaks apples-to-apples. Also: reloading rxe drops the link mid-campaign (the harness docstring explicitly DEFERRED per-QP busy-poll reload for this reason, `measure_oneway_latency.py:26-28`). Only do this if the campaign decides to **switch the champion methodology to CQ-based** and re-baseline.
- **Rank:** 11

### O12 — [METHODOLOGY CHANGE] rxe `crc_disable` (skip ICRC computation)
- **Domain:** Soft-RoCE (rxe).
- **Source:** `rxe(7)` man page: "`crc_disable` — controls the disabling of ICRC computation"; `rxe_cfg crc enable|disable` (Ubuntu manpage) — "when a RXE instance is communicating with another RXE instance the performance will be better with the CRC disabled."
- **Mechanism:** rxe computes/verifies the Invariant CRC (ICRC) per frame on RX. Disabling it removes that compute from the rxe RX path. Like O11, this only affects rxe processing (post-timestamp), so it helps the **CQ-based** harness, not the tshark one. Also: the FPGA is a *custom* RoCE-lite implementation — `rxe` may or may not enforce ICRC on RX from a non-RXE peer; if the FPGA already omits/sets a dummy ICRC, `crc_disable` may be required for rxe to land the MR at all (this is the `rxe_noicrc` kretprobe concern noted in `measure_wire_latency.py:273-279`).
- **Expected improvement:** ~10–80 µs on the **CQ-based** harness; 0 on tshark. Main value may be *correctness* (MR land) rather than latency, depending on whether the FPGA emits a valid ICRC.
- **Implementation:** `sudo rxe_cfg crc disable` (global to all rxe instances). Low effort. Verify whether the FPGA's frames carry a valid ICRC first (the BTH+RETH proof in `phase1_summary.md` shows "ICRC present", so rxe likely already accepts them — `crc_disable` then only saves compute).
- **Risk:** **MEDIUM — METHODOLOGY CHANGE / interop.** Disabling ICRC changes what rxe validates; if a future FPGA build omits ICRC, numbers are no longer comparable to the ICRC-on runs. Helps only the CQ-based harness. Flag for a future re-baseline, not the current tshark campaign.
- **Rank:** 12

> **Not recommended / out of scope:** `max_inline_data` (host is the *receiver*; inline is a sender-side knob), `IB-MTU`/jumbo (the FPGA chunks at 256 B, so MTU does not change frame count or the first-frame latency), `rxe_cfg mtu` (same — first frame is one 256 B chunk regardless), DPDK/OpenOnload (full kernel bypass — incompatible with keeping rxe as the receiver and a far larger engagement).

---

## 4. Measurement-fidelity verdict (is tshark inflating the 5 ms?)

**No — tshark is not materially inflating the *value* of `observed_oneway`, but it can bias it via drops.**

- The `frame.time_epoch` timestamp is set by the kernel at NAPI softirq ingress (`ktime_get_real_ns()` into `skb->tstamp`), **independently of when tshark's user space reads the ring**. So tshark's user-space processing latency does **not** add to `observed_oneway`. (Source: `tshark(1)`/`dumpcap(1)` man pages; TPACKET_V3 semantics.)
- What tshark *can* do is **drop frames** under a burst (small 2 MiB default buffer), which biases `wire_per_frame` and can lose the first frame — making `observed_oneway` either NaN or wrong. **O7 (raise `-B`, lower `-s`) fixes this** and is the single most important fidelity action. It is methodology-neutral.
- The NAPI softirq-wake latency **is** inside the tshark timestamp (the timestamp is taken at softirq time, not hardirq). So host RX/NAPI knobs (O1–O4) genuinely move the tshark number — they are not just measurement cosmetics.

**Could busy_poll or a raw socket reduce `observed_oneway`?** Partly:
- `busy_poll`/`busy_read` (O4) and threaded NAPI (O3) reduce the hardirq→softirq wake gap that the tshark timestamp captures — yes, they help.
- A raw `AF_PACKET` socket (raw socket) does **not** give an earlier timestamp than tshark — both timestamp at `__netif_receive_skb`. Only **AF_XDP/XDP** (O10) gives an earlier (pre-skb) timestamp, at the cost of a methodology change.

---

## 5. Bottom line for the silicon loop

1. **Do O1 + O2 + O7 first** (ethtool coalescing off, verify/lock IRQ affinity, raise tshark `-B` + lower `-s`). All low-effort, low-risk, apples-to-apples, and O1 is the most likely >100 µs host-side win. Re-run the champion sweep and record deltas.
2. **Then O4 + O5** (bump busy_poll to 120 µs; governor performance). Cheap jitter reduction.
3. **O3 (threaded NAPI) if the kernel/driver supports it** — the biggest NAPI lever, but verify the sysfs knob exists on the host kernel first.
4. **O6 only at a planned reboot** (nohz_full/rcu_nocbs/isolcpus) — batch it; do not reboot mid-campaign.
5. **O8/O9** are free fidelity/TX-hygiene adds.
6. **O10/O11/O12 are methodology changes** — do NOT mix their numbers with the tshark champion. If the campaign later decides to re-baseline on the CQ-based harness (`measure_oneway_latency.py`), then O11 (`fast_comp` family) becomes the #1 rxe knob and O12 the #2.
7. **Realistic host-side headroom: ~100–800 µs.** Reaching < 2 ms requires shrinking the FPGA-side FIRE→first-frame term (~4 ms of the 5 ms), which is the silicon loop's R2/R3/R4 work (`axku15_6h_optimization_prep.md`), not host tuning. Host tuning is necessary-but-not-sufficient.

---

## 6. Sources

- rxe(7) man page — https://man7.org/linux/man-pages/man7/rxe.7.html
- rxe_cfg(8) — https://manpages.ubuntu.com/manpages/bionic/man8/rxe_cfg.8.html
- NVIDIA HowTo Configure Soft-RoCE — https://enterprise-support.nvidia.com/s/article/howto-configure-soft-roce
- Red Hat Networking Guide §13.3 Configuring Soft-RoCE — https://docs.redhat.com/en/documentation/red_hat_enterprise_linux/7/html/networking_guide/sec-configuring_soft-_roce
- Kernel NAPI docs (busy polling, threaded NAPI, SO_PREFER_BUSY_POLL) — https://docs.kernel.org/networking/napi.html
- Kernel `/proc/sys/net/` (busy_poll, busy_read, rmem_max, netdev_max_backlog) — https://www.kernel.org/doc/html/latest/admin-guide/sysctl/net.html
- Kernel AF_XDP docs — https://www.kernel.org/doc/html/latest/networking/af_xdp.html
- xdp-project AF_XDP tutorial — https://github.com/xdp-project/xdp-tutorial/tree/main/advanced03-AF_XDP
- xdp-project issue #24 (AF_XDP vs raw socket, pre-skb timestamp) — https://github.com/xdp-project/xdp-tutorial/issues/243
- Kernel CPU Isolation docs (nohz_full, rcu_nocbs, isolcpus) — https://docs.kernel.org/admin-guide/cpu-isolation.html
- Nikhil Padala "CPU Isolation for HFT: The isolcpus Lie" — https://nikhilpadala.com/blog/cpu-optimization-linux-latency/
- Packagecloud "Monitoring and Tuning the Linux Networking Stack: Receiving Data" (IRQ affinity, coalescing, RPS/RFS) — https://blog.packagecloud.io/monitoring-tuning-linux-networking-stack-receiving-data/
- lucaberton "Linux NIC Tuning: Ring Buffers, Coalescing, and IRQ Affinity" (latency tuned table) — https://lucaberton.com/blog/linux-nic-tuning-client-performance/
- Linux Network Performance Ultimate Guide (RPS/RFS/XPS, NAPI budget) — https://ntk148v.github.io/posts/linux-network-performance-ultimate-guide/
- Amer Ather "Optimizing Linux Networking: The New Interrupt Suppression Mechanism" (Linux 6.1+ irq_suspend_timeout) — https://medium.com/@amerather_9719/optimizing-linux-networking-the-new-interrupt-suppression-mechanism-e515192f02a4
- oneuptime "How to Configure IRQ Affinity for Network Performance" (2026) — https://oneuptime.com/blog/post/2026-03-02-how-to-configure-irq-affinity-for-network-performance-on-ubuntu/view
- CubePath "Extreme Performance Tuning for Low-Latency Applications" (governor, C-states, NUMA) — https://cubepath.com/docs/advanced-topics/extreme-performance-tuning-for-low-latency-applications
- SUSE Edge telco features (isolcpus flags, idle=poll, C-states) — https://documentation.suse.com/suse-edge/3.5/html/edge/atip-features.html
- `tshark(1)` / `dumpcap(1)` man pages (`-B` buffer, `-s` snaplen) — https://www.wireshark.org/docs/man-pages/tshark.html
- EPAM B2BITS "How to use SO_BUSY_POLL socket option" — https://b2bits.atlassian.net/wiki/spaces/B2BITS/pages/6067472/

## Repo files read (read-only)
- `docs/axku15/ethernet/phase1_bench/build/measure_oneway_latency.py` (CQ-based harness; SO_BUSY_POLL/CPU-pin/busy_poll context)
- `docs/axku15/ethernet/phase1_bench/build/measure_wire_latency.py` (tshark harness — **the champion methodology**)
- `docs/axku15/ethernet/phase1_bench/results/rocev2_opt_v2mux2_run3_20260722.csv` (champion: 5 ms flat)
- `docs/axku15/ethernet/phase1_bench/results/ethernet_baseline.csv` (UDP echo RTT/2 reference)
- `docs/axku15/ethernet/phase1_bench/notes/measurement_contract.md` (FROZEN; tshark is primary timestamp)
- `docs/axku15/ethernet/phase1_bench/reports/phase1_summary.md` (prior 9.2 ms → v2_mux2 5 ms; FPGA-side win)
- `docs/axku15/ethernet/phase1_bench/notes/axku15_6h_optimization_prep.md` (FPGA-side R2/R3/R4 owns the remaining ~4 ms)




