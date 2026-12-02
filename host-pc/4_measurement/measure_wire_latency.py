#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
# measure_wire_latency.py - TRUE one-way WIRE latency (KCU116 -> PC) via tshark.
#
# Methodology (TRUE wire, NOT firmware round-trip):
#   1. Host exchanges RDMA sideband (QP/MR tuple) with FPGA over TCP :9401.
#   2. Host records t_fire (CLOCK_MONOTONIC, ns) and sends FIRE over sideband.
#   3. tshark captures UDP/4791 arrivals at the NIC with nanosecond
#      frame.time_epoch timestamps (kernel SO_TIMESTAMPNS, CLOCK_REALTIME).
#   4. OBSERVED one-way = t_arrival[0] - t_fire (includes firmware base ~1.1s).
#      Reported but labelled "observed" -- it is NOT the wire transit.
#   5. WIRE-ONLY per-frame = median(inter-arrival deltas). Back-to-back frames
#      reveal the true per-frame wire transit + FPGA inter-frame gap,
#      INDEPENDENT of the 1.11s DMA S2MM base. If deltas are ~180ms, the
#      txc_gen stall sits between frames (firmware), and the wire is still
#      buried -- report it. If deltas are ~us, frames are back-to-back.
#   6. wire_total = chunks * wire_per_frame (extrapolated for large ROIs).
#   7. theoretical_floor = chunks*(frame_bytes*8ns + 96ns IFG) + 2us PCS + 10us rxe.
#
# tshark captures the packet at the NIC REGARDLESS of rxe landing (ICRC/DQPN/GID
# do not matter for capture). So this measures the wire transit directly,
# independent of the rxe landing debate and without the rxe_noicrc kretprobe.
#
# CLOCK_SYNC: tshark frame.time_epoch is CLOCK_REALTIME (kernel SO_TIMESTAMPNS).
# Host t_fire is CLOCK_MONOTONIC. We measure the fixed offset
#   offset_ns = CLOCK_REALTIME_now - CLOCK_MONOTONIC_now
# at start and convert t_fire to REALTIME: t_fire_rt = t_fire + offset_ns.
# For inter-arrival deltas both timestamps come from tshark (same clock), so no
# offset is needed -- this is the clean wire-only measurement.

import argparse
import os
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from measure_oneway_latency import (
    Sideband, RdmaReceiver, pack_fire, ROI_PAYLOADS, ROI_LABELS,
    link_up, rxe_port_active, pick_ipv4_gid, netdev_ipv4, cpu_pin,
    CLOCK_MONOTONIC, now_ns,
)

CLOCK_REALTIME = getattr(time, "CLOCK_REALTIME", 0)

def now_realtime_ns():
    if hasattr(time, "clock_gettime_ns"):
        return int(time.clock_gettime_ns(CLOCK_REALTIME))
    return int(time.clock_gettime(CLOCK_REALTIME) * 1_000_000_000)

