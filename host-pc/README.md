# host-pc — low-latency Linux on the receiving PC

This folder covers the PC side of the link: the Linux machine that receives camera ROI data sent by the AXKU15 FPGA over
**RJ45 1 GbE**. The data arrives as RoCEv2-lite RDMA WRITEs from the FPGA fabric, is decoded by Soft-RoCE,
and is handed to an NVIDIA GPU.

Everything here was copied unchanged from `TeinkBR/MartriQ-FPGA`, with two exceptions: four committed x86 binaries were left
out, and this README is new. Every file's source branch, commit and path is in [`MANIFEST.tsv`](MANIFEST.tsv).
FPGA RTL, block designs and constraints stay in MartriQ-FPGA.

## Data path

```
AXKU15 (RoCEv2-lite TX in fabric) ──RJ45 1GbE──► i226-V enp10s0 (192.168.10.1/24)
   → NIC IRQ / NAPI on a pinned core → rxe0 (Soft-RoCE, UDP 4791, GID index 1)
   → RDMA WRITE lands in a registered MR (pinned host memory)
   → cudaMemcpyAsync → RTX A2000 VRAM            (or nvidia-peermem MR, see below)
```

## Folders

| Folder | Contents | Start with |
|---|---|---|
| `1_lowlatency_kernel/` | Ubuntu 22.04.5 build of the receive PC: `linux-lowlatency` kernel, GRUB isolation, RT limits, NVIDIA driver built from source + MOK signing, `nvidia-peermem` | `ACTIVESDK_DEPLOYMENT_SUMMARY.md`, `setup_ubuntu.sh`, `REALTIME_TUNING.md` |
| `2_nic_irq_tuning/` | Runtime knobs for the RJ45 receive path (coalescing, IRQ pinning, busy-poll, governor/C-states) with apply order, research and expected gains | `host_tuning_apply_order.md`, `host_latency_tune.sh` |
| `3_rdma_gpu_receive/` | Soft-RoCE (`rxe`) and Soft-iWARP (`siw`) receivers that land FPGA RDMA WRITEs in pinned memory → GPU; perftest and stage-gate scripts | `docs/RXE_RDMA_RECV_SETUP.md`, `roce_gpu/README.md` |
| `4_measurement/` | tshark nanosecond wire-timestamp harness and one-way latency scripts used for every published number | `measurement_contract.md`, `measure_doorbell_wire_latency.py` |

## The kernel setup (from `1_lowlatency_kernel/`)

| Item | Value |
|---|---|
| OS | Ubuntu 22.04.5 |
| Kernel | `5.15.0-179-lowlatency`, the stock Ubuntu `linux-image-…-lowlatency` package (installed from a mirror, not compiled locally) |
| GRUB | `isolcpus=2,3 nohz_full=2,3 rcu_nocbs=2,3 processor.max_cstate=1 amd_idle.max_cstate=0` |
| RT limits | `kernel.sched_rt_runtime_us=-1`; memlock unlimited |
| GPU | RTX A2000 12 GB, driver 595.71.05 built from source for the lowlatency kernel and MOK-signed for Secure Boot; `nvidia-peermem` loaded |

## Read before reusing

- **Two host kernels appear in the source docs.** The RJ45/RoCE benchmark docs (`2_`, `3_`, `4_`) record runs on the
  stock `7.0.0-27-generic` kernel, with the receive core pinned to **CPU 30**. Those docs also say
  "no GPUDirect / peermem" on that kernel. The lowlatency setup in `1_` isolates **CPUs 2,3** and
  has `nvidia-peermem`. When applying the tuning on the lowlatency kernel, pin to an isolated core, for example
  `sudo bash host_latency_tune.sh --nic enp10s0 --cpu 2`, and pass the same core to the measurement scripts.
- **Expected gain from host tuning.** By the repo's own measurement, runtime host tuning alone did not move first-frame latency
  (~5.0 ms → ~5.0 ms). That latency is dominated by the FPGA and its firmware. Host tuning mainly reduces p99 jitter.
- **Hard-coded paths.** Some scripts carry absolute paths from the original bench, such as `/home/teink/...` and
  Xilinx license file paths. Adjust them for a new machine.
- **Not yet re-tested.** None of this has been run from this repo. It is a provenance-tracked copy.
