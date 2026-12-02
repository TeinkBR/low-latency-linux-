#!/usr/bin/env python3
"""
iWARP-path latency probe — FPGA → host → GPU end-to-end latency measurement.

NOT true iWARP RDMA. The staging bitstream runs lwIP on the MicroBlaze
(no iWARP TOE/RDMA core). This tool measures the *conventional* software
Ethernet path from the FPGA into a GPU:

  host TX timestamp (monotonic ns, embedded in UDP payload)
    → FPGA lwIP UDP echo @ :5000
    → host RX timestamp (monotonic ns) at echo arrival
    → cudaMemcpy H2D into GPU VRAM
    → CUDA event recorded after the copy completes

Per-packet:
  wire_RTT   = host_RX - host_TX        (includes FPGA lwIP processing)
  gpu_ingest = cuda_event_time - host_RX (H2D copy + sync)
  total      = wire_RTT + gpu_ingest

Sweep over payload sizes [64, 256, 512, 1024, 1400] bytes, N iterations each,
emit a table + save CSV. Uses libcudart via ctypes (no nvcc).

Methodology note (ChatGPT claim verification):
  - FPGA TX timestamp + host RX timestamp = wire RTT (NOT GPU ingest).
  - GPU ingest is timed with a CUDA event after cudaMemcpy + sync, NOT
    cudaEventRecord from a kernel (we have no kernel — pure H2D copy).
  - This is the same spirit as "FPGA TX timestamp + GPU cudaEventRecord"
    but the GPU side measures the H2D copy + sync tail, which is what
    matters for the FPGA→GPU ingest latency on this hardware.
"""

from __future__ import annotations

import argparse
import csv
import ctypes
import os
import socket
import struct
import sys
import time
from pathlib import Path


# --------------------------------------------------------------------------- #
# CUDA runtime (ctypes, no nvcc)
# --------------------------------------------------------------------------- #
class CudaRt:
    def __init__(self) -> None:
        candidates = [
            "libcudart.so",
            "/usr/local/cuda/lib64/libcudart.so",
            "/usr/local/cuda/targets/x86_64-linux/lib/libcudart.so",
        ]
        self.lib = None
        last_err: Exception | None = None
        for c in candidates:
            try:
                self.lib = ctypes.CDLL(c)
                break
            except OSError as e:
                last_err = e
        if self.lib is None:
            raise RuntimeError(f"libcudart not loadable: {last_err}")

        self.cudaSuccess = 0
        self.H2D = 1
        self.D2H = 2
        self.cudaHostAllocDefault = 0
        self.cudaEventDefault = 0

        self.lib.cudaHostAlloc.argtypes = [
            ctypes.POINTER(ctypes.c_void_p),
            ctypes.c_size_t,
            ctypes.c_uint,
        ]
        self.lib.cudaHostAlloc.restype = ctypes.c_int
        self.lib.cudaMalloc.argtypes = [ctypes.POINTER(ctypes.c_void_p), ctypes.c_size_t]
        self.lib.cudaMalloc.restype = ctypes.c_int
        self.lib.cudaFree.argtypes = [ctypes.c_void_p]
        self.lib.cudaFree.restype = ctypes.c_int
        self.lib.cudaFreeHost.argtypes = [ctypes.c_void_p]
        self.lib.cudaFreeHost.restype = ctypes.c_int
        self.lib.cudaMemcpy.argtypes = [
            ctypes.c_void_p,
            ctypes.c_void_p,
            ctypes.c_size_t,
            ctypes.c_int,
        ]
        self.lib.cudaMemcpy.restype = ctypes.c_int
        self.lib.cudaDeviceSynchronize.argtypes = []
        self.lib.cudaDeviceSynchronize.restype = ctypes.c_int
        self.lib.cudaGetErrorString.argtypes = [ctypes.c_int]
        self.lib.cudaGetErrorString.restype = ctypes.c_char_p
        # CUDA events — used to timestamp the post-H2D tail on the GPU side.
        self.lib.cudaEventCreate.argtypes = [
            ctypes.POINTER(ctypes.c_void_p),
            ctypes.c_uint,
        ]
        self.lib.cudaEventCreate.restype = ctypes.c_int
        self.lib.cudaEventDestroy.argtypes = [ctypes.c_void_p]
        self.lib.cudaEventDestroy.restype = ctypes.c_int
        self.lib.cudaEventRecord.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
        self.lib.cudaEventRecord.restype = ctypes.c_int
        self.lib.cudaEventSynchronize.argtypes = [ctypes.c_void_p]
        self.lib.cudaEventSynchronize.restype = ctypes.c_int
        self.lib.cudaEventElapsedTime.argtypes = [
            ctypes.POINTER(ctypes.c_float),
            ctypes.c_void_p,
            ctypes.c_void_p,
        ]
        self.lib.cudaEventElapsedTime.restype = ctypes.c_int

    def check(self, err: int, what: str) -> None:
        if err != self.cudaSuccess:
            msg = self.lib.cudaGetErrorString(err)
            text = msg.decode() if msg else str(err)
            raise RuntimeError(f"CUDA {what}: {text}")


