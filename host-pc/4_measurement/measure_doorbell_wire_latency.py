#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
# measure_doorbell_wire_latency.py - TRUE one-way WIRE latency for the doorbell HW burst FSM.
#
# Same tshark nanosecond methodology as measure_wire_latency.py, but uses the
# MEAN inter-arrival (last-first)/(chunks-1) as the primary per-frame metric
# instead of the MEDIAN. The median breaks for the doorbell because the NIC
# batches back-to-back frames (arriving ~2.8 us apart) into NAPI poll groups
# and timestamps them at ~20 ns kernel-processing intervals, with a large gap
# at batch boundaries. The mean over all gaps captures the true wire spacing.
#
# Curves written to latency_doorbell_results.csv:
#   observed_oneway_us   = first_arrival - t_fire (includes firmware base)
#   wire_per_frame_mean  = (last-first)/(chunks-1)  -- PRIMARY (doorbell-true)
#   wire_per_frame_med   = median(deltas)           -- legacy (for comparison)
#   wire_total_us        = chunks * wire_per_frame_mean
#   theoretical_floor_us = chunks*(frame*8ns+96ns IFG) + 2us PCS + 10us rxe
#
# Backward compat: NEW file, NEW label. Does NOT touch latency_wire_results.csv.

import argparse, os, subprocess, sys, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from measure_oneway_latency import (
    Sideband, RdmaReceiver, pack_fire, ROI_PAYLOADS, ROI_LABELS,
    link_up, rxe_port_active, pick_ipv4_gid, netdev_ipv4, cpu_pin,
    CLOCK_MONOTONIC, now_ns,
)
from measure_wire_latency import (
    start_tshark, stop_tshark, parse_arrivals, chunks_for_payload,
    frame_bytes_for_chunk, theoretical_floor_us,
)

CLOCK_REALTIME = getattr(time, "CLOCK_REALTIME", 0)

def now_realtime_ns():
    if hasattr(time, "clock_gettime_ns"):
        return int(time.clock_gettime_ns(CLOCK_REALTIME))
    return int(time.clock_gettime(CLOCK_REALTIME) * 1_000_000_000)

