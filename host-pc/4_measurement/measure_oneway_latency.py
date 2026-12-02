#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
# measure_oneway_latency.py - One-way RoCE latency (KCU116 -> PC) measurement harness.
#
# Methodology (sideband-trigger minus sideband-RTT):
#   1. Host exchanges the RDMA sideband (QP/MR tuple) with the FPGA over TCP :9401.
#   2. Host records t0 = clock_gettime(CLOCK_MONOTONIC, ns) and sends a "fire"
#      command over the sideband socket.
#   3. FPGA fires one RoCE WRITE (minimal 64B payload; RDMA_WRITE_WITH_IMM when
#      --land-method cq so the host gets a CQ completion per write).
#   4. Host busy-polls the rxe CQ (tight loop; global busy_poll sysctl + a tight
#      cq.poll() loop) and timestamps the RDMA-write land t1.
#   5. Raw = t1 - t0  (all on the host CLOCK_MONOTONIC - no clock sync needed).
#   6. One-way RoCE = Raw - sideband_one_way - fpga_cmd_to_fire
#        sideband_one_way ~ sideband echo RTT / 2   (from sideband_rtt_cal.py)
#        fpga_cmd_to_fire  = FPGA-reported interval (fired_ack), else 0 (upper bound)
#   7. Repeat N times; compute min/avg/p50/p99; optionally sweep payload sizes.
#
# Robust to link down: checks enp10s0 carrier + rxe0 port state first; if down,
# prints "link down - run after FPGA RoCE is up" and exits 0.
#
# NOTE on SO_BUSY_POLL: SO_BUSY_POLL is a SOL_SOCKET option that applies to NAPI
# sockets (the sideband TCP socket here). It is NOT a verbs-QP concept. For
# Soft-RoCE (rxe) the RX busy-poll is enabled by the global sysctls
# net.core.busy_poll / net.core.busy_read (set to 50 us by the host-prep) plus a
# tight ibv_poll_cq busy loop in this script. Per-QP busy-poll via rxe module
# params would require a module reload (DEFERRED - would drop rxe0 while the
# link may be coming up). See docs/ONE_WAY_LATENCY_TUNING.md.
#
# Compatible with the existing roce_sideband.h struct (magic 0x524F4345 "ROCE")
# used by tools/bench/roce_gpu/rxe_rdma_recv.c, so an FPGA firmware that already
# speaks that sideband can interop; the new "fire" command is sent host->FPGA
# over the same TCP socket after the exchange.

import argparse
import ctypes
import errno
import os
import socket
import struct
import sys
import time

# pyverbs (rdma-core 61 python bindings)
from pyverbs.device import Context
from pyverbs.pd import PD
from pyverbs.cq import CQ
from pyverbs.qp import QP, QPCap, QPInitAttr, QPAttr
from pyverbs.mr import MR
from pyverbs.addr import AHAttr, GlobalRoute, GID
from pyverbs.wr import SGE, SendWR, RecvWR
from pyverbs.libibverbs_enums import (
    ibv_access_flags, ibv_qp_type, ibv_mtu, ibv_qp_state,
    ibv_wr_opcode, ibv_send_flags, ibv_wc_status, ibv_wc_flags, ibv_wc_opcode,
)

# ---- protocol constants (must match FPGA firmware side) ----

SIDEBAND_MAGIC = 0x524F4345          # "ROCE" - existing sideband exchange
FIRE_MAGIC     = 0x46495245          # "FIRE" - host->FPGA trigger command
FIRED_MAGIC    = 0x46495244          # "FIRD" - FPGA->host fired ack (optional)
MR_POLL_MAGIC  = 0xCAFEBABEDEADBEEF  # 64-bit footer the FPGA writes for mr-poll land

# struct sideband_info (50 bytes, packed) - matches roce_sideband.h
SIDEBAND_FMT = "<IIIIQ16sHB3sI"
SIDEBAND_SIZE = struct.calcsize(SIDEBAND_FMT)   # 50

# struct fire_cmd (16 bytes, packed, host byte order on the wire)
FIRE_FMT = "<IIII"
FIRE_SIZE = struct.calcsize(FIRE_FMT)           # 16

# struct fired_ack (16 bytes, packed)
FIRED_FMT = "<IIII"
FIRED_SIZE = struct.calcsize(FIRED_FMT)         # 16

