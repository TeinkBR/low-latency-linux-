# One-Way RoCE Latency (KCU116 -> PC) — Host Prep & Measurement Harness

**Date:** 2026-07-16
**Owner:** host-prep agent (this page). The actual RoCE fire->land bench is run
by agent `15d52722` (JTAG/silicon) once the FPGA RoCE path is up.
**Workspace:** `KCU116_ETH_RTL/` (scripts + this doc)

This page documents the host-side preparation for the theoretical-minimum ONE-WAY
RoCE latency measurement (KCU116 -> PC, minimal 64 B payload) and the harness
that measures it. The host was tuned at runtime only — NO reboot, NO JTAG, NO
reloading of `rdma_rxe`, and NO live RoCE bench was run by this agent.

---

## 1. Theoretical-minimum budget (one-way, KCU116 -> PC, 64 B payload)

| Stage | Best case | Typical | Tunable? | Notes |
|-------|-----------|---------|----------|-------|
| FPGA TX pipeline (RoCE emit) | 0.5 us | 1.0 us | FPGA RTL | BTH/RETH build + GMII/RGMII push |
| Wire (84 B @ 1 Gb/s) | 0.67 us | 0.67 us | no | 84 B = 64 B payload + 20 B (IP+UDP) ... fixed by 1 Gb/s |
| PHY (RGMII + magnetics) | 0.2 us | 0.6 us | no | JL21221D / I226-V PHY |
| Host Soft-RoCE kernel RX | 2 us | 6 us | YES (busy-poll) | dominant/tunable term; rxe NAPI + CQ poll |
| **Total one-way** | **~3.4 us** | **~8.3 us** | — | best case ~3.5-8.5 us |

- **Realistic target:** ~3.5-8.5 us best case / ~9-17 us typical (busy-poll tuned).
- **Sub-microsecond is impossible on 1 GbE.** The wire term alone for an 84 B
  frame is ~0.67 us, and the host Soft-RoCE (software, kernel NAPI) RX floor is
  ~2 us even with busy-poll. Hardware RNICs (ConnectX) can reach sub-us; rxe cannot.
- The **dominant/tunable** term is the host Soft-RoCE RX (rxe NAPI -> CQ), which
  is what the runtime tuning below targets.

---

## 2. Baseline host state (read-only, recorded 2026-07-16)

| Item | Value |
|------|-------|
| Kernel | `7.0.0-27-generic` (generic Ubuntu kernel, no custom build) |
| `CONFIG_NET_RX_BUSY_POLL` | `y` (busy-poll available in the running kernel) |
| `CONFIG_RDMA_RXE` | `m` (Soft-RoCE module present; loaded as `rdma_rxe`) |
| rxe device | `rxe0` on `enp10s0`, `PORT_ACTIVE`, `link_layer=Ethernet`, `active_mtu=1024` |
| rdma link | `link rxe0/1 state ACTIVE physical_state LINK_UP netdev enp10s0` |
| NIC | `enp10s0` Intel I226-V, `1000Mb/s` full-duplex, link detected yes, MTU 1500 |
| Host IP | `192.168.10.1/24` (enp10s0); IPv4-mapped RoCEv2 GID at gid_index 1 |
| FPGA IP | `192.168.10.50` (target peer) |
| CPU | AMD Ryzen 9 9950X, 32 CPUs (16 cores x 2 threads), 0-31 |
| NIC IRQs | 140 (Other/link), 141-144 (TxRx-0..3), all default `0-31` |
| Baseline sysctl | `net.core.busy_poll=0`, `net.core.busy_read=0` (disabled) |
| Baseline coalescing | `rx-usecs=3` (rx-frames n/a) |
| Channels | 4 combined + 1 Other |

The link was UP at prep time (the FPGA peer may or may not be firing RoCE yet; the
tuning is safe regardless of peer state).

## 3. Runtime tuning applied (no reboot, no rxe reload)

All commands below were applied live. None require a reboot and none reload
`rdma_rxe` (which would drop `rxe0` while the link may be coming up).

### 3.1 Busy-poll sysctls (global; applies to rxe NAPI + the sideband socket)

```bash
sudo sysctl -w net.core.busy_poll=50 net.core.busy_read=50
# verify
sysctl net.core.busy_poll net.core.busy_read
#   net.core.busy_poll = 50
#   net.core.busy_read = 50
```

`busy_poll`/`busy_read` = 50 us budget. This is the primary lever for the host
Soft-RoCE RX term. Tune lower (e.g. 20) if the sideband CPU cost is too high; tune
higher (e.g. 100) for lower latency at the cost of more busy CPU.

