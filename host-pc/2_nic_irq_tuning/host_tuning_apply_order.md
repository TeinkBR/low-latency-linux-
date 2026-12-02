# Host latency tuning — apply order & expected impact

**Date:** 2026-07-22
**Scope:** Companion doc for `build/host_latency_tune.sh`. Documents the apply order, expected impact, and run/revert procedure for the top apples-to-apples host-side latency optimizations on the AXKU15 RoCEv2 on-silicon measurement bench.
**Research source:** `notes/latency_opt_research_host.md` (options O1, O2, O4, O5, O7)
**Measurement harness:** `build/measure_oneway_latency.py` (`--netdev enp10s0 --cpu-pin 30`) and `build/measure_wire_latency.py` (tshark — the champion methodology)
**Constraint:** NO JTAG, NO on-silicon testing from this script. Host-only. Apples-to-apples preserved (tshark timestamp point unchanged).

---

## 1. Why this order

The research doc ranks the options by **expected impact × low effort / low risk**. The script applies them in that order so the largest-expected-win knob (O1) lands first and is easiest to attribute in a before/after delta. O7 is a measurement-fidelity flag, not a host knob, so it is printed as a reminder rather than applied.

| Apply order | Option | Knob | Helps tshark `observed_oneway`? | Expected improvement | Effort | Risk |
|:---:|---|---|:---:|---|---|---|
| 1 | **O1** | `ethtool -C enp10s0 adaptive-rx off rx-usecs 0 rx-frames 1` | YES | ~50–250 µs (the single most likely host-side term > 100 µs) | low | low |
| 2 | **O2** | pin NIC RX IRQ(s) to CPU 30 + stop `irqbalance` | YES | ~20–200 µs (jitter; p99 more than median) | low | low |
| 3 | **O4** | `net.core.busy_poll`/`busy_read` 50 → 120 µs | YES | ~20–100 µs (marginal over already-applied 50 µs; p99 jitter) | low | low |
| 4 | **O5** | cpufreq governor `performance` + disable C-states | YES (jitter) | ~10–100 µs (jitter/p99 more than median) | low (governor); reboot (C-state grub) | low |
| — | **O7** | tshark `-B 64 -s 128` (flag to pass to the harness) | NO (fidelity) | 0 µs on the value; prevents drop-induced bias | low | none |

**Honest headroom:** host-side tuning alone is **~100–800 µs**. The champion `observed_oneway` is ~5 ms flat across payloads; ~4 ms of that is FPGA-side (FIRE→first-RoCE-frame), owned by the silicon loop's R2/R3/R4 (`notes/axku15_6h_optimization_prep.md`). Host tuning is necessary-but-not-sufficient for the < 2 ms target.

---

## 2. What the script does (per option)

### O1 — RX interrupt coalescing off
- **Apply:** `ethtool -C enp10s0 adaptive-rx off` then `ethtool -C enp10s0 rx-usecs 0 rx-frames 1`.
- **Mechanism:** makes the hardirq fire immediately on the first frame, pulling the NAPI softirq / tshark `skb->tstamp` earlier by up to the prior coalesce budget.
- **Error handling:** if the driver returns "Operation not supported" for `rx-usecs`/`rx-frames`, the script logs `[skip]` and continues (some NICs expose coalescing read-only).
- **Revert:** restores the saved `rx-usecs`/`rx-frames`/`adaptive-rx`; if no saved state, restores `adaptive-rx on` (common default).
- **Idempotency:** if `adaptive-rx=off rx-usecs=0 rx-frames=1` is already set, logs `[skip]`.

### O2 — NIC RX IRQ affinity to CPU 30 + stop irqbalance
- **Apply:** finds IRQs via `grep enp10s0 /proc/interrupts`, saves each IRQ's current `smp_affinity_list`, then `echo 30 > /proc/irq/<irq>/smp_affinity_list` for each; stops `irqbalance` (so it does not overwrite the pin).
- **Mechanism:** if the RX IRQ fires on a different CPU than the pinned process (CPU 30), the softirq/tshark timestamp is taken on another core; cache warmth + IPI add jitter. Pinning to CPU 30 minimizes the hardirq→softirq→timestamp gap.
- **Error handling:** shared/non-MSI IRQs without a writable `smp_affinity_list` are skipped with a `[skip]` line; missing `irqbalance` service is skipped.
- **Revert:** restores each IRQ's saved affinity; restarts `irqbalance` (only if it was active before apply; otherwise leaves it).
- **Idempotency:** IRQs already on CPU 30 log `[skip]`; `irqbalance` already inactive logs `[skip]`.
- **Note:** the harness docstring says IRQ pinning is "done by the host-prep" — this step **verifies and re-pins** if it drifted.

### O4 — busy_poll / busy_read 50 → 120 µs
- **Apply:** `echo 120 > /proc/sys/net/core/busy_poll` and `echo 120 > /proc/sys/net/core/busy_read`.
- **Mechanism:** keeps the NAPI context hot longer, reducing the probability the first RoCE frame arrives during a yielded (non-polling) window. Incremental over the already-applied 50 µs.
- **Revert:** restores saved values, or the documented baseline **50 µs** if no saved state.
- **Idempotency:** if already 120, logs `[skip]`.

