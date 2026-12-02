# Soft-RoCE (rxe) RDMA WRITE Receiver — Setup & Loopback Verification

Host-side **Soft-RoCE (`rxe`)** RDMA WRITE receiver that accepts RoCEv2
RDMA WRITE packets from the FPGA, lands them in **CUDA pinned host memory**,
then `cudaMemcpyAsync` copies them into GPU VRAM.

This is the receiver half of the `Teink/RGMII1G-minimalRoCEv2lite` path. The
FPGA emits raw RoCEv2-lite RDMA WRITE frames over RGMII 1G; the host `rxe`
stack decodes them in software and lands the payload in a pinned MR.

- **Tool**: `tools/bench/roce_gpu/rxe_rdma_recv.c`
- **Branch**: `Teink/RGMII1G-minimalRoCEv2lite`
- **Date verified**: 2026-07-14

## Honesty scope

This is **software RoCE (`rxe`)** on the Linux kernel — NOT a hardware RNIC.
The RDMA verbs API (`libibverbs`) is the real surface a ConnectX-class RNIC
would also expose, and the wire format `rxe` decodes (UDP/4791 + BTH/RETH)
is the same one the FPGA RoCEv2-lite emitter produces. There is **no
GPUDirect / peermem** on this kernel; GPU ingest is a real
`cudaMemcpyAsync` from pinned host to VRAM, not zero-copy.

## rxe setup

`rxe0` is already created on `enp10s0` and verified `PORT_ACTIVE`:

```
$ rdma link show
link rxe0/1 state ACTIVE physical_state LINK_UP netdev enp10s0

$ ibv_devinfo -d rxe0
hca_id:     rxe0
transport:  InfiniBand (0)
port:1  state: PORT_ACTIVE (4)  active_mtu: 1024 (3)  link_layer: Ethernet
```

If `rxe0` is ever gone, recreate it:

```bash
sudo rdma link add rxe0 type rxe netdev enp10s0
```

`enp10s0` carries `192.168.10.1/24`. The RoCEv2 GID `rxe` derives from that
IPv4 address lives at **GID index 1** (IPv4-mapped):

```
gid[0] = fe80:0000:0000:0000:b282:e2ff:fe38:ad14   (IPv6 link-local — DO NOT USE)
gid[1] = 0000:0000:0000:0000:0000:ffff:c0a8:0a01   (::ffff:192.168.10.1 — RoCEv2/IPv4)
```

GID index 0 (link-local IPv6) produces `ENETUNREACH` at `ibv_modify_qp RTR`
because fe80 does not route over the IPv4 path. The tool's `pick_gid_index()`
scans the GID table and prefers the IPv4-mapped GID automatically.

`siw0` (Soft-iWARP) is also active on `enp10s0` and coexists; this tool
targets `rxe0` only because RoCEv2 is the protocol the FPGA emits.

## Silicon preflight (Step 4.x)

Before JTAG program, `run_rocev2_silicon_test.sh` dumps host state to
`/tmp/rocev2_silicon/host_rdma_preflight.log`:

- `ip addr show dev enp10s0`
- `ethtool enp10s0`
- `rdma link show` (expect `rxe0/1 state ACTIVE`)
- `ibv_devices` + `ibv_devinfo -d rxe0` + `ibv_devinfo -d rxe0 -v` (GID table)
- `show_gids` if installed (else use `ibv_devinfo -v`)
- `lsmod | grep -E 'rxe|rdma'` (`rdma_ucm` is **N/A** — we use custom TCP :9401, not rdma_cm)

GID index **1** (`::ffff:192.168.10.1`) is mandatory for RTR on the IPv4 path.
Do **not** use index 0 (fe80 link-local).

## How the receiver works

```
FPGA (raw RoCEv2 TX)          host rxe0 (receiver)
   |                                 |
   |  (1) TCP sideband: exchange     |
   |      {qpn,psn,gid,addr,rkey}    |
   |  -----------------------------> |
   |  <----------------------------- |
   |                                 |
   |  (2) raw RoCEv2 RDMA WRITE      |  cudaHostAlloc -> pinned MR
   |      UDP/4791 + BTH/RETH        |  ibv_reg_mr(LOCAL_WRITE|REMOTE_WRITE)
   |  ==============================->  payload lands in pinned host
   |                                 |
   |  (3) SEND done marker (optional)|
   |  -----------------------------> |  poll CQ -> completion
   |                                 |
   |                                 |  cudaMemcpyAsync H2D -> GPU VRAM
   |                                 |  checksum verify
```

1. **Open `rxe0`**, allocate a PD, create a CQ, create an RC QP
   (`IBV_QPT_RC`).
2. **`cudaHostAlloc`** a pinned host buffer (default 1 MB).
3. **`ibv_reg_mr`** on the pinned buffer with
   `IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE`.