### 3.2 Disable RX interrupt coalescing (lowest-latency RX)

```bash
sudo ethtool -C enp10s0 rx-usecs 0
# verify
sudo ethtool -c enp10s0 | grep -E 'rx-usecs:|rx-frames:'
#   rx-usecs:   0
#   rx-frames:  n/a   (per-frame coalescing unsupported on this NIC; usecs-only)
```

`rx-frames` is `n/a` on the I226-V (only `rx-usecs` is supported); setting
`rx-usecs=0` is the available lowest-latency option.

### 3.3 Pin the enp10s0 RX IRQs to an isolated-by-convention core (core 30)

```bash
# Pin the 4 enp10s0 TxRx IRQs (141-144) to core 30 (mask 0x40000000).
# Core 30 is a high-numbered core, avoiding core 0 (system). IRQ 140 (Other/link)
# is left on the default 0-31 so link-state handling is not disturbed.
for n in 141 142 143 144; do
  echo 40000000 | sudo tee /proc/irq/$n/smp_affinity >/dev/null
done
# verify
for n in 141 142 143 144; do
  echo "IRQ $n: $(cat /proc/irq/$n/smp_affinity_list)"
done
#   IRQ 141: 30
#   IRQ 142: 30
#   IRQ 143: 30
#   IRQ 144: 30
```

All 4 TxRx queues are pinned to core 30 so whichever queue the FPGA flow hashes
to, the RX IRQ fires on core 30 (cache-hot, no migration). The harness pins its
own process to core 30 too (`--cpu-pin 30`, default) so the busy-poll loop runs
on the same core as the NAPI IRQ.

### 3.4 SO_BUSY_POLL on the sideband socket (per-socket)

`SO_BUSY_POLL` is a `SOL_SOCKET` option on NAPI sockets (TCP/UDP). The harness
sets it on the sideband TCP socket (`setsockopt(SOL_SOCKET, SO_BUSY_POLL, 50)`),
which lowers sideband latency — important because the sideband one-way is
subtracted from the raw measurement.

### 3.5 Note on per-QP SO_BUSY_POLL (NOT a verbs concept)

`SO_BUSY_POLL` does **not** apply to verbs QPs. For Soft-RoCE (`rxe`) the RX
busy-poll is enabled by (a) the global `net.core.busy_poll`/`busy_read` sysctls
(set above) and (b) a tight `ibv_poll_cq` busy loop in the harness. Per-QP
busy-poll via `rxe` module params would require a module reload — **DEFERRED**
(reloading `rdma_rxe` would drop `rxe0` while the link may be coming up; see
section 4).

## 4. Deferred boot-param tuning (needs reboot — NOT applied)

A reboot would drop the JTAG `hw_server` and disrupt agent `15d52722` (JTAG/silicon),
so boot-param isolation is **documented here only** and must be applied later when
the bench is idle. Add to `/etc/default/grub` `GRUB_CMDLINE_LINUX_DEFAULT`:

```
nohz_full=30 isolcpus=30 irqaffinity=0-29 rcu_nocbs=30
```

Then:

```bash
sudo update-grub
sudo reboot    # ONLY when the JTAG/silicon agent is idle and hw_server can be restarted
```

- `isolcpus=30` — exclude core 30 from the scheduler so the busy-poll loop is
  never preempted.
- `nohz_full=30` — stop the periodic timer tick on core 30 (no scheduler noise).
- `irqaffinity=0-29` — keep all non-enp10s0 IRQs off core 30.
- `rcu_nocbs=30` — move RCU callbacks off core 30.

After reboot, re-apply the runtime sysctl + ethtool + IRQ pinning from section 3
(those are not persistent across reboots unless added to a systemd unit or
`/etc/sysctl.d/`). To make the runtime tuning persistent without a reboot, add
to `/etc/sysctl.d/99-roce-latency.conf`:

```
net.core.busy_poll = 50
net.core.busy_read = 50
```

and a udev/systemd rule for the IRQ pinning + `ethtool -C` (left to the operator).

### 4.1 Deferred rxe module-param busy-poll (needs reload — NOT applied)

`rdma_rxe` has module parameters that could tighten the RX path further, but
changing them requires `rmmod rdma_rxe && modprobe rdma_rxe ...`, which drops
`rxe0` and the `rdma link` while the link may be coming up. **Deferred.** When the
bench is idle, investigate (do NOT apply blindly):

