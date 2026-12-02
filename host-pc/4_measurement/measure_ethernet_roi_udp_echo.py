#!/usr/bin/env python3
"""Phase-1 Ethernet baseline: UDP echo ROI sweep (LINK=1G_RGMII).

Sends ROI-sized synthetic payloads to FPGA lwIP UDP echo (:5000), chunked to
MTU. One-way latency = RTT/2 per chunk, summed for multi-chunk ROIs.
Writes NEW CSV under phase1_bench/results/ — never touches KCU116 artifacts.
"""
from __future__ import annotations

import argparse
import csv
import math
import os
import socket
import statistics
import time
from typing import List, Tuple

ROI_PAYLOADS = [
    8, 32, 2048, 4096, 32768, 65536, 131072, 524288,
    1179648, 2097152, 4718592, 8388608, 18874368,
]
ROI_LABELS = {
    8: "Lightsheet-1x4",
    32: "Area-4x4",
    2048: "256x4",
    4096: "256x8",
    32768: "4096x4",
    65536: "4096x8",
    131072: "256x256",
    524288: "512x512",
    1179648: "1024x576-bin",
    2097152: "1024x1024",
    4718592: "2048x1152-bin",
    8388608: "2048x2048",
    18874368: "full-4096x2304",
}


def now_ns() -> int:
    return int(time.clock_gettime_ns(time.CLOCK_MONOTONIC))


def pct(sorted_vals: List[float], p: float) -> float:
    if not sorted_vals:
        return float("nan")
    k = int(round((p / 100.0) * (len(sorted_vals) - 1)))
    k = max(0, min(len(sorted_vals) - 1, k))
    return sorted_vals[k]


def theoretical_floor_us(payload: int, chunk: int = 1400) -> float:
    """1GbE serialization + IFG model (same spirit as KCU116 wire floor)."""
    n = max(1, math.ceil(payload / chunk))
    # eth+ip+udp hdr ~42B; IFG 96ns; PCS~2us host stack tax excluded for floor
    frame = min(payload, chunk) + 42
    per = (frame * 8.0 + 96.0) / 1000.0  # ns -> us
    return n * per + 2.0  # +2us PCS-ish


def iters_for(payload: int, default: int) -> int:
    if payload <= 4096:
        return default
    if payload <= 131072:
        return max(3, default // 2)
    if payload <= 2097152:
        return 3
    return 1


def measure_one(
    sock: socket.socket,
    target: Tuple[str, int],
    payload: int,
    chunk: int,
    timeout_s: float,
) -> Tuple[float, int, int]:
    """Return (oneway_us, chunks_ok, chunks_total)."""
    n_chunks = max(1, math.ceil(payload / chunk))
    remaining = payload
    rtt_sum_ns = 0
    ok = 0
    for ci in range(n_chunks):
        n = min(chunk, remaining)
        remaining -= n
        buf = bytes([(ci + n) & 0xFF]) * n
        t0 = now_ns()
        sock.sendto(buf, target)
        try:
            data, _ = sock.recvfrom(chunk + 64)
            t1 = now_ns()
            if len(data) == n:
                ok += 1
                rtt_sum_ns += t1 - t0
            else:
                # still count time if any reply
                rtt_sum_ns += t1 - t0
                ok += 1
        except socket.timeout:
            pass
    if ok == 0:
        return float("nan"), 0, n_chunks
    # one-way ≈ RTT/2 summed over successful chunks; scale missing as loss
    oneway_us = (rtt_sum_ns / 2.0) / 1000.0
    if ok < n_chunks:
        # incomplete — still report measured partial as NaN for integrity
        return float("nan"), ok, n_chunks
    return oneway_us, ok, n_chunks


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--target", default="192.168.10.50")
    ap.add_argument("--port", type=int, default=5000)
    ap.add_argument("--chunk", type=int, default=1400)
    ap.add_argument("--iters", type=int, default=20)
    ap.add_argument("--timeout", type=float, default=2.0)
    ap.add_argument(
        "--csv-out",
        default="docs/axku15/ethernet/phase1_bench/results/ethernet_baseline.csv",
    )
    ap.add_argument("--payloads", default=None, help="comma sizes or 'all'")
    ap.add_argument("--single", type=int, default=0)
    args = ap.parse_args()

    if args.single:
        payloads = [args.single]
    elif args.payloads and args.payloads != "all":
        payloads = [int(x) for x in args.payloads.split(",") if x.strip()]
    else:
        payloads = list(ROI_PAYLOADS)

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.settimeout(args.timeout)
    target = (args.target, args.port)

    rows = []
    for payload in payloads:
        n_iter = iters_for(payload, args.iters)
        samples = []
        lost_iters = 0
        chunks = max(1, math.ceil(payload / args.chunk))
        print(f"[run] payload={payload} ({ROI_LABELS.get(payload,'?')}) "
              f"chunks={chunks} iters={n_iter}", flush=True)
        for i in range(n_iter):
            ow, ok, tot = measure_one(sock, target, payload, args.chunk, args.timeout)
            if ow != ow or ok < tot:  # NaN or incomplete
                lost_iters += 1
            else:
                samples.append(ow)
            if (i + 1) % max(1, n_iter // 5) == 0 or i == n_iter - 1:
                print(f"  iter {i+1}/{n_iter} ok_samples={len(samples)}", flush=True)
        loss_pct = 100.0 * lost_iters / n_iter
        samples.sort()
        theo = theoretical_floor_us(payload, args.chunk)
        row = {
            "link": "1G_RGMII",
            "mode": "udp_echo",
            "roi_label": ROI_LABELS.get(payload, str(payload)),
            "payload_bytes": payload,
            "chunks": chunks,
            "n_iters": n_iter,
            "n_ok": len(samples),
            "loss_pct": f"{loss_pct:.2f}",
            "min_us": f"{samples[0]:.3f}" if samples else "",
            "mean_us": f"{statistics.mean(samples):.3f}" if samples else "",
            "p50_us": f"{pct(samples, 50):.3f}" if samples else "",
            "p99_us": f"{pct(samples, 99):.3f}" if samples else "",
            "theoretical_1g_floor_us": f"{theo:.3f}",
            "timestamp_method": "host_CLOCK_MONOTONIC_rtt_div2",
        }
        rows.append(row)
        print(
            f"  -> loss={loss_pct:.1f}% "
            f"min={row['min_us']} mean={row['mean_us']} "
            f"p50={row['p50_us']} p99={row['p99_us']} floor={row['theoretical_1g_floor_us']}",
            flush=True,
        )

    sock.close()
    out = os.path.abspath(args.csv_out)
    os.makedirs(os.path.dirname(out), exist_ok=True)
    fields = list(rows[0].keys()) if rows else []
    with open(out, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=fields)
        w.writeheader()
        for r in rows:
            w.writerow(r)
    print(f"CSV: {out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