# --------------------------------------------------------------------------- #
# Latency probe
# --------------------------------------------------------------------------- #
def monotonic_ns() -> int:
    return time.monotonic_ns()


def run_latency(args: argparse.Namespace) -> int:
    print("=== iWARP-path latency probe — FPGA → host → GPU ===")
    print("NOT true iWARP RDMA. Staging bitstream runs lwIP (no TOE/RDMA core).")
    print(f"target={args.target} port={args.port} iters={args.iters} "
          f"sizes={args.sizes}")

    cuda = CudaRt()
    print("CUDA: libcudart loaded (ctypes path)")

    max_payload = max(args.sizes)
    # Pinned host buffer big enough for the largest payload (one packet at a time).
    host_ptr = ctypes.c_void_p()
    dev_ptr = ctypes.c_void_p()
    cuda.check(cuda.lib.cudaHostAlloc(ctypes.byref(host_ptr), max_payload,
                                       cuda.cudaHostAllocDefault), "cudaHostAlloc")
    cuda.check(cuda.lib.cudaMalloc(ctypes.byref(dev_ptr), max_payload), "cudaMalloc")
    host_mv = (ctypes.c_char * max_payload).from_address(host_ptr.value)

    # CUDA events for timing the H2D + sync tail.
    ev_start = ctypes.c_void_p()
    ev_end = ctypes.c_void_p()
    cuda.check(cuda.lib.cudaEventCreate(ctypes.byref(ev_start), cuda.cudaEventDefault),
               "cudaEventCreate start")
    cuda.check(cuda.lib.cudaEventCreate(ctypes.byref(ev_end), cuda.cudaEventDefault),
               "cudaEventCreate end")

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.settimeout(args.timeout)

    # Warm up the path (ARP cache, lwIP UDP CB, CUDA context) before measuring.
    warm_payload = bytearray(64)
    for _ in range(5):
        try:
            sock.sendto(bytes(warm_payload), (args.target, args.port))
            sock.recvfrom(max_payload + 64)
        except socket.timeout:
            pass
    # CUDA warm-up: one real H2D + sync so the context is hot.
    cuda.check(cuda.lib.cudaMemcpy(dev_ptr, host_ptr, 64, cuda.H2D), "warmup H2D")
    cuda.check(cuda.lib.cudaDeviceSynchronize(), "warmup sync")

    rows: list[dict] = []
    sizes = sorted(set(int(s) for s in args.sizes))
    print()
    print(f"{'size':>6} {'n':>4} {'wire_min':>10} {'wire_avg':>10} {'wire_max':>10}"
          f" {'gpu_min':>10} {'gpu_avg':>10} {'gpu_max':>10}"
          f" {'tot_avg':>10} {'loss':>6}")
    print("(times in microseconds; wire = FPGA echo RTT; gpu = H2D+sync; tot = sum)")

    for size in sizes:
        wire_rtts: list[float] = []
        gpu_ingests: list[float] = []
        tx_pkts = 0
        rx_pkts = 0
        payload = bytearray(size)
        # Fill payload with a known pattern (skip first 8 bytes = TX timestamp).
        for i in range(8, size):
            payload[i] = (i ^ 0xA5) & 0xFF

        for it in range(args.iters):
            tx_ns = monotonic_ns()
            struct.pack_into("<Q", payload, 0, tx_ns & 0xFFFFFFFFFFFFFFFF)
            try:
                sock.sendto(bytes(payload), (args.target, args.port))
                tx_pkts += 1
            except OSError as e:
                print(f"  WARN: sendto failed size={size} it={it}: {e}", file=sys.stderr)
                break
            try:
                data, _addr = sock.recvfrom(max_payload + 64)
            except socket.timeout:
                continue
            rx_ns = monotonic_ns()
            if len(data) != size:
                # Echo length mismatch — record but skip timing for this pkt.
                continue
            rx_pkts += 1
            wire_rtt_us = (rx_ns - tx_ns) / 1000.0

            # Land echo into pinned buffer, then H2D copy + GPU event timing.
            host_mv[:size] = data
            ev_start_ns = monotonic_ns()
            cuda.check(cuda.lib.cudaEventRecord(ev_start, None), "EventRecord start")
            cuda.check(cuda.lib.cudaMemcpy(dev_ptr, host_ptr, size, cuda.H2D),
                       "cudaMemcpy H2D")
            cuda.check(cuda.lib.cudaEventRecord(ev_end, None), "EventRecord end")
            cuda.check(cuda.lib.cudaEventSynchronize(ev_end), "EventSynchronize end")
            # GPU-side elapsed (event-based) is the authoritative gpu_ingest.
            ev_ms = ctypes.c_float(0.0)
            cuda.check(cuda.lib.cudaEventElapsedTime(ctypes.byref(ev_ms),
                                                      ev_start, ev_end),
                       "EventElapsedTime")
            gpu_ingest_us = float(ev_ms.value) * 1000.0
            # Host-side wall fallback for sanity (not used in the table):
            #   host_tail_us = (monotonic_ns() - ev_start_ns) / 1000.0

            wire_rtts.append(wire_rtt_us)
            gpu_ingests.append(gpu_ingest_us)

        if not wire_rtts:
            print(f"{size:>6} {0:>4}  --- no echo replies ---")
            rows.append({
                "size": size, "n": 0,
                "wire_min_us": "", "wire_avg_us": "", "wire_max_us": "",
                "gpu_min_us": "", "gpu_avg_us": "", "gpu_max_us": "",
                "total_avg_us": "", "loss_pct": 100.0,
            })
            continue

        wire_min = min(wire_rtts)
        wire_avg = sum(wire_rtts) / len(wire_rtts)
        wire_max = max(wire_rtts)
        gpu_min = min(gpu_ingests)
        gpu_avg = sum(gpu_ingests) / len(gpu_ingests)
        gpu_max = max(gpu_ingests)
        total_avg = wire_avg + gpu_avg
        loss_pct = 100.0 * (tx_pkts - rx_pkts) / max(tx_pkts, 1)
        print(f"{size:>6} {len(wire_rtts):>4} "
              f"{wire_min:>10.1f} {wire_avg:>10.1f} {wire_max:>10.1f} "
              f"{gpu_min:>10.1f} {gpu_avg:>10.1f} {gpu_max:>10.1f} "
              f"{total_avg:>10.1f} {loss_pct:>5.1f}%")
        rows.append({
            "size": size, "n": len(wire_rtts),
            "wire_min_us": f"{wire_min:.2f}",
            "wire_avg_us": f"{wire_avg:.2f}",
            "wire_max_us": f"{wire_max:.2f}",
            "gpu_min_us": f"{gpu_min:.2f}",
            "gpu_avg_us": f"{gpu_avg:.2f}",
            "gpu_max_us": f"{gpu_max:.2f}",
            "total_avg_us": f"{total_avg:.2f}",
            "loss_pct": f"{loss_pct:.2f}",
        })

    sock.close()
    cuda.lib.cudaEventDestroy(ev_start)
    cuda.lib.cudaEventDestroy(ev_end)
    cuda.lib.cudaFree(dev_ptr)
    cuda.lib.cudaFreeHost(host_ptr)

    # CSV output.
    csv_path = args.csv
    if csv_path:
        csv_path = os.path.abspath(csv_path)
        Path(csv_path).parent.mkdir(parents=True, exist_ok=True)
        with open(csv_path, "w", newline="") as f:
            w = csv.DictWriter(f, fieldnames=[
                "size", "n",
                "wire_min_us", "wire_avg_us", "wire_max_us",
                "gpu_min_us", "gpu_avg_us", "gpu_max_us",
                "total_avg_us", "loss_pct",
            ])
            w.writeheader()
            for r in rows:
                w.writerow(r)
        print(f"\nCSV: {csv_path}")
    return 0


def main() -> int:
    p = argparse.ArgumentParser(
        description="FPGA→host→GPU latency probe (lwIP path, NOT true iWARP)")
    p.add_argument("--target", default="192.168.10.50",
                   help="FPGA UDP echo IP (default 192.168.10.50)")
    p.add_argument("--port", type=int, default=5000,
                   help="FPGA UDP echo port (default 5000)")
    p.add_argument("--iters", type=int, default=20,
                   help="iterations per payload size (default 20)")
    p.add_argument("--sizes", default="64,256,512,1024,1400",
                   help="comma-separated payload bytes (default 64,256,512,1024,1400)")
    p.add_argument("--timeout", type=float, default=2.0,
                   help="per-packet recv timeout seconds (default 2.0)")
    p.add_argument("--csv", default="docs/axku15/ethernet/bench_results/"
                                    "iwarp_latency_fpga_to_gpu.csv",
                   help="CSV output path (empty to skip)")
    args = p.parse_args()
    if args.sizes:
        args.sizes = [int(s) for s in args.sizes.split(",") if s.strip()]
    return run_latency(args)


if __name__ == "__main__":
    raise SystemExit(main())