def measure_clock_offset_ns(samples=64):
    diffs = []
    for _ in range(samples):
        m = now_ns(); r = now_realtime_ns(); m2 = now_ns()
        if (m2 - m) < 1000:
            diffs.append(r - m)
    diffs.sort()
    return diffs[len(diffs) // 2] if diffs else 0

def median(vals):
    if not vals: return float("nan")
    s = sorted(vals); n = len(s)
    return s[n // 2] if n % 2 == 1 else (s[n // 2 - 1] + s[n // 2]) / 2.0

def run_roi(payload, rx, sb, outdir, offset_ns, burst_cap=32, timeout_s=30, chunk_size=256):
    chunks = chunks_for_payload(payload, chunk_size)
    proxy_payload = min(payload, burst_cap * chunk_size)
    proxy_chunks = chunks_for_payload(proxy_payload, chunk_size)
    tsv = os.path.join(outdir, f"wire_arrivals_db_{payload}.tsv")
    cap_timeout = max(timeout_s, int(proxy_chunks * 0.25) + 5)
    proc, fh = start_tshark(tsv, timeout_s=cap_timeout)
    time.sleep(0.5)
    t_fire_mono = now_ns()
    t_fire_rt = t_fire_mono + offset_ns
    sb.send_fire(proxy_payload, 0, False)
    burst_wait = max(3.0, 1.5 + proxy_chunks * 0.25)
    time.sleep(burst_wait)
    err = stop_tshark(proc, fh)
    try:
        for _ in range(proxy_chunks + 2):
            if sb.recv_fired(0.05) is None: break
    except Exception: pass
    arrivals = parse_arrivals(tsv)
    arrivals = [a for a in arrivals if a[2] == 4791]
    observed_oneway_us = float("nan")
    wire_mean_us = float("nan")
    wire_med_us = float("nan")
    if arrivals:
        t0 = arrivals[0][0] * 1_000_000_000.0
        observed_oneway_us = (t0 - t_fire_rt) / 1000.0
    if len(arrivals) >= 2:
        deltas_ns = [(arrivals[i][0] - arrivals[i-1][0]) * 1_000_000_000.0
                     for i in range(1, len(arrivals))]
        wire_med_us = median(deltas_ns) / 1000.0
        # MEAN over all inter-arrival gaps = (last-first)/(n-1). Robust to NIC
        # batching: back-to-back frames get batched at ~20 ns kernel timestamps,
        # but the batch-boundary gaps carry the true wire spacing. The mean
        # averages over all gaps and recovers the true per-frame wire time.
        wire_mean_us = (sum(deltas_ns) / len(deltas_ns)) / 1000.0
    wire_total_us = float("nan")
    if wire_mean_us == wire_mean_us:  # not NaN
        wire_total_us = chunks * wire_mean_us
    theo = theoretical_floor_us(payload)
    return {
        "payload_bytes": payload, "chunks": chunks,
        "frames_captured": len(arrivals),
        "observed_oneway_us": observed_oneway_us,
        "wire_per_frame_mean_us": wire_mean_us,
        "wire_per_frame_med_us": wire_med_us,
        "wire_total_us": wire_total_us,
        "theoretical_floor_us": theo,
        "arrivals": arrivals, "tshark_stderr": err,
    }

def main():
    ap = argparse.ArgumentParser(
        description="Doorbell HW burst WIRE latency (mean inter-arrival, tshark ns)")
    ap.add_argument("--dev", default="rxe0")
    ap.add_argument("--netdev", default="enp10s0")
    ap.add_argument("--ib-port", type=int, default=1)
    ap.add_argument("--sideband", choices=["listen", "connect"], default="listen")
    ap.add_argument("--sideband-ip", default=None)
    ap.add_argument("--sideband-port", type=int, default=9401)
    ap.add_argument("--payloads", default=None)
    ap.add_argument("--burst-cap", type=int, default=32)
    ap.add_argument("--csv-out",
                    default="KCU116_ETH_RTL/build/latency_doorbell_results.csv")
    ap.add_argument("--outdir", default="/tmp")
    ap.add_argument("--mr-len", type=int, default=8388608)
    ap.add_argument("--cpu-pin", type=int, default=30)
    ap.add_argument("--busy-poll", type=int, default=50)
    ap.add_argument("--single", type=int, default=0)
    ap.add_argument("--chunk-size", type=int, default=256,
                    help="Firmware chunk size in bytes (256=legacy, 1440=Opt-B fixed, "
                         "1500=Opt-B broken). Used for chunks column + wire_total calc.")
    args = ap.parse_args()

    if not link_up(args.netdev):
        print("link down - run after FPGA RoCE is up"); return 0
    active, st, ll, mtu = rxe_port_active(args.dev, args.ib_port)
    if not active:
        print(f"link down - rxe {args.dev} not ACTIVE (state={st})"); return 0
    sys.stderr.write(f"[ok] {args.netdev} UP; {args.dev} ACTIVE ll={ll} mtu={mtu}\n")
    try:
        subprocess.run(["sudo", "rmmod", "rxe_noicrc"], capture_output=True, timeout=5)
    except Exception: pass

    offset_ns = measure_clock_offset_ns()
    sys.stderr.write(f"[ok] clock offset = {offset_ns} ns\n")
    if args.cpu_pin >= 0:
        cpu_pin(args.cpu_pin)

    want_ipv4 = netdev_ipv4(args.netdev)
    rx = RdmaReceiver(args.dev, args.ib_port, args.mr_len, None, None, 0)
    rx.open()
    gi, gb = pick_ipv4_gid(rx.ctx, args.ib_port, want_ipv4)
    if gi is None:
        print(f"no usable GID on {args.dev}"); rx.close(); return 0
    rx.gid_index = gi; rx.gid_bytes = gb
    sys.stderr.write(f"[ok] rxe qpn=0x{rx.qpn:06x} rkey=0x{rx.mr.rkey:08x} gid_idx={gi}\n")

    sb = Sideband(args.sideband, args.sideband_ip, args.sideband_port, args.busy_poll)
    try:
        sb.establish()
        peer = sb.exchange(rx.my_sideband())
        rx.to_rtr_rts(peer)
        time.sleep(2.0)
        sys.stderr.write("[ok] sideband + QP RTR/RTS done\n")
    except Exception as e:
        sys.stderr.write(f"[fail] sideband/RTR: {e}\n")
        sb.close(); rx.close(); return 1

    if args.single > 0:
        sizes = [args.single]
    elif args.payloads:
        sizes = [int(x) for x in args.payloads.split(",")]
    else:
        sizes = list(ROI_PAYLOADS)

    os.makedirs(os.path.dirname(args.csv_out), exist_ok=True)
    csv_fh = open(args.csv_out, "w")
    csv_fh.write("roi_name,payload_bytes,chunks,frames_captured,"
                 "observed_oneway_us,wire_per_frame_mean_us,wire_per_frame_med_us,"
                 "wire_total_us,theoretical_floor_us\n")
    csv_fh.flush()
    results = []
    for sz in sizes:
        sys.stderr.write(f"\n=== ROI {sz} B ({ROI_LABELS.get(sz,'custom')}) ===\n")
        r = run_roi(sz, rx, sb, args.outdir, offset_ns, burst_cap=args.burst_cap,
                    chunk_size=args.chunk_size)
        results.append(r)
        label = ROI_LABELS.get(sz, "custom")
        print(f"ROI {sz} B ({label}): chunks={r['chunks']} "
              f"frames={r['frames_captured']} "
              f"observed={r['observed_oneway_us']:.3f} us "
              f"wpf_mean={r['wire_per_frame_mean_us']:.3f} us "
              f"wpf_med={r['wire_per_frame_med_us']:.3f} us "
              f"wire_total={r['wire_total_us']:.3f} us "
              f"theo={r['theoretical_floor_us']:.3f} us")
        csv_fh.write(f"{label},{sz},{r['chunks']},{r['frames_captured']},"
                     f"{r['observed_oneway_us']:.3f},{r['wire_per_frame_mean_us']:.3f},"
                     f"{r['wire_per_frame_med_us']:.3f},{r['wire_total_us']:.3f},"
                     f"{r['theoretical_floor_us']:.3f}\n")
        csv_fh.flush()
    csv_fh.close()
    sys.stderr.write(f"\n[ok] CSV: {args.csv_out}\n")
    sb.close(); rx.close(); return 0

if __name__ == "__main__":
    sys.exit(main())
