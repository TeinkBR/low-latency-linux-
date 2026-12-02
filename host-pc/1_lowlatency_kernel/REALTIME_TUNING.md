# Real-Time Kernel Tuning Guide

## Overview

For cold atom fluorescence imaging at 10–100 Hz frame rates, the critical requirement is **deterministic latency** — not raw throughput. This guide documents how to configure your Linux system for SCHED_FIFO real-time scheduling, CPU isolation, and memory locking.

## 1. Kernel Parameters

### GRUB Configuration

Add these parameters to `/etc/default/grub`:

```
GRUB_CMDLINE_LINUX_DEFAULT="isolcpus=2,3 nohz_full=2,3 rcu_nocbs=2,3 intel_idle.max_cstate=0 processor.max_cstate=0"
```

- `isolcpus=2,3` — Isolate CPU cores 2 and 3 from the kernel scheduler
- `nohz_full=2,3` — Disable timer ticks on isolated cores
- `rcu_nocbs=2,3` — Move RCU callbacks away from isolated cores
- `intel_idle.max_cstate=0` — Prevent deep C-states (reduces wakeup latency)

After editing:

```bash
sudo update-grub && sudo reboot
```

Verify isolation:

```bash
# Check that core 2 has no regular tasks
ps -eo pid,cpuid,cmd | awk '$2 == 2 && $1 != "PID"'
```

### Real-Time Group Limits

Set the RT time budget to allow SCHED_FIFO threads to run indefinitely:

```bash
echo -1 | sudo tee /proc/sys/kernel/sched_rt_runtime_us
```

Make permanent:

```bash
echo "kernel.sched_rt_runtime_us=-1" | sudo tee /etc/sysctl.d/99-realtime.conf
```

## 2. mlockall and Page Fault Prevention

The worker thread calls `mlockall(MCL_CURRENT | MCL_FUTURE)` to prevent page faults during capture. Verify:

```bash
# Check locked memory for the process
grep "locked" /proc/$(pidof active_capture)/status
```

Increase the limit for locked memory in `/etc/security/limits.conf`:

```
*               hard    memlock         unlimited
*               soft    memlock         unlimited
```

## 3. NVIDIA GPUDirect Configuration

### nvidia-peermem

```bash
sudo apt install nvidia-peermem
sudo modprobe nvidia-peermem

# Verify
lsmod | grep nvidia_peermem
```

### GPU BAR1 Size

Ensure BAR1 is large enough for framed buffers:

```bash
nvidia-smi --query-gpu=memory.bar1 --format=csv
```

For 4 × 4 MB buffers, BAR1 must be ≥ 16 MB.

## 4. ActiveSDK IRQ Affinity

Pin the FireBird card's interrupt to an isolated CPU core:

```bash
# Find the FireBird IRQ number
grep phx /proc/interrupts | awk '{print $1}' | tr -d ':'

# Set affinity to core 2 (bitmask: 0x04)
echo 04 | sudo tee /proc/irq/<IRQ_NUM>/smp_affinity
```

## 5. Benchmarking Expected Latency

Use the `latency_benchmark` target to measure kernel timing:

```bash
cmake -B build && cmake --build build
sudo ./build/latency_benchmark
```

Expected results for a 2048×2048 MONO8 frame:

| Metric | Expected (µs) |
|--------|--------------|
| Kernel min | < 50 |
| Kernel median | ~ 80–120 |
| Kernel max | < 200 |
| Full pipeline | < 500 |

## 6. Jitter Reduction Checklist

- [ ] `isolcpus` in kernel cmdline
- [ ] `sched_rt_runtime_us = -1`
- [ ] `mlockall` at worker thread start
- [ ] `SCHED_FIFO` priority 90
- [ ] CPU affinity set (no migration)
- [ ] GPU in same PCIe root complex as FireBird
- [ ] IOMMU disabled or GPU in passthrough group
- [ ] `intel_idle.max_cstate=0`
- [ ] ActiveSDK IRQ pinned to isolated core