```bash
modinfo rdma_rxe | grep -iE 'parm'        # list available module params
# candidate params (verify names with modinfo): rxe_qkey, cleanup ... (busy-poll
# knobs, if any, are kernel-version dependent). Apply only when rxe0 can be
# safely re-created.
```

---

## 5. Measurement methodology (sideband-trigger minus sideband-RTT)

No clock sync exists between the FPGA and the host (the FPGA has no PTP on 1 GbE,
and the two clocks are independent). We therefore measure everything on the host
`CLOCK_MONOTONIC` and subtract the sideband path:

1. Host exchanges the RDMA sideband (QP/MR tuple) with the FPGA over TCP :9401
   (compatible with the existing `roce_sideband.h` struct, magic `0x524F4345`).
2. Host records `t0 = clock_gettime(CLOCK_MONOTONIC, ns)` and sends a `fire`
   command over the sideband socket.
3. FPGA fires one RoCE WRITE (minimal 64 B payload; `RDMA_WRITE_WITH_IMM` when
   `--land-method cq` so the host gets a CQ completion per write).
4. Host busy-polls the rxe CQ (tight `cq.poll()` loop; global `busy_poll` sysctl)
   and timestamps the RDMA-write land `t1`.
5. **Raw = t1 - t0** (all on the host clock — no clock sync needed).
6. **One-way RoCE = Raw - sideband_one_way - fpga_cmd_to_fire**
   - `sideband_one_way` ~ sideband echo RTT / 2, from `sideband_rtt_cal.py`.
   - `fpga_cmd_to_fire` = FPGA-reported interval (optional `fired_ack`), else 0
     (then the result is an upper bound; pass `--fpga-cmd-fire-us <est>` to subtract
     a manual estimate).

The result includes the host Soft-RoCE RX processing (the dominant/tunable term
in the budget) — that is intentional: the goal is the end-to-end one-way latency
the camera frame would experience, host RX included.

## 6. Wireshark / tshark (installed; ns-precision capture + BTH/RETH dissection)

Installed (authorized addendum; non-interactive, setuid preseeded):

```bash
echo "wireshark-common wireshark-common/install-setuid boolean true" | sudo debconf-set-selections
sudo DEBIAN_FRONTEND=noninteractive apt-get install -y tshark wireshark-common
tshark -v   # TShark (Wireshark) 4.6.4.
```

`tshark` = CLI capture (no GUI needed). `dumpcap` is setuid via the `wireshark`
group; captures therefore need `sudo` (passwordless sudo is available on this host).

### 6.1 ns-precision capture (UDP/4791 = RoCEv2)

`capture_roce_tshark.sh` captures RoCEv2 (UDP/4791) on `enp10s0` with nanosecond
frame-arrival timestamps. It writes a full pcap (for BTH/RETH dissection) AND a
TSV of `frame.time_epoch` (ns precision) per frame:

```bash
sudo bash KCU116_ETH_RTL/scripts/capture_roce_tshark.sh roce 192.168.10.50 enp10s0 0 30
# -> roce.pcap (full capture) + roce.tsv (frame.time_epoch, frame.time_relative,
#    frame.len, ip.src, udp.dstport, data.len per frame)
```

`frame.time_epoch` is the host-side RX arrival timestamp of each RoCE frame — the
"land" side of the one-way measurement. It complements (and cross-checks) the rxe
CQ busy-poll timestamp `t1` from `measure_oneway_latency.py`. The two should agree
to within the host Soft-RoCE RX processing window (the CQ completion fires a
little after the frame arrives on the wire).

### 6.2 BTH/RETH dissection — PROOF that ping != RoCE

`dissect_roce.py` dissects the pcap (authoritative tshark path; raw fallback if
tshark is missing) and prints the IB BTH opcode, destination QPN, PSN, and the
RETH (r_key, DMA length, virtual address) for each frame:

```bash
python3 KCU116_ETH_RTL/scripts/dissect_roce.py roce.pcap
python3 KCU116_ETH_RTL/scripts/dissect_roce.py roce.pcap --csv-out roce_dissect.csv
```

A frame with `infiniband.reth` present (r_key + dmalen + vaddr) is a **real RDMA
Write**. ICMP/ping has **no BTH and no RETH** — the presence of BTH + RETH PROVES
the frame is RoCEv2, not ping. This is the "ping != RoCE" proof: a successful
`ping 192.168.10.50` only proves the lwIP control plane; only a captured BTH+RETH
frame proves the RoCE data plane fired.

### 6.3 How tshark feeds the one-way measurement