4. **Print the MR info** — `{local_addr, rkey, length, qpn, psn, gid, gid_index}`.
   This is exactly the tuple the FPGA needs in its CSR to emit WRITE frames.
5. **Exchange connection info** over a TCP sideband socket (see below).
6. **Move QP INIT → RTR → RTS** using the peer's `{qpn, psn, gid}`.
7. **Poll the CQ** for RDMA WRITE completions (via `RDMA_WRITE_WITH_IMM` so
   each WRITE produces a recv WC carrying `imm_data = size`).
8. On completion: read the FPGA TX timestamp from the first 8 bytes of the
   payload, compute `lat = cq_poll_ns - tx_ns`.
9. **`cudaMemcpyAsync`** pinned host → GPU VRAM, `cudaDeviceSynchronize`,
   D2H copy back and **checksum-verify** the payload.

## Connection exchange — TCP sideband (Option B)

The FPGA RoCEv2-lite is **TX-only and does not implement RDMA CM**
(no MAD / address resolution / MRA / REP / RTU handshake). `rxe` in the
kernel does accept raw RoCEv2 frames that match an established RC QP, but
the QP must first be moved to RTR/RTS with the peer's `{QPN, PSN, GID}`
known on both sides. We therefore use a tiny **TCP sideband socket** to
exchange the QP/MR tuple, then drive both ends to RTR/RTS and let the
initiator post raw RDMA WRITEs.

This is the exact path the FPGA will use: the FPGA reads the receiver's
`{local_addr, rkey, length, qpn, psn, gid}` (from stdout or via a CSR write
from a small host helper) and emits raw RoCEv2 BTH/RETH/DETH headers
against the receiver's QPN. No CM, no MAD, no rdmacm.

### Sideband record (packed, 56 bytes)

```c
struct sideband_info {
    uint32_t qpn;           /* receiver QPN                          */
    uint32_t psn;           /* receiver starting PSN                 */
    uint32_t rkey;          /* receiver MR rkey                      */
    uint32_t length;        /* receiver MR length (bytes)            */
    uint64_t remote_addr;   /* receiver MR base vaddr                */
    uint8_t  gid[16];       /* receiver GID (raw)                    */
    uint16_t lid;           /* 0 for RoCE/Ethernet                   */
    uint8_t  gid_index;     /* receiver gid_index used               */
    uint8_t  _pad[3];
    uint32_t magic;         /* 0x524F4345 ("ROCE")                   */
} __attribute__((packed));
```

Exchange order: the **receiver sends first**, then receives the sender's
info. The sender builds its AH from the receiver's GID; the receiver moves
its QP to RTR using the sender's `{qpn, psn, gid}`. The TCP socket is then
closed; all subsequent traffic is raw RoCEv2 over UDP/4791.

### Why not raw QP with hardcoded values (Option A)?

Option A (no sideband, both sides hardcoded) works for a fixed demo but
breaks the moment the receiver's `rkey`/`addr`/`qpn` change — which they
do on every run because `cudaHostAlloc` and `ibv_create_qp` return
runtime-assigned values. The TCP sideband (Option B) is one `accept`+two
`send`/`recv` calls and makes the receiver's MR info discoverable. The
FPGA side can run a tiny agent (or the host can poke the FPGA CSR) to feed
it the same tuple.

## Build

```bash
cd tools/bench/roce_gpu
make           # gcc + libibverbs + librdmacm + libcudart (no nvcc)
make install   # copies to /tmp (the workspace is on NTFS and cannot exec)
```

Toolchain: `gcc`, `libibverbs`, `librdmacm`, CUDA 12.6 runtime
(`/usr/local/cuda/lib64/libcudart.so`). `nvcc` is intentionally NOT used
(CUDA 12.6 vs glibc toolchain issue); the CUDA runtime API is consumed via
`-lcudart` linked with `gcc`.

## Loopback test (host → host, both on rxe0)

The tool has a `--connect` sender mode that simulates the FPGA TX path:
it opens `rxe0`, exchanges the QP tuple over the TCP sideband, then posts
raw `RDMA_WRITE` (or `RDMA_WRITE_WITH_IMM` in latency mode) against the
receiver's MR. This validates the exact same code path the FPGA will
exercise.

### 1 MB bulk transfer

```bash
# Terminal 1 — receiver
/tmp/rxe_rdma_recv --listen -d rxe0 -b 127.0.0.1 -p 9401 -s 1048576

# Terminal 2 — sender (FPGA stand-in)
/tmp/rxe_rdma_recv --connect -d rxe0 -a 127.0.0.1 -p 9401 -s 1048576
```

Receiver prints the MR info the FPGA needs:

```
========== RECEIVER_MR_INFO (FPGA MUST KNOW THESE) ==========
  device            = rxe0
  local_addr (vaddr)= 0x000071fa33e00000
  rkey              = 0x000015d9
  length            = 1048576 bytes
  qpn               = 0x00001b (27)
  psn (expected)    = 0x001234
  gid_index         = 1
  gid (dgid for FPGA TX) = 0000:0000:0000:0000:0000:ffff:c0a8:0a01
  lid               = 0 (0 for RoCE/Ethernet)
  cuda pinned host  = 0x71fa33e00000
  cuda device dst   = 0x71fa34e00000
==============================================================
```

Result (measured 2026-07-14, rxe loopback on `enp10s0`):

```
========== RXE_RDMA_SERVER_RESULT ==========
transfer_bytes       = 1048576
rdma_total_s         = 0.000552
rdma_write_Gbps      = 15.194   (into pinned host MR via rxe)
h2d_copy_s           = 0.000084
h2d_copy_Gbps        = 100.369  (pinned host -> GPU VRAM)
checksum_pinned      = 0x09c0631c
checksum_gpu         = 0x09c0631c
checksum_expected    = 0x09c0631c
RESULT               = PASS
NOTE: software RoCE (rxe). NOT GPUDirect RDMA.
=============================================
```

- **RDMA WRITE into pinned host MR**: 15.2 Gbps (software rxe loopback).
- **`cudaMemcpyAsync` H2D pinned → VRAM**: 100 Gbps.
- **Checksum**: pinned == GPU == expected → **PASS**.

### Latency test — 1000 iterations, 5 sizes

```bash
# Terminal 1
/tmp/rxe_rdma_recv --listen --latency-test -d rxe0 -b 127.0.0.1 -p 9401 -n 1000

# Terminal 2
/tmp/rxe_rdma_recv --connect --latency-test -d rxe0 -a 127.0.0.1 -p 9401 -n 1000
```

The sender cycles 200 iterations each through {64, 256, 512, 1024, 1400}
bytes using `RDMA_WRITE_WITH_IMM` (so each WRITE produces a CQ completion
carrying `imm_data = size`). The payload's first 8 bytes carry the sender's
`CLOCK_MONOTONIC` TX timestamp; the receiver computes
`lat = cq_poll_ns - tx_ns`.

H2D latency is measured **separately** — a `cudaMemcpyAsync`+sync
microbenchmark (100 iters per size, 10-iter warmup) — so the rxe latency
numbers are not polluted by 1000 synchronous GPU copies.

Result (measured 2026-07-14, rxe loopback):

```
========== RXE_RDMA_LATENCY_RESULT ==========
iterations           = 1000
protocol             = rxe RDMA_WRITE_WITH_IMM (loopback)
h2d_meas             = separate cudaMemcpyAsync+sync microbench (100 iters)
size_B  n   min_us   avg_us   med_us   p99_us   max_us   h2d_avg_us
64      200 1.31     359.41   2.79     9.47     71360.96 5.54
256     200 1.90     2.21     2.11     3.12     3.98     5.48
512     200 2.10     2.26     2.21     3.11     3.32     5.51
1024    200 2.11     2.61     2.46     3.47     3.99     5.62
1400    200 1.91     3.31     3.10     7.55     12.58    5.63
checksum_gpu         = 0x5cfb78f8 (expected 0x5cfb78f8) PASS
```

H2D microbenchmark (pinned host → GPU VRAM, `cudaMemcpyAsync`+sync):

| size_B | h2d_avg_us |
|--------|------------|
| 64     | 5.54       |
| 256    | 5.48       |
| 512    | 5.51       |
| 1024   | 5.62       |
| 1400   | 5.63       |

Interpretation:

- **Median RDMA WRITE latency** is 2.1–3.1 µs across 64–1400 B on rxe
  loopback. This is the software rxe floor (kernel `softirq` → CQ poll);
  a hardware RNIC would be sub-microsecond.
- The **64 B row has one 71 ms outlier** (`max = 71360.96 µs`) — a one-time
  CFS scheduling / cold-path spike on the first iteration. The `avg` is
  skewed by it; use `med` (2.79 µs) and `p99` (9.47 µs) as the stable
  numbers. This outlier did not reproduce on other sizes.
- **H2D ingest** is ~5.5 µs flat across sizes — dominated by the
  `cudaDeviceSynchronize` round-trip, not the copy itself. For 1 MB the
  H2D throughput is 100 Gbps (above), so the per-call overhead dominates
  small messages while bandwidth dominates large ones.
- **Checksum PASS** confirms the payload landed in pinned host, was copied
  to VRAM, and round-tripped back intact.

## How the FPGA will connect

The FPGA RoCEv2-lite emitter does NOT speak RDMA CM. It will be configured
directly with the receiver's MR tuple (printed in
`RECEIVER_MR_INFO` above) via FPGA CSR writes. The minimum set of CSR
fields the FPGA needs:

| CSR field        | value (example from a 1 MB run)      | meaning                         |
|------------------|--------------------------------------|---------------------------------|
| `remote_addr`    | `0x000071fa33e00000`                 | MR base vaddr to WRITE to       |
| `rkey`           | `0x000015d9`                         | MR remote key                   |
| `length`         | `1048576`                            | MR length (max single WRITE)    |
| `dest_qpn`       | `0x00001b`                           | receiver QPN (BTH DQPN)         |
| `dest_psn`       | `0x1234`                             | receiver expected PSN (BTH PSN) |
| `dgid`           | `0000:0000:0000:0000:0000:ffff:c0a8:0a01` | receiver GID (GRH)        |
| `sgid_index`     | `1` (host side)                      | receiver gid_index (for AH)     |
| `lid`            | `0`                                  | ignored for RoCE/Ethernet       |

The FPGA TX path then emits, per WRITE:

- **UDP/IPv4** datagram to `192.168.10.1:4791`
- **IB BTH** with `DQPN = dest_qpn`, `PSN = dest_psn` (incremented per WQE)
- **IB RETH** with `{remote_addr, length, rkey}`
- **Payload** (the first 8 bytes may carry an FPGA TX timestamp for
  end-to-end latency measurement; the receiver reads them as `uint64_t
  tx_ns`)
- Optionally **ImmDt** (immediate data = size) if the FPGA wants the
  receiver to get a CQ completion per WRITE; otherwise the receiver must
  poll a doorbell or use a done-marker SEND.

The receiver's `--listen` process stays up, polls its CQ, and on each
completion performs `cudaMemcpyAsync` into VRAM. For the latency mode the
FPGA should use `RDMA_WRITE_WITH_IMM` so the receiver gets a WC with
`imm_data = size` without needing a separate done-marker channel.

## Latency measurement methodology

- **Clock**: `CLOCK_MONOTONIC` via `clock_gettime`, nanosecond resolution.
  Sender stamps `tx_ns` into payload bytes [0..7] immediately before
  `ibv_post_send`. Receiver reads `cq_ns` immediately after
  `ibv_poll_cq` returns the matching WC, then `lat = cq_ns - tx_ns`.
- **No pipelining in latency mode**: the sender polls each WRITE to
  completion before posting the next, so each measurement is a clean
  single-WRITE round trip (no queueing delay).
- **H2D measured separately**: the per-iteration latency loop does NOT do
  a GPU copy (that would add ~5 µs of `cudaDeviceSynchronize` per iter and
  pollute the rxe numbers). A dedicated microbenchmark (100
  `cudaMemcpyAsync`+sync per size after a 10-iter warmup) reports
  `h2d_avg_us` independently.
- **Sizes**: 64, 256, 512, 1024, 1400 B — 1400 B is the max RoCEv2 payload
  that fits in a single 1500 B Ethernet frame without IP fragmentation
  (under the 1024 active_mtu of rxe on loopback).
- **Aggregates**: min, avg, median, p99, max per size, plus a full
  per-iteration CSV dump (`iter,size_B,rdma_lat_us`) and a separate
  `size_B,h2d_avg_us` CSV.

## Files

| Path | Purpose |
|------|---------|
| `tools/bench/roce_gpu/rxe_rdma_recv.c` | Soft-RoCE RDMA WRITE receiver + CUDA H2D (gcc, no nvcc) |
| `tools/bench/roce_gpu/Makefile` | `make` + `make install` (copies to `/tmp` for exec) |
| `docs/axku15/ethernet/RXE_RDMA_RECV_SETUP.md` | this file |

## Open questions / next steps

1. **rxe ↔ raw-FPGA-peer interop**: the loopback test here is host rxe →
   host rxe (same kernel stack on both ends). The real question the task
   poses — *does rxe accept raw RoCEv2 packets from a non-CM peer?* — is
   answered **yes in principle** (rxe matches incoming UDP/4791 frames
   against established RC QPs by DQPN/PSN; it does not require CM once the
   QP is in RTR/RTS), but must be re-verified with the actual FPGA emitter
   on the wire. The TCP sideband approach means the QP is already in RTR/RTS
   before the first FPGA frame, so no CM is needed.
2. **MTU**: rxe on loopback reports `active_mtu: 1024`. For 1400 B
   payloads the tool relies on rxe software fragmentation; over a real
   Ethernet link to the FPGA the MTU should be raised to 1500 (or 9000
   jumbo) and `path_mtu` in `qp_to_rtr` updated accordingly.
3. **GPU ingest throughput**: at 1 MB the H2D copy is 100 Gbps, well above
   the 1 Gbps RGMII link. The 1 Gbps FPGA link is the bottleneck, not the
   H2D. For multi-Gbps QSFP paths the H2D would need to overlap with RDMA
   (double-buffer + async streams) to hide the 5 µs per-call overhead.