### O5 — cpufreq governor performance + C-states off
- **Apply:** for each CPU with a writable `scaling_governor`, saves the current governor and sets `performance`; also tries `cpupower frequency-set -g performance` as a single-shot (informational). Disables C-states via `/sys/devices/system/cpu/cpuidle/disable` (global) or per-state `.../state*/disable` fallback.
- **Mechanism:** `performance` pins frequency; disabling C-states keeps the core in C0/C1 so wake is near-instant, removing deep-C-state wake latency from the hardirq→softirq path.
- **Error handling:** CPUs without a writable governor are skipped; if no `cpuidle` knob exists (e.g., virtualized), logs `[skip]` and points to the `intel_idle.max_cstate=1` grub param.
- **Revert:** restores each CPU's saved governor (or `powersave` default); re-enables C-states.
- **Idempotency:** CPUs already on `performance` log `[skip]`.

### O7 — tshark capture buffer + snaplen (fidelity flag, NOT a host knob)
- **What:** the script prints a reminder to pass `-B 64 -s 128` to the tshark-based measurement harness (`measure_wire_latency.py`) on the next sweep. It does **not** modify the harness.
- **Mechanism:** raises the AF_PACKET TPACKET_V3 ring from the 2 MiB default to 64 MiB (prevents drops under bursts of 32 frames/ROI or 73,728 frames for the full-frame proxy) and cuts snaplen to 128 B (only `frame.time_epoch` + `frame.len` + `udp.dstport` are needed). Prevents drop-induced bias in `wire_per_frame` and lost-first-frame corruption of `observed_oneway`.
- **Apples-to-apples:** the timestamp point and semantics are unchanged — this is fidelity hardening, not a methodology change. Record `-B`/`-s` in the CSV metadata (measurement contract N5).

---

## 3. How to run

```bash
cd docs/axku15/ethernet/phase1_bench/build

# 0. (optional) inspect current host state — read-only
sudo bash host_latency_tune.sh --status

# 1. apply all host knobs (O1, O2, O4, O5) + print O7 reminder
sudo bash host_latency_tune.sh

# 2. apply a subset (e.g., only the two highest-impact knobs)
sudo bash host_latency_tune.sh --only o1,o2

# 3. override NIC / CPU if the bench host differs
sudo bash host_latency_tune.sh --nic enp10s0 --cpu 30

# 4. run the measurement sweep with the O7 fidelity flags
#    (pass -B 64 -s 128 to measure_wire_latency.py, or edit its start_tshark())
python3 ../build/measure_wire_latency.py ... -B 64 -s 128

# 5. when done, undo all host changes
sudo bash host_latency_tune.sh --revert
```

**Note on the executable bit:** the bench drive is an NTFS mount (`fuseblk`), which does not persist Unix execute bits. `chmod +x` succeeds at the syscall level but the bit is not stored. Invoke the script with `sudo bash host_latency_tune.sh ...` rather than `sudo ./host_latency_tune.sh ...`.

---

## 4. State file & reversibility

- Prior values are saved to `/tmp/axku15_host_tune_state` (override with `--state-file` or the `STATE_FILE` env var) as `key=value` lines.
- `--revert` reads the state file and restores each knob. If the state file is missing, it falls back to documented baselines (`busy_poll=50`, governor `powersave`, `adaptive-rx on`).
- The state file is append-only guarded by `state_has` checks, so re-running `apply` does not overwrite the original saved values (idempotent).
- Reboot clears `/tmp`; on a fresh boot the governor and C-states reset to defaults anyway, and `irqbalance` restarts via its service — so a missing state file after reboot is benign.

---

## 5. What is deliberately NOT in this script

Per the research doc's apples-to-apples constraint, the following are **excluded** because they change the timestamp point or the harness and would break comparison with the champion tshark CSVs:

- **O3** (threaded NAPI / busy-poll kthread) — medium risk, kernel/driver-dependent; deferred until the sysfs knob is verified on the host kernel.
- **O6** (`nohz_full`/`rcu_nocbs`/`isolcpus`) — requires a grub reboot; batch with a planned reboot, not mid-campaign.
- **O8/O9** (rmem/wmem/backlog, XPS) — free fidelity/TX-hygiene adds; not in the top-5 scope of this script but safe to add later.
- **O10** (AF_XDP/XDP capture) — **methodology change** (pre-skb timestamp); would require a full re-baseline.
- **O11/O12** (rxe `fast_comp` family, `crc_disable`) — **methodology change**; only help the CQ-based harness, not the tshark champion; would require re-baselining on `measure_oneway_latency.py`.

---

## 6. Expected before/after (what to record)

After applying O1+O2+O4+O5 and running the sweep with O7 flags, record in the run report:

1. `sudo bash host_latency_tune.sh --status` output (proves the knobs are set).
2. The `-B`/`-s` values used (CSV metadata N5).
3. Champion `observed_oneway` before (≈5 ms flat) vs. after.
4. Per-knob attribution if a subset run (`--only o1`) was done first.
5. p50 / p99 deltas (jitter knobs O2/O4/O5 mainly move p99).

Realistic expectation: `observed_oneway` median drops by **~100–800 µs** (host RX term), with p99 jitter reduced more markedly. The remaining ~4 ms is FPGA-side and is not addressable by this script.