- `t0` = sideband fire send timestamp (host CLOCK_MONOTONIC, from the harness).
- `t1` = rxe CQ busy-poll land timestamp (host CLOCK_MONOTONIC, from the harness),
  cross-checked against `frame.time_epoch` from tshark (wire arrival, also host
  clock since tshark runs on the host).
- Raw = t1 - t0; One-way RoCE = Raw - sideband_one_way - fpga_cmd_to_fire.

---

## 7. Harness script paths

| File | Purpose |
|------|---------|
| `KCU116_ETH_RTL/scripts/measure_oneway_latency.py` | Main one-way RoCE harness: sideband exchange, fire trigger, busy-poll CQ / MR-poll land, N-iter stats, 13-ROI Hamamatsu sweep. Robust to link down. |
| `KCU116_ETH_RTL/scripts/sideband_rtt_cal.py` | Sideband echo RTT calibration (no RoCE fire); prints RTT/2 to pass as `--sideband-one-way-us`. **Blocked until FPGA implements ECHO.** |
| `KCU116_ETH_RTL/scripts/capture_roce_tshark.sh` | tshark capture of UDP/4791 with ns timestamps (pcap + TSV). |
| `KCU116_ETH_RTL/scripts/dissect_roce.py` | Dissect a RoCE pcap; prove BTH + RETH (RDMA Write), not ping. |
| `tools/bench/roce_gpu/rxe_fpga_recv` | Legacy C Soft-RoCE receiver (optional). Repo path is on fuseblk/NTFS — `chmod +x` does not stick; runnable copy: `~/.local/bin/rxe_fpga_recv`. Primary Phase-2 path is the Python harness above. |
| `KCU116_ETH_RTL/docs/ONE_WAY_LATENCY_TUNING.md` | This document. |

Worktree note: the same four scripts are symlinked into
`MartriQ-FPGA.worktrees/kcu116/KCU116_ETH_RTL/scripts/` so Phase 2 can run from
either tree without overwriting firmware.

Dependencies installed by the host-prep: `python3-pyverbs` (rdma-core python
bindings), `tshark` + `wireshark-common`. The harness uses pyverbs for the rxe
QP/CQ/MR; no ctypes/C build needed.

## 8. How to run after the FPGA RoCE path is up

The other agent (`15d52722`, JTAG/silicon) brings up the FPGA RoCE path. Once the
FPGA accepts the sideband and can fire RoCE WRITEs, run from the host:

```bash
cd /media/teink/7B60CECA750C6248/MartriQ-FPGA

# 0. (optional) re-apply runtime tuning if a reboot happened (section 3):
#    sysctl busy_poll/busy_read=50; ethtool -C enp10s0 rx-usecs 0; pin IRQs 141-144 to core 30.

# 1. Calibrate the sideband one-way (no RoCE fire). The FPGA sideband must echo
#    the ECHO request (16 B, magic "ECHO") WITHOUT firing RoCE.
#    GATE (2026-07-16): current P3 firmware auto-fires after sideband and does
#    NOT implement ECHO yet — sideband_rtt_cal.py waits on the firmware sibling
#    (multi-segment + FIRE/ECHO path). Until then, run the sweep with
#    --sideband-one-way-us 0 (raw upper bound) or a manual estimate.
python3 KCU116_ETH_RTL/scripts/sideband_rtt_cal.py \
    --sideband listen --sideband-port 9401 --iters 2000 --busy-poll 50
# -> prints "sideband one-way estimate (RTT/2): avg=<X> us"
# -> pass that <X> to the harness as --sideband-one-way-us <X>

# 2. Start the tshark capture in the background (for the BTH/RETH proof + wire
#    arrival cross-check). It captures UDP/4791 from the FPGA IP for 60 s.
sudo bash KCU116_ETH_RTL/scripts/capture_roce_tshark.sh roce_64b 192.168.10.50 enp10s0 0 60 &
CAP_PID=$!

# 3. Run the one-way measurement (minimal 64 B payload, 1000 iters, busy-poll CQ
#    land). Default sideband role is "listen" (FPGA connects, matches existing
#    firmware); use --sideband connect if the FPGA firmware listens instead.
python3 KCU116_ETH_RTL/scripts/measure_oneway_latency.py \
    --dev rxe0 --netdev enp10s0 \
    --sideband listen --sideband-port 9401 \
    --trigger fire-cmd --land-method cq \
    --payload 64 --iters 1000 --warmup 20 \
    --busy-poll 50 --cpu-pin 30 \
    --recv-fired \
    --sideband-one-way-us <X> \
    --csv-out KCU116_ETH_RTL/docs/roce_64b_oneway.csv

# 4. Sweep all 13 Hamamatsu ORCA-QUEST2 C15550 16-bit ROI sizes
#    (8 B … 18,874,368 B). MR auto-sizes to full-frame; land timeout scales
#    with wire time. Primary land = CQ busy-poll (--land-method cq); fallback
#    = MR footer magic (--land-method mr-poll). Large ROIs need multi-segment
#    firmware (sibling agent) before the upper sizes land.
python3 KCU116_ETH_RTL/scripts/measure_oneway_latency.py \
    --sweep --iters 100 --warmup 5 \
    --sideband listen --trigger fire-cmd --land-method cq \
    --busy-poll 50 --cpu-pin 30 --recv-fired \
    --sideband-one-way-us <X> \
    --csv-out KCU116_ETH_RTL/build/latency_oneway_results.csv
# Fallback land (plain WRITE, no IMM):
#   ... --land-method mr-poll ...

# 5. Stop the capture and prove the frames are real RoCE (BTH + RETH, not ping).
kill $CAP_PID 2>/dev/null; wait $CAP_PID 2>/dev/null
python3 KCU116_ETH_RTL/scripts/dissect_roce.py roce_64b.pcap
python3 KCU116_ETH_RTL/scripts/dissect_roce.py roce_64b.pcap --csv-out roce_64b_dissect.csv
```