# Hamamatsu ORCA-Quest 2 C15550-22UP ROI sizes (MONO16: W*H*2 bytes), from
# KCU116_ETH_RTL/docs/HAMAMATSU_ORCA_QUEST2_C15550_ROI_MATRIX.md (16-bit
# primary axis). --sweep covers all 13 sizes; single-size default remains 64 B
# for the latency-floor smoke (not in the matrix; use --payload).
DEFAULT_PAYLOAD = 64
ROI_PAYLOADS = [
    8,          # Lightsheet 1x4
    32,         # Area 4x4
    2048,       # 256x4
    4096,       # 256x8
    32768,      # 4096x4
    65536,      # 4096x8
    131072,     # 256x256
    524288,     # 512x512
    1179648,    # 1024x576 (4x4 bin)
    2097152,    # 1024x1024
    4718592,    # 2048x1152 (2x2 bin)
    8388608,    # 2048x2048
    18874368,   # full 4096x2304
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
# Full-frame MR must fit the largest ROI (+ footer slack for mr-poll).
DEFAULT_MR_LEN = 18874368 + 64

# ---- helpers ----

CLOCK_MONOTONIC = getattr(time, "CLOCK_MONOTONIC", 1)

def now_ns():
    if hasattr(time, "clock_gettime_ns"):
        return int(time.clock_gettime_ns(CLOCK_MONOTONIC))
    if hasattr(time, "clock_gettime"):
        return int(time.clock_gettime(CLOCK_MONOTONIC) * 1_000_000_000)
    # fallback via ctypes
    class TS(ctypes.Structure):
        _fields_ = [("tv_sec", ctypes.c_long), ("tv_nsec", ctypes.c_long)]
    t = TS()
    libc = ctypes.CDLL("libc.so.6", use_errno=True)
    libc.clock_gettime(CLOCK_MONOTONIC, ctypes.byref(t))
    return int(t.tv_sec) * 1_000_000_000 + int(t.tv_nsec)

def pct(sorted_vals, p):
    if not sorted_vals:
        return float("nan")
    k = int(round((p / 100.0) * (len(sorted_vals) - 1)))
    if k < 0:
        k = 0
    if k >= len(sorted_vals):
        k = len(sorted_vals) - 1
    return sorted_vals[k]

def stats_us(ns_vals):
    if not ns_vals:
        return None
    us = sorted(v / 1000.0 for v in ns_vals)
    n = len(us)
    return {
        "n": n,
        "min_us": us[0],
        "avg_us": sum(us) / n,
        "p50_us": pct(us, 50),
        "p99_us": pct(us, 99),
        "max_us": us[-1],
    }

def link_up(netdev):
    """Return True iff netdev carrier is UP (LOWER_UP flag)."""
    try:
        with open(f"/sys/class/net/{netdev}/operstate") as f:
            state = f.read().strip()
        if state == "up":
            return True
        # also check carrier
        with open(f"/sys/class/net/{netdev}/carrier") as f:
            return f.read().strip() == "1"
    except FileNotFoundError:
        return False
    except OSError:
        return False

def rxe_port_active(dev, port=1):
    """Return (active_bool, state_int, link_layer_int, active_mtu_int)."""
    try:
        ctx = Context(name=dev)
        pa = ctx.query_port(port)
        # state 4 == IBV_PORT_ACTIVE
        active = (int(pa.state) == 4)
        info = (active, int(pa.state), int(pa.link_layer), int(pa.active_mtu))
        ctx.close()
        return info
    except Exception:
        return (False, -1, -1, -1)

def pick_ipv4_gid(ctx, port=1, want_ipv4=None):
    """Find the IPv4-mapped RoCEv2 GID index for the port. Returns (index, 16 bytes)
    or (None, None). Prefers the GID whose embedded IPv4 matches want_ipv4 (e.g.
    the enp10s0 address); otherwise the first IPv4-mapped GID. Falls back to the
    first non-zero GID (index 0 link-local) if no IPv4-mapped GID exists."""
    found = None
    fallback = None
    for g in range(64):
        try:
            gid = ctx.query_gid(port, g)
        except Exception:
            continue
        raw = gid.gid
        b = bytes(raw) if not isinstance(raw, str) else bytes.fromhex(raw.replace(":", ""))
        if len(b) != 16:
            continue
        is_v4 = all(b[i] == 0 for i in range(0, 10)) and b[10] == 0xFF and b[11] == 0xFF
        if is_v4:
            ipv4 = socket.inet_ntoa(b[12:16])
            if want_ipv4 and ipv4 == want_ipv4:
                return g, b
            if found is None:
                found = (g, b)
        if fallback is None and any(b):
            fallback = (g, b)
    if found:
        return found
    return fallback if fallback else (None, None)

def netdev_ipv4(netdev):
    try:
        import subprocess
        out = subprocess.run(["ip", "-o", "-4", "addr", "show", netdev],
                             capture_output=True, text=True, timeout=2)
        # e.g. "3: enp10s0    inet 192.168.10.1/24 ..."
        for tok in out.stdout.split():
            if tok.startswith("inet"):
                return tok[4:].split("/")[0]
    except Exception:
        pass
    return None

def pack_sideband(qpn, psn, rkey, length, remote_addr, gid_bytes, lid, gid_index):
    return struct.pack(SIDEBAND_FMT, qpn, psn, rkey, length, remote_addr,
                       gid_bytes, lid, gid_index, b"\x00\x00\x00", SIDEBAND_MAGIC)

def unpack_sideband(buf):
    t = struct.unpack(SIDEBAND_FMT, buf)
    return {"qpn": t[0], "psn": t[1], "rkey": t[2], "length": t[3],
            "remote_addr": t[4], "gid": t[5], "lid": t[6], "gid_index": t[7],
            "magic": t[9]}

def pack_fire(payload_bytes, iter_id, with_imm):
    flags = 1 if with_imm else 0
    return struct.pack(FIRE_FMT, FIRE_MAGIC, payload_bytes, iter_id, flags)

def unpack_fired(buf):
    m, iid, fcf_ns, status = struct.unpack(FIRED_FMT, buf)
    return {"magic": m, "iter_id": iid, "fpga_cmd_fire_ns": fcf_ns, "status": status}

def set_so_busy_poll(sock, usec):
    """SO_BUSY_POLL is a SOL_SOCKET option on NAPI sockets (TCP/UDP). It lowers
    sideband latency by keeping the NAPI context busy-polling. Returns True on
    success. Does NOT apply to verbs QPs (see module docstring)."""
    SOL_SOCKET = socket.SOL_SOCKET
    SO_BUSY_POLL = getattr(socket, "SO_BUSY_POLL", 70)
    try:
        sock.setsockopt(SOL_SOCKET, SO_BUSY_POLL, int(usec))
        return True
    except OSError as e:
        sys.stderr.write(f"[warn] SO_BUSY_POLL={usec} failed: {e}\n")
        return False

def cpu_pin(cpu):
    """Pin this process to a single CPU via sched_setaffinity (mask)."""
    try:
        mask = 1 << cpu
        cpu_set = (ctypes.c_ulong * 16)()   # 1024 cpus max
        cpu_set[0] = mask
        libc = ctypes.CDLL("libc.so.6", use_errno=True)
        # sched_setaffinity(pid, cpusetsize, mask)
        rc = libc.sched_setaffinity(0, ctypes.sizeof(cpu_set), ctypes.byref(cpu_set))
        if rc != 0:
            sys.stderr.write(f"[warn] sched_setaffinity cpu={cpu} rc={rc}\n")
            return False
        return True
    except Exception as e:
        sys.stderr.write(f"[warn] cpu_pin {cpu}: {e}\n")
        return False

# ---- RDMA receiver (host side; FPGA writes into the host MR) ----

class RdmaReceiver:
    """Host Soft-RoCE (rxe) RDMA WRITE receiver. The FPGA is the sender; the host
    registers an MR with REMOTE_WRITE and moves an RC QP to RTR/RTS after the
    sideband exchange. Land detection: cq (RDMA_WRITE_WITH_IMM + posted recv WR)
    or mr-poll (magic footer in the MR buffer)."""

    def __init__(self, dev, port, mr_len, gid_index, gid_bytes, lid):
        self.dev = dev
        self.ib_port = port
        self.mr_len = mr_len
        self.gid_index = gid_index
        self.gid_bytes = gid_bytes
        self.lid = lid
        self.ctx = None
        self.pd = None
        self.cq = None
        self.qp = None
        self.mr = None
        self.qpn = None
        self.psn = 0x1234 & 0xFFFFFF
        self.peer = None

    def open(self):
        self.ctx = Context(name=self.dev)
        self.pd = PD(self.ctx)
        # CQ depth sized for the iteration count + slack (caller may raise it)
        self.cq = CQ(self.ctx, 64, None, None, 0)
        acc = (ibv_access_flags.IBV_ACCESS_LOCAL_WRITE |
               ibv_access_flags.IBV_ACCESS_REMOTE_WRITE |
               ibv_access_flags.IBV_ACCESS_REMOTE_READ)
        self.mr = MR(self.pd, self.mr_len, acc)
        # Cache the MR virtual buffer address for fast ctypes access.
        # NOTE: pyverbs MR.write() is broken in this rdma-core build (writes are
        # silently dropped), so reset_mr_footer / mr_poll_land use ctypes directly
        # on this address instead. Verified by /tmp/test_reset_mr.py.
        self.mr_buf = int(self.mr.buf)
        cap = QPCap(max_send_wr=16, max_recv_wr=64, max_send_sge=1,
                    max_recv_sge=1, max_inline_data=64)
        ia = QPInitAttr(qp_type=ibv_qp_type.IBV_QPT_RC, scq=self.cq, rcq=self.cq,
                        srq=None, cap=cap)
        qa = QPAttr(port_num=self.ib_port)
        qa.qp_access_flags = acc
        self.qp = QP(self.pd, ia, qa)
        self.qpn = self.qp.qp_num

    def my_sideband(self):
        return pack_sideband(self.qpn, self.psn, self.mr.rkey, self.mr_len,
                             self.mr.buf, self.gid_bytes, self.lid, self.gid_index)

    def to_rtr_rts(self, peer):
        """peer = unpack_sideband dict from the FPGA. Move QP INIT->RTR->RTS."""
        # pyverbs GlobalRoute.dgid expects a GID object (colon-hex string), not raw bytes.
        gb = bytes(peer["gid"])
        gid_str = ":".join(f"{int.from_bytes(gb[i:i+2], 'big'):04x}" for i in range(0, 16, 2))
        dgid = GID(gid_str)
        gr = GlobalRoute(dgid=dgid, sgid_index=self.gid_index)
        ah_attr = AHAttr(port_num=self.ib_port, is_global=1, gr=gr, dlid=peer["lid"])
        attr = QPAttr(port_num=self.ib_port)
        attr.qp_state = ibv_qp_state.IBV_QPS_RTR
        attr.path_mtu = ibv_mtu.IBV_MTU_1024
        attr.dest_qp_num = peer["qpn"]
        attr.rq_psn = peer["psn"]
        attr.max_dest_rd_atomic = 1
        attr.min_rnr_timer = 12
        attr.ah_attr = ah_attr
        # pyverbs QP.to_rtr takes a QPAttr and does the INIT->RTR modify
        # internally; we set the fields and call the explicit transition methods.
        try:
            self.qp.to_rtr(attr)
        except Exception as e:
            raise RuntimeError(f"to_rtr failed: {e}")
        attr2 = QPAttr(port_num=self.ib_port)
        attr2.qp_state = ibv_qp_state.IBV_QPS_RTS
        attr2.sq_psn = self.psn
        attr2.timeout = 14
        attr2.retry_cnt = 7
        attr2.rnr_retry = 7
        attr2.max_rd_atomic = 1
        try:
            self.qp.to_rts(attr2)
        except Exception as e:
            raise RuntimeError(f"to_rts failed: {e}")
        self.peer = peer

    def post_recv(self, iter_id):
        """Post one recv WR (for RDMA_WRITE_WITH_IMM land detection). imm_data
        carries the iter_id so the host can correlate the WC to the fire."""
        sge = SGE(self.mr.buf, self.mr_len, self.mr.lkey)
        rw = RecvWR(sg=[sge], num_sge=1)
        rw.wr_id = 0x100000000 | (iter_id & 0xFFFFFF)
        self.qp.post_recv(rw, None)

    def busy_poll_cq(self, timeout_ns):
        """Tight busy-poll of the CQ for one successful WC. Returns (wc, t1_ns)
        or (None, t1_ns) on timeout. This is the verbs busy-poll path."""
        start = now_ns()
        while True:
            t1 = now_ns()
            if (t1 - start) > timeout_ns:
                return None, t1
            try:
                nc, wcs = self.cq.poll(1)
            except Exception:
                continue
            if nc <= 0:
                continue
            for wc in wcs:
                if int(wc.status) != int(ibv_wc_status.IBV_WC_SUCCESS):
                    return wc, t1
                return wc, t1

    def mr_poll_land(self, timeout_ns, payload_bytes=None):
        """Busy-poll the MR buffer for the 64-bit MR_POLL_MAGIC footer written by
        the FPGA (works with plain RDMA_WRITE, no IMM). Returns (True, t1_ns) or
        (False, t1_ns). Footer is at the end of the *payload* region (not MR).

        Uses ctypes.string_at on the cached mr_buf address for tight polling -
        pyverbs MR.read() works but is slower, and MR.write() is broken so we
        keep all MR buffer access on the ctypes path for consistency."""
        start = now_ns()
        region = payload_bytes if payload_bytes and payload_bytes >= 8 else self.mr_len
        off = region - 8 if region >= 8 else 0
        addr = self.mr_buf + off
        while True:
            t1 = now_ns()
            if (t1 - start) > timeout_ns:
                return False, t1
            val = int.from_bytes(ctypes.string_at(addr, 8), "little")
            if val == MR_POLL_MAGIC:
                return True, t1

    def reset_mr_footer(self, payload_bytes=None):
        """Zero the 8-byte MR_POLL_MAGIC footer region before each fire so that a
        subsequent mr_poll_land detection is a true land, not stale magic.

        Uses ctypes.memset on the cached mr_buf address because pyverbs MR.write()
        is broken in this rdma-core build (writes are silently dropped)."""
        region = payload_bytes if payload_bytes and payload_bytes >= 8 else self.mr_len
        off = region - 8 if region >= 8 else 0
        ctypes.memset(self.mr_buf + off, 0, 8)

    def close(self):
        for obj in (self.qp, self.cq, self.mr, self.pd):
            if obj is not None:
                try:
                    obj.close()
                except Exception:
                    pass
        if self.ctx is not None:
            try:
                self.ctx.close()
            except Exception:
                pass

# ---- sideband TCP socket ----

class Sideband:
    """TCP sideband. Supports listen (FPGA connects - matches existing firmware)
    and connect (host connects to FPGA - matches the new methodology). After the
    sideband exchange the host sends fire_cmd over the same socket."""

    def __init__(self, mode, ip, port, busy_poll_us, timeout_s=180.0):
        self.mode = mode
        self.ip = ip
        self.port = port
        self.busy_poll_us = busy_poll_us
        self.timeout_s = timeout_s
        self.sock = None
        self.listen_sock = None

    def establish(self):
        if self.mode == "listen":
            self.listen_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            self.listen_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            self.listen_sock.settimeout(self.timeout_s)
            bind_ip = self.ip if self.ip else "0.0.0.0"
            self.listen_sock.bind((bind_ip, self.port))
            self.listen_sock.listen(1)
            sys.stderr.write(f"[sideband] listening on {bind_ip}:{self.port}\n")
            self.sock, peer = self.listen_sock.accept()
            sys.stderr.write(f"[sideband] accepted from {peer[0]}:{peer[1]}\n")
        else:
            self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            self.sock.settimeout(self.timeout_s)
            dst = self.ip
            if not dst:
                raise RuntimeError("connect mode needs --sideband-ip (FPGA IP)")
            sys.stderr.write(f"[sideband] connecting to {dst}:{self.port}\n")
            self.sock.connect((dst, self.port))
            sys.stderr.write(f"[sideband] connected to {dst}:{self.port}\n")
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        if self.busy_poll_us:
            set_so_busy_poll(self.sock, self.busy_poll_us)
        self.sock.settimeout(None)   # blocking after establish; we poll explicitly

    def _sendall(self, b):
        self.sock.sendall(b)

    def _recvn(self, n):
        buf = b""
        while len(buf) < n:
            chunk = self.sock.recv(n - len(buf))
            if not chunk:
                raise ConnectionError("sideband closed during recvn")
            buf += chunk
        return buf

    def exchange(self, mine_bytes):
        """Receiver sends first, then receives peer (matches rxe_rdma_recv.c)."""
        self._sendall(mine_bytes)
        peer_bytes = self._recvn(SIDEBAND_SIZE)
        peer = unpack_sideband(peer_bytes)
        if peer["magic"] != SIDEBAND_MAGIC:
            raise RuntimeError(f"sideband magic mismatch 0x{peer['magic']:08x}")
        return peer

    def send_fire(self, payload_bytes, iter_id, with_imm):
        self._sendall(pack_fire(payload_bytes, iter_id, with_imm))

    def recv_fired(self, timeout_s=2.0):
        """Optional FPGA fired_ack (16 bytes). Returns dict or None on timeout."""
        self.sock.settimeout(timeout_s)
        try:
            b = self._recvn(FIRED_SIZE)
        except (socket.timeout, OSError):
            self.sock.settimeout(None)
            return None
        self.sock.settimeout(None)
        ack = unpack_fired(b)
        if ack["magic"] != FIRED_MAGIC:
            return None
        return ack

    def close(self):
        for s in (self.sock, self.listen_sock):
            if s is not None:
                try:
                    s.close()
                except Exception:
                    pass

# ---- main measurement loop ----

def land_timeout_for_payload(args, payload):
    """Land wait budget: CLI floor plus ~2x wire time at 1 Gb/s (large ROIs)."""
    wire_ms = (payload * 8.0 / 1e9) * 1000.0 * 2.0   # 2x slack on serialization
    return int(max(args.land_timeout_ms, wire_ms + 100.0) * 1_000_000)

def run_size(args, payload, rx, sb):
    """Run N fire->land iterations at one payload size. Returns list of raw ns."""
    with_imm = (args.land_method == "cq")
    raws = []
    land_timeout_ns = land_timeout_for_payload(args, payload)
    # warmup: a few unrecorded fires so the NAPI path / caches warm up
    n_warm = max(1, args.warmup)
    for w in range(n_warm):
        if args.trigger == "fire-cmd":
            sb.send_fire(payload, 0xFFFFFFFF, with_imm)
        if with_imm:
            rx.post_recv(0xFFFFFFFE)
        elif args.land_method == "mr-poll":
            rx.reset_mr_footer(payload)
        # drain warmup landing (ignore result, short timeout)
        if with_imm:
            rx.busy_poll_cq(land_timeout_ns)
        elif args.land_method == "mr-poll":
            rx.mr_poll_land(land_timeout_ns, payload)
        # Always drain optional FIRED ack so FPGA TCP window does not stall.
        if args.trigger == "fire-cmd":
            sb.recv_fired(0.05 if not args.recv_fired else args.fired_timeout_s)
    for i in range(args.iters):
        iter_id = i & 0xFFFFFF
        if with_imm:
            rx.post_recv(iter_id)
        elif args.land_method == "mr-poll":
            rx.reset_mr_footer(payload)
        # t0 recorded immediately before sending the fire command (or, in auto
        # mode, immediately after the sideband/RTR-RTS handshake completes for
        # the first iter; for subsequent iters auto fires are FPGA-paced so we
        # use the moment we re-arm the recv WR as t0).
        t0 = now_ns()
        if args.trigger == "fire-cmd":
            sb.send_fire(payload, iter_id, with_imm)
        # busy-poll for the land
        if with_imm:
            wc, t1 = rx.busy_poll_cq(land_timeout_ns)
            if wc is None or int(wc.status) != int(ibv_wc_status.IBV_WC_SUCCESS):
                sys.stderr.write(f"[iter {i}] land timeout/bad status\n")
                break
        elif args.land_method == "mr-poll":
            ok, t1 = rx.mr_poll_land(land_timeout_ns, payload)
            if not ok:
                sys.stderr.write(f"[iter {i}] mr-poll land timeout\n")
                break
        else:
            sys.stderr.write(f"[iter {i}] unknown land-method {args.land_method}\n")
            break
        raws.append(t1 - t0)
        if args.trigger == "fire-cmd":
            sb.recv_fired(0.05 if not args.recv_fired else args.fired_timeout_s)
        if args.sleep_us > 0:
            time.sleep(args.sleep_us / 1_000_000.0)
    return raws

def main():
    ap = argparse.ArgumentParser(
        description="One-way RoCE latency (KCU116 -> PC) measurement harness")
    ap.add_argument("--dev", default="rxe0", help="rxe device name")
    ap.add_argument("--netdev", default="enp10s0", help="netdev for carrier check")
    ap.add_argument("--ib-port", type=int, default=1)
    ap.add_argument("--sideband", choices=["listen", "connect"], default="listen",
                    help="TCP sideband role (listen=FPGA connects, matches existing "
                         "firmware; connect=host connects to FPGA)")
    ap.add_argument("--sideband-ip", default=None,
                    help="bind IP (listen) or FPGA IP (connect)")
    ap.add_argument("--sideband-port", type=int, default=9401)
    ap.add_argument("--trigger", choices=["fire-cmd", "auto"], default="fire-cmd",
                    help="fire-cmd=host sends FIRE trigger (new methodology); "
                         "auto=FPGA auto-fires after sideband (existing firmware)")
    ap.add_argument("--land-method", choices=["cq", "mr-poll"], default="cq",
                    help="cq=busy-poll CQ (needs RDMA_WRITE_WITH_IMM); "
                         "mr-poll=busy-poll MR magic footer (plain WRITE)")
    ap.add_argument("--iters", type=int, default=1000)
    ap.add_argument("--warmup", type=int, default=20)
    ap.add_argument("--payload", type=int, default=DEFAULT_PAYLOAD,
                    help="single payload size in bytes (use --sweep for ROI set)")
    ap.add_argument("--sweep", action="store_true",
                    help="sweep the Hamamatsu ROI payload set")
    ap.add_argument("--busy-poll", type=int, default=50,
                    help="SO_BUSY_POLL us on the sideband socket (rxe CQ busy-poll "
                         "is via the global sysctl + tight cq.poll loop)")
    ap.add_argument("--cpu-pin", type=int, default=30,
                    help="pin this process to this CPU (matches IRQ pinning); "
                         "use -1 to disable")
    ap.add_argument("--land-timeout-ms", type=float, default=500.0)
    ap.add_argument("--sleep-us", type=float, default=0.0,
                    help="sleep between iterations (us); 0 = back-to-back")
    ap.add_argument("--recv-fired", action="store_true",
                    help="wait for the optional FPGA fired_ack (carries "
                         "fpga_cmd_fire_ns to subtract)")
    ap.add_argument("--fired-timeout-s", type=float, default=2.0)
    ap.add_argument("--fpga-cmd-fire-us", type=float, default=0.0,
                    help="manual fpga_cmd_to_fire subtractand (us) if the FPGA "
                         "does not report it via fired_ack")
    ap.add_argument("--sideband-one-way-us", type=float, default=0.0,
                    help="sideband one-way latency (us) from sideband_rtt_cal.py "
                         "(RTT/2) to subtract; 0 = report raw only")
    ap.add_argument("--csv-out", default=None, help="write per-size stats to CSV")
    ap.add_argument("--mr-len", type=int, default=0,
                    help="MR length (>= max payload in the sweep); "
                         f"0 = auto ({DEFAULT_MR_LEN} for --sweep, else max(payload,64)+64)")
    args = ap.parse_args()

    # Auto-size MR: full-frame for --sweep; single payload + footer slack otherwise.
    if args.mr_len <= 0:
        if args.sweep:
            args.mr_len = DEFAULT_MR_LEN
        else:
            args.mr_len = max(args.payload, 64) + 64

    # 1. link-down robustness: check carrier + rxe port state
    if not link_up(args.netdev):
        print("link down - run after FPGA RoCE is up")
        return 0
    active, st, ll, mtu = rxe_port_active(args.dev, args.ib_port)
    if not active:
        print(f"link down - run after FPGA RoCE is up (rxe {args.dev} port not "
              f"ACTIVE: state={st})")
        return 0
    sys.stderr.write(f"[ok] {args.netdev} carrier UP; {args.dev} port ACTIVE "
                     f"(link_layer={ll} active_mtu={mtu})\n")

    # 2. optional CPU pin (matches the IRQ pinning done by the host-prep)
    if args.cpu_pin >= 0:
        if cpu_pin(args.cpu_pin):
            sys.stderr.write(f"[ok] pinned this process to CPU {args.cpu_pin}\n")

    # 3. open the RDMA receiver
    want_ipv4 = netdev_ipv4(args.netdev)
    rx = RdmaReceiver(args.dev, args.ib_port, args.mr_len, None, None, 0)
    rx.open()
    gi, gb = pick_ipv4_gid(rx.ctx, args.ib_port, want_ipv4)
    if gi is None:
        print(f"link down - run after FPGA RoCE is up (no usable GID on {args.dev})")
        rx.close()
        return 0
    rx.gid_index = gi
    rx.gid_bytes = gb
    sys.stderr.write(f"[ok] rxe {args.dev} qpn=0x{rx.qpn:06x} rkey=0x{rx.mr.rkey:08x} "
                     f"vaddr=0x{rx.mr.buf:016x} mr_len={rx.mr_len} gid_index={gi} "
                     f"gid={gb.hex()}\n")

    # 4. establish sideband + exchange
    sb = Sideband(args.sideband, args.sideband_ip, args.sideband_port, args.busy_poll)
    try:
        sb.establish()
        peer = sb.exchange(rx.my_sideband())
        sys.stderr.write(f"[ok] peer (FPGA) qpn=0x{peer['qpn']:06x} psn=0x{peer['psn']:06x} "
                         f"gid={peer['gid'].hex()} gid_index={peer['gid_index']}\n")
        rx.to_rtr_rts(peer)
        # Settle so FPGA poll loop reaches READY before first FIRE (race fix
        # until ELF sends sideband reply in recv callback).
        time.sleep(2.0)
        sys.stderr.write(f"[ok] QP -> RTR/RTS; trigger={args.trigger} "
                         f"land={args.land_method} busy_poll={args.busy_poll}us\n")
    except Exception as e:
        import traceback
        traceback.print_exc()
        print(f"link down - run after FPGA RoCE is up (sideband/RTR failed: {e})")
        sb.close()
        rx.close()
        return 0

    # 5. payload set
    if args.sweep:
        sizes = [p for p in ROI_PAYLOADS if p <= args.mr_len]
    else:
        sizes = [args.payload]
    if args.payload > args.mr_len and not args.sweep:
        print(f"FATAL: --payload {args.payload} > --mr-len {args.mr_len}")
        sb.close()
        rx.close()
        return 2

    # 6. run the measurement
    results = []
    csv_fh = None
    if args.csv_out:
        csv_fh = open(args.csv_out, "w")
        csv_fh.write("payload_B,label,n,min_us,avg_us,p50_us,p99_us,max_us,"
                      "sideband_ow_us,fpga_cmd_fire_us,oneway_avg_us\n")
        csv_fh.flush()
    for sz in sizes:
        sys.stderr.write(f"\n=== payload {sz} B ({ROI_LABELS.get(sz,'custom')}) "
                         f"iters={args.iters} ===\n")
        sys.stderr.flush()
        raws = run_size(args, sz, rx, sb)
        if not raws:
            sys.stderr.write(f"  [payload {sz}] no successful landings - skipping\n")
            sys.stderr.flush()
            results.append((sz, None))
            continue
        st = stats_us(raws)
        sb_ow_us = args.sideband_one_way_us
        fcf_us = args.fpga_cmd_fire_us
        net_us = st["avg_us"] - sb_ow_us - fcf_us
        results.append((sz, {**st, "raw_avg_us": st["avg_us"],
                             "sideband_ow_us": sb_ow_us, "fpga_cmd_fire_us": fcf_us,
                             "oneway_avg_us": net_us}))
        print(f"payload {sz} B ({ROI_LABELS.get(sz,'custom')}): n={st['n']} "
              f"raw min={st['min_us']:.3f} avg={st['avg_us']:.3f} "
              f"p50={st['p50_us']:.3f} p99={st['p99_us']:.3f} max={st['max_us']:.3f} us"
              f" | oneway_avg={net_us:.3f} us (raw - {sb_ow_us:.3f} sb - {fcf_us:.3f} fcf)")
        sys.stdout.flush()
        if csv_fh is not None:
            csv_fh.write(f"{sz},{ROI_LABELS.get(sz,'custom')},{st['n']},"
                          f"{st['min_us']:.3f},{st['avg_us']:.3f},{st['p50_us']:.3f},"
                          f"{st['p99_us']:.3f},{st['max_us']:.3f},"
                          f"{sb_ow_us:.3f},{fcf_us:.3f},{net_us:.3f}\n")
            csv_fh.flush()

    # 7. summary + CSV
    print("\n=== one-way RoCE (KCU116 -> PC) summary ===")
    print(f"target: ~3.5-8.5 us best case / ~9-17 us typical (1GbE, busy-poll tuned)")
    for sz, st in results:
        if st is None:
            print(f"  {sz} B: FAIL (no landings)")
        else:
            print(f"  {sz} B ({ROI_LABELS.get(sz,'custom')}): "
                  f"raw_avg={st['raw_avg_us']:.3f} us  oneway_avg={st['oneway_avg_us']:.3f} us  "
                  f"min={st['min_us']:.3f} p50={st['p50_us']:.3f} p99={st['p99_us']:.3f}")
    if csv_fh is not None:
        csv_fh.close()
        sys.stderr.write(f"[ok] CSV written to {args.csv_out}\n")

    sb.close()
    rx.close()
    return 0

if __name__ == "__main__":
    sys.exit(main())