def measure_clock_offset_ns(samples=64):
    """Return offset_ns = REALTIME - MONOTONIC (averaged over samples)."""
    diffs = []
    for _ in range(samples):
        m = now_ns()
        r = now_realtime_ns()
        m2 = now_ns()
        if (m2 - m) < 1000:
            diffs.append(r - m)
    diffs.sort()
    return diffs[len(diffs) // 2] if diffs else 0


TSHARK_IFACE = "enp10s0"
TSHARK_FILTER = "udp port 4791 and host 192.168.10.50"

def start_tshark(outfile, timeout_s=30):
    """Spawn tshark capturing UDP/4791 to outfile (TSV: epoch\tlen\tdstport).
    Returns the Popen handle. Uses sudo; caller must have passwordless sudo."""
    cmd = [
        "sudo", "tshark", "-i", TSHARK_IFACE,
        "-f", TSHARK_FILTER,
        "-T", "fields",
        "-e", "frame.time_epoch",
        "-e", "frame.len",
        "-e", "udp.dstport",
        "-E", "separator=|",
        "-a", f"duration:{int(timeout_s)}",
    ]
    fh = open(outfile, "w")
    proc = subprocess.Popen(cmd, stdout=fh, stderr=subprocess.PIPE)
    return proc, fh


def stop_tshark(proc, fh, wait_s=3.0):
    """Stop tshark (SIGINT to flush), wait, close file. Returns stderr text."""
    if proc.poll() is None:
        try:
            proc.send_signal(subprocess.signal.SIGINT)
        except Exception:
            pass
    try:
        proc.wait(timeout=wait_s)
    except subprocess.TimeoutExpired:
        proc.kill()
        try:
            proc.wait(timeout=2.0)
        except Exception:
            pass
    err = b""
    if proc.stderr is not None:
        try:
            err = proc.stderr.read()
        except Exception:
            pass
    fh.close()
    return err.decode("utf-8", "replace") if err else ""


def parse_arrivals(tsv_path):
    """Parse tshark TSV. Returns list of (epoch_s_float, frame_len_int, dstport)."""
    out = []
    if not os.path.exists(tsv_path):
        return out
    with open(tsv_path) as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("Capturing") or "tshark" in line.lower():
                continue
            parts = line.split("|")
            if len(parts) < 3:
                continue
            try:
                epoch = float(parts[0])
                flen = int(parts[1])
                dport = int(parts[2]) if parts[2] not in ("", "<NA>") else 0
                out.append((epoch, flen, dport))
            except ValueError:
                continue
    return out


def median(vals):
    if not vals:
        return float("nan")
    s = sorted(vals)
    n = len(s)
    return s[n // 2] if n % 2 == 1 else (s[n // 2 - 1] + s[n // 2]) / 2.0


def chunks_for_payload(payload, chunk_size=256):
    """Number of firmware chunks (frames) for a payload. Matches firmware:
    ceil(payload / 256), min 1. Last chunk >= 4B (mr-poll magic)."""
    if payload <= 0:
        return 0
    return (payload + chunk_size - 1) // chunk_size


def frame_bytes_for_chunk(chunk_payload):
    """On-wire RoCEv2 WRITE frame size INCLUDING 4B FCS/ICRC:
    Eth(14)+IP(20)+UDP(8)+BTH(12)+RETH(20)+payload+ICRC(4) = 78+payload.
    No Ethernet padding needed: Eth Data = 60+payload >= 64B > 46B min always.
    Silicon confirms: 8B chunk -> 82B w/o FCS (tshark frame.len) = 86B on-wire."""
    return 78 + chunk_payload


def theoretical_floor_us(payload, chunk_size=256):
    """Theoretical wire floor (us) for the whole ROI.
    per_frame = frame_bytes*8 ns (serialization @1Gbps) + 96 ns IFG.
    total = chunks * per_frame + 2000 ns PCS/MAC + 10000 ns rxe RX (host).
    Returns us."""
    if payload <= 0:
        return 0.0
    chunks = chunks_for_payload(payload, chunk_size)
    total_ns = 0.0
    remaining = payload
    for _ in range(chunks):
        cp = min(chunk_size, remaining)
        if cp < 4:
            cp = 4
        fb = frame_bytes_for_chunk(cp)
        total_ns += fb * 8.0 + 96.0  # serialization + IFG
        remaining -= cp
    total_ns += 2000.0 + 10000.0  # PCS/MAC + rxe RX (one-time host floor)
    return total_ns / 1000.0


def run_roi(payload, rx, sb, outdir, offset_ns, burst_cap=32, timeout_s=30):
    """Fire one ROI (or proxy for large), capture arrivals, compute metrics.
    Returns dict with observed_oneway_us, wire_per_frame_us, wire_total_us,
    theoretical_floor_us, chunks, frames_captured, arrivals."""
    chunks = chunks_for_payload(payload)
    # For large ROIs, fire a proxy payload (burst_cap chunks) to measure
    # inter-arrival, then extrapolate wire_total. The firmware base is the
    # same regardless of payload, so observed_oneway from the proxy's first
    # frame is representative.
    proxy_payload = min(payload, burst_cap * 256)
    proxy_chunks = chunks_for_payload(proxy_payload)
    tsv = os.path.join(outdir, f"wire_arrivals_{payload}.tsv")
    # Start tshark BEFORE the fire so we don't miss the first frame.
    cap_timeout = max(timeout_s, int(proxy_chunks * 0.25) + 5)
    proc, fh = start_tshark(tsv, timeout_s=cap_timeout)
    time.sleep(0.5)  # let tshark arm the capture
    t_fire_mono = now_ns()
    t_fire_rt = t_fire_mono + offset_ns
    sb.send_fire(proxy_payload, 0, False)
    # Wait for the proxy burst to complete (firmware base ~1.1s + per-chunk).
    # Use a generous timeout based on proxy_chunks.
    burst_wait = max(3.0, 1.5 + proxy_chunks * 0.25)
    time.sleep(burst_wait)
    err = stop_tshark(proc, fh)
    # Drain any FIRED acks so the firmware TCP send doesn't stall on the next ROI.
    try:
        for _ in range(proxy_chunks + 2):
            if sb.recv_fired(0.05) is None:
                break
    except Exception:
        pass
    arrivals = parse_arrivals(tsv)
    # Filter to frames destined to host (dstport 4791) — tshark filter already
    # does this, but be defensive.
    arrivals = [a for a in arrivals if a[2] == 4791]
    observed_oneway_us = float("nan")
    wire_per_frame_us = float("nan")
    if arrivals:
        t_arrival_first_ns = arrivals[0][0] * 1_000_000_000.0
        observed_oneway_us = (t_arrival_first_ns - t_fire_rt) / 1000.0
    if len(arrivals) >= 2:
        deltas_ns = []
        for i in range(1, len(arrivals)):
            d = (arrivals[i][0] - arrivals[i - 1][0]) * 1_000_000_000.0
            deltas_ns.append(d)
        wire_per_frame_us = median(deltas_ns) / 1000.0
    wire_total_us = float("nan")
    if not (wire_per_frame_us != wire_per_frame_us):  # not NaN
        wire_total_us = chunks * wire_per_frame_us
    theo = theoretical_floor_us(payload)
    return {
        "payload_bytes": payload,
        "chunks": chunks,
        "frames_captured": len(arrivals),
        "observed_oneway_us": observed_oneway_us,
        "wire_per_frame_us": wire_per_frame_us,
        "wire_total_us": wire_total_us,
        "theoretical_floor_us": theo,
        "arrivals": arrivals,
        "tshark_stderr": err,
    }


def main():
    ap = argparse.ArgumentParser(
        description="TRUE one-way WIRE latency (KCU116 -> PC) via tshark ns")
    ap.add_argument("--dev", default="rxe0")
    ap.add_argument("--netdev", default="enp10s0")
    ap.add_argument("--ib-port", type=int, default=1)
    ap.add_argument("--sideband", choices=["listen", "connect"], default="listen")
    ap.add_argument("--sideband-ip", default=None)
    ap.add_argument("--sideband-port", type=int, default=9401)
    ap.add_argument("--payloads", default=None,
                    help="comma list of payload bytes; default = 13 ROI set")
    ap.add_argument("--burst-cap", type=int, default=32,
                    help="max chunks to fire per ROI (proxy for large); extrapolate")
    ap.add_argument("--csv-out", default="KCU116_ETH_RTL/build/latency_wire_results.csv")
    ap.add_argument("--outdir", default="/tmp",
                    help="dir for per-ROI tshark TSV arrivals")
    ap.add_argument("--mr-len", type=int, default=18874368 + 64)
    ap.add_argument("--cpu-pin", type=int, default=30)
    ap.add_argument("--busy-poll", type=int, default=50)
    ap.add_argument("--single", type=int, default=0,
                    help="if >0, run only this one payload (Gate W1 validation)")
    args = ap.parse_args()

    if not link_up(args.netdev):
        print("link down - run after FPGA RoCE is up")
        return 0
    active, st, ll, mtu = rxe_port_active(args.dev, args.ib_port)
    if not active:
        print(f"link down - rxe {args.dev} not ACTIVE (state={st})")
        return 0
    sys.stderr.write(f"[ok] {args.netdev} UP; {args.dev} ACTIVE ll={ll} mtu={mtu}\n")

    # Unload rxe_noicrc if loaded (constraint: do NOT use the kretprobe).
    try:
        subprocess.run(["sudo", "rmmod", "rxe_noicrc"],
                       capture_output=True, timeout=5)
        sys.stderr.write("[ok] rxe_noicrc unloaded (NIC capture does not need it)\n")
    except Exception as e:
        sys.stderr.write(f"[warn] rmmod rxe_noicrc: {e}\n")

    offset_ns = measure_clock_offset_ns()
    sys.stderr.write(f"[ok] clock offset REALTIME-MONOTONIC = {offset_ns} ns\n")

    if args.cpu_pin >= 0:
        cpu_pin(args.cpu_pin)
        sys.stderr.write(f"[ok] pinned to CPU {args.cpu_pin}\n")

    want_ipv4 = netdev_ipv4(args.netdev)
    rx = RdmaReceiver(args.dev, args.ib_port, args.mr_len, None, None, 0)
    rx.open()
    gi, gb = pick_ipv4_gid(rx.ctx, args.ib_port, want_ipv4)
    if gi is None:
        print(f"no usable GID on {args.dev}")
        rx.close()
        return 0
    rx.gid_index = gi
    rx.gid_bytes = gb
    sys.stderr.write(f"[ok] rxe qpn=0x{rx.qpn:06x} rkey=0x{rx.mr.rkey:08x} "
                     f"gid_idx={gi}\n")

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
                 "observed_oneway_us,wire_per_frame_us,wire_total_us,"
                 "theoretical_floor_us\n")
    csv_fh.flush()
    results = []
    for sz in sizes:
        sys.stderr.write(f"\n=== ROI {sz} B ({ROI_LABELS.get(sz,'custom')}) ===\n")
        sys.stderr.flush()
        r = run_roi(sz, rx, sb, args.outdir, offset_ns,
                    burst_cap=args.burst_cap)
        results.append(r)
        label = ROI_LABELS.get(sz, "custom")
        print(f"ROI {sz} B ({label}): chunks={r['chunks']} "
              f"frames={r['frames_captured']} "
              f"observed={r['observed_oneway_us']:.3f} us "
              f"wire_per_frame={r['wire_per_frame_us']:.3f} us "
              f"wire_total={r['wire_total_us']:.3f} us "
              f"theo={r['theoretical_floor_us']:.3f} us")
        sys.stdout.flush()
        csv_fh.write(f"{label},{sz},{r['chunks']},{r['frames_captured']},"
                     f"{r['observed_oneway_us']:.3f},{r['wire_per_frame_us']:.3f},"
                     f"{r['wire_total_us']:.3f},{r['theoretical_floor_us']:.3f}\n")
        csv_fh.flush()
        if r["frames_captured"] == 0:
            sys.stderr.write(f"  [warn] 0 frames captured -- tshark stderr: "
                             f"{r['tshark_stderr'][:200]}\n")
    csv_fh.close()
    sys.stderr.write(f"\n[ok] CSV: {args.csv_out}\n")
    print("\n=== TRUE one-way WIRE latency (KCU116 -> PC) summary ===")
    for r in results:
        label = ROI_LABELS.get(r["payload_bytes"], "custom")
        print(f"  {r['payload_bytes']:>9} B ({label:<18}) chunks={r['chunks']:>6} "
              f"frames={r['frames_captured']:>3} "
              f"observed={r['observed_oneway_us']:>12.3f} us "
              f"wire/frame={r['wire_per_frame_us']:>10.3f} us "
              f"wire_total={r['wire_total_us']:>12.3f} us "
              f"theo={r['theoretical_floor_us']:>10.3f} us")
    sb.close(); rx.close(); return 0


if __name__ == "__main__":
    sys.exit(main())