### 8.1 FPGA firmware contract (for agent `15d52722`)

The harness expects the FPGA sideband + fire protocol:

- **Sideband exchange** (existing, compatible with `tools/bench/roce_gpu/roce_sideband.h`):
  the FPGA connects to the host TCP :9401 (default `--sideband listen`), the host
  sends its 50-B `sideband_info` (qpn, psn, rkey, length, remote_addr, gid, lid,
  gid_index, magic `0x524F4345`), the FPGA replies with its `sideband_info`.
- **Fire command** (new, host -> FPGA, 16 B, magic `0x46495245` "FIRE"):
  `{magic, payload_bytes, iter_id, flags}` (host byte order). `flags & 1` =>
  use `RDMA_WRITE_WITH_IMM` (so the host CQ busy-poll lands). The FPGA MUST wait
  for the `fire` command before emitting the RoCE WRITE (do NOT auto-fire when
  `--trigger fire-cmd` is used). For the existing auto-fire firmware, use
  `--trigger auto` instead (the harness then records `t0` right after RTR/RTS).
- **Optional fired ack** (FPGA -> host, 16 B, magic `0x46495244` "FIRD"):
  `{magic, iter_id, fpga_cmd_fire_ns, status}`. If sent, the harness subtracts
  `fpga_cmd_fire_ns` from the raw measurement. If not sent, pass
  `--fpga-cmd-fire-us <estimate>` instead.
- **MR-poll land** (`--land-method mr-poll`, for plain `RDMA_WRITE` without IMM):
  the FPGA writes the 64-bit footer `0xCAFEBABEDEADBEEF` at the end of the
  payload region; the host busy-polls the MR buffer for that footer.

### 8.2 Expected result

For the minimal 64 B payload, expect `oneway_avg` in the ~3.5-8.5 us best-case /
~9-17 us typical band. If `oneway_avg` is in the tens of us, the host Soft-RoCE RX
is not busy-polling — re-check `net.core.busy_poll=50`, the IRQ pinning, and that
`--cpu-pin 30` matches the IRQ core. If `oneway_avg` is sub-us, suspect a
measurement error (sub-us is impossible on 1 GbE) and check the sideband
subtraction and the land timestamp source.

---

## 9. Constraints honored by this agent

- **NO JTAG.** This agent did not program/probe the FPGA. JTAG/silicon is owned by
  agent `15d52722`.
- **NO reboot.** Boot-param isolation (`nohz_full=30 isolcpus=30 ...`) is
  documented in section 4, NOT applied (a reboot would drop the JTAG `hw_server`).
- **NO reloading `rdma_rxe`.** Only runtime-safe tuning was applied (sysctl,
  `ethtool -C`, IRQ affinity). rxe module-param busy-poll is deferred (section 4.1).
- **NO live RoCE bench.** This agent did NOT fire RoCE or run tcpdump/tshark
  captures of live RoCE traffic. Only the host was prepared and the harness
  scripts were built and validated (compile + `--help` + link-down dry-run + a
  synthetic offline pcap for the dissector). The actual fire->land bench is run by
  agent `15d52722` using this tuned host + harness.

---

*Prepared by the host-prep agent, 2026-07-16. Hand off to agent `15d52722` for the
live one-way measurement once the FPGA RoCE path is up.*

