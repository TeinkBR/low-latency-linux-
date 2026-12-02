# ActiveSDK GPU Direct Capture Pipeline — Deployment Summary

> Workflow summary for deploying the ActiveSDK zero-copy GPUDirect pipeline on
> Ubuntu 22.04.5 (lowlatency kernel) with NVIDIA RTX A2000 12GB for cold atom
> fluorescence imaging.
>
> **System location:** Mainland China (TUNA mirror used for packages)
> **Date:** 2026-06-02

---

## 1. Project Overview

| Component | Description |
|---|---|
| **ActiveSDK** | Pure software pipeline replacing VHDL FPGA modules with CUDA GPU kernels |
| **Frame Grabber** | Active Silicon FireBird CoaXPress (via vendor PHX SDK) |
| **GPU** | NVIDIA RTX A2000 12GB (CUDA arch sm_86) |
| **Zero-copy** | GPUDirect: camera DMA → GPU VRAM via PHX_BufferRegister + nvidia-peermem |
| **RT Pattern** | ISR → eventfd → SCHED_FIFO worker thread (pinned to isolated CPU core) |
| **CUDA Kernels** | Threshold evaluator (warp-reduction), ROI crop (port of VHDL `threshold_evaluator.vhd`) |
| **Build Mode** | Stub mode (no vendor PHX_ROOT); links against CUDA toolkit only |

---

## 2. System Baseline

| Parameter | Value |
|---|---|
| **OS** | Ubuntu 22.04.5 LTS |
| **Kernel** | `5.15.0-179-lowlatency` |
| **CPU** | AMD (4+ cores, cores 2-3 isolated for RT worker) |
| **GPU** | RTX A2000 12GB |
| **NVIDIA Driver** | 595.71.05 (compiled from source, signed with MOK for SecureBoot) |
| **CUDA Toolkit** | 12.6 (installed via `.deb` network repo) |
| **nvidia-peermem** | Built from NVIDIA driver source, loaded via `modprobe` |

---

## 3. Deployment Phases

### Phase 1 — Mirror Migration

**Problem:** Default `tw.archive.ubuntu.com` mirror is slow from mainland China.

**Solution:** Switched to TUNA (Tsinghua University) mirror.

```bash
# In /etc/apt/sources.list:
# Replace all occurrences of tw.archive.ubuntu.com → mirrors.tuna.tsinghua.edu.cn
sudo sed -i 's|tw.archive.ubuntu.com|mirrors.tuna.tsinghua.edu.cn|g' /etc/apt/sources.list
sudo apt update   # 2-second response time ✅
```

---

### Phase 2 — Lowlatency Kernel Installation

**Problem:** Stock generic kernel lacks real-time tuning. Lowlatency kernel provides preemptible scheduling needed for deterministic ISR→worker dispatch.

**Solution:** Installed `linux-image-5.15.0-179-lowlatency` from TUNA mirror.

```bash
sudo apt install linux-image-5.15.0-179-lowlatency linux-headers-5.15.0-179-lowlatency
# Rebooted into new kernel
```

**Verified:**
```bash
$ uname -r
5.15.0-179-lowlatency ✅
```

---

### Phase 3 — NVIDIA Driver + CUDA Toolkit

**Driver Source Build** (necessary because no pre-built 595.71.05 for lowlatency kernel):

```bash
# 1. Download NVIDIA-Linux-x86_64-595.71.05.run from NVIDIA
# 2. Extract to /usr/src/nvidia-595.71.05
# 3. Build modules against lowlatency kernel source:
sudo make -j$(nproc) modules SYSSRC=/lib/modules/$(uname -r)/build
sudo make modules_install
# 4. Install driver (nvidia.ko, nvidia-peermem.ko, etc.)
```

**CUDA Toolkit 12.6:**

```bash
# Installed via network .deb repo from developer.download.nvidia.com
# CUDA path: /usr/local/cuda-12.6 (symlink: /usr/local/cuda → cuda-12.6)
```

**Verified:**
```bash
$ nvidia-smi
RTX A2000 12GB | Driver 595.71.05 | CUDA 13.2 ✅
```

---

### Phase 4 — GRUB Tuning (CPU Isolation)

**Purpose:** Reserve CPU cores 2,3 exclusively for the SCHED_FIFO worker thread.

```bash
# In /etc/default/grub:
GRUB_CMDLINE_LINUX_DEFAULT="quiet splash isolcpus=2,3 nohz_full=2,3 rcu_nocbs=2,3 processor.max_cstate=1 amd_idle.max_cstate=0"

sudo update-grub
```

| Parameter | Effect |
|---|---|
| `isolcpus=2,3` | Kernel won't schedule regular tasks on cores 2,3 |
| `nohz_full=2,3` | Disable timer ticks on cores 2,3 (reduces jitter) |
| `rcu_nocbs=2,3` | Offload RCU callbacks from cores 2,3 |
| `processor.max_cstate=1` | Prevent deep C-states (wakeup latency) |

**Verified:**
```bash
$ cat /sys/devices/system/cpu/isolated
2-3 ✅
```

---

### Phase 5 — Real-Time Scheduler Configuration

**Purpose:** Allow SCHED_FIFO threads to run without throttling, and allow unlimited memory locking for deterministic CUDA operations.

```bash
# /etc/sysctl.d/99-realtime.conf
kernel.sched_rt_runtime_us = -1
```

```bash
# /etc/security/limits.conf
*               hard    memlock         unlimited
*               soft    memlock         unlimited
```

```bash
# /etc/sudoers.d/teink-nopasswd
teink ALL=(ALL) NOPASSWD:ALL
```

**Verified:**
```bash
$ cat /proc/sys/kernel/sched_rt_runtime_us
-1 ✅
```

---

### Phase 6 — SecureBoot MOK Enrollment

**Problem:** SecureBoot blocks unsigned `nvidia.ko`. NVIDIA modules built from source lack a valid signature.

**Solution:** Generated Machine Owner Key (MOK), signed all NVIDIA kernel modules, enrolled the key via MOK Manager.

```bash
# Generate signing key
openssl req -new -x509 -newkey rsa:2048 -keyout /tmp/MOK.key \
    -outform DER -out /tmp/MOK.der -nodes -days 3650 \
    -subj "/CN=NVIDIA Module Signing Key/"

# Sign each .ko
for mod in /lib/modules/$(uname -r)/kernel/drivers/video/nvidia*.ko; do
    sudo /usr/src/linux-headers-$(uname -r)/scripts/sign-file sha256 \
        /tmp/MOK.key /tmp/MOK.der "$mod"
done

# Reboot → MOK Manager prompt → Enroll MOK → Continue
```

**Verified after reboot:**
```bash
$ sudo modprobe nvidia            # succeeds ✅
$ nvidia-smi                      # succeeds ✅
```

---

### Phase 7 — nvidia-peermem Module

**Purpose:** Enable GPUDirect peer-to-peer DMA (FireBird camera → GPU VRAM).

```bash
sudo modprobe nvidia-peermem
```

**Verified:**
```bash
$ lsmod | grep nvidia_peermem
nvidia_peermem           16384  0 ✅
```

---

### Phase 8 — ActiveSDK Build

#### 8.1 Initial Failure — `<cuda.h>` Not Found

**Root cause:** `CMakeLists.txt` only added `${CMAKE_SOURCE_DIR}/include` to `target_include_directories` for CXX targets. CUDA toolkit path (`/usr/local/cuda-12.6/include`) was missing.

**Fix:** Added `find_package(CUDAToolkit REQUIRED)` and `${CUDAToolkit_INCLUDE_DIRS}` to both targets.

```cmake
# CMakeLists.txt (after project() block)
find_package(CUDAToolkit REQUIRED)
message(STATUS "CUDAToolkit include dirs: ${CUDAToolkit_INCLUDE_DIRS}")

# In include paths section:
target_include_directories(active_capture PRIVATE
    ${CMAKE_SOURCE_DIR}/include ${CUDAToolkit_INCLUDE_DIRS})
target_include_directories(latency_benchmark PRIVATE
    ${CMAKE_SOURCE_DIR}/include ${CUDAToolkit_INCLUDE_DIRS})
```

#### 8.2 Build Failure — `capture_worker.cpp` Errors

| Error | Root Cause | Fix |
|---|---|---|
| `'mlockall' not declared` | Missing `#include <sys/mman.h>` | Added `#include <sys/mman.h>` |
| `'BufferHandle' not declared` | Unqualified name in class body | Changed to `active_sdk::BufferHandle*` |
| `'phx_get_registered_buffer' not declared` | Unqualified call | Changed to `active_sdk::phx_get_registered_buffer()` |
| `'phx_get_buffer_address' not declared` | Unqualified call in ISR | Changed to `active_sdk::phx_get_buffer_address()` |

#### 8.3 Link Failure — `allocate_gpu_buffer` / `free_gpu_buffer` Undefined

**Root cause:** `memory_manager.cpp` had `using namespace active_sdk;` but defined functions in global namespace. Declarations in `active_sdk.h` are inside `namespace active_sdk {}`.

**Fix:** Wrapped definitions in `namespace active_sdk { }`.

```cpp
// memory_manager.cpp
namespace active_sdk {

bool allocate_gpu_buffer(BufferHandle* h, size_t size) { ... }
bool free_gpu_buffer(BufferHandle* h) { ... }

} // namespace active_sdk
```

#### 8.4 Link Failure — `__atomic_load` / `__atomic_store` Undefined

**Root cause:** `std::atomic<active_sdk::KernelResult>` uses 128-bit atomic operations (struct is > 8 bytes), requiring `libatomic`.

**Fix:** Added `atomic` to linked libraries.

```cmake
target_link_libraries(active_capture PRIVATE Threads::Threads atomic)
```

---

## 4. Benchmark Results

### `latency_benchmark` (2048×2048 MONO8 threshold kernel)

| Metric | Value |
|---|---|
| Iterations | 500 (50 warmup) |
| **Min** | **63.3 µs** |
| **Median** | **63.8 µs** |
| **Mean** | **64.0 µs** |
| **Max** | **66.9 µs** |
| **StdDev** | **0.62 µs** |
| **Max Throughput** | **~15,672 FPS** |

Histogram (tight distribution around 63-64 µs):
```
63.296 – 63.654 µs: ############################################## (231)
63.654 – 64.013 µs: #### (22)
64.013 – 64.371 µs: ############### (79)
64.371 – 64.730 µs: ############################# (147)
64.730 – 65.088 µs: (1)
65.088 – 65.446 µs: (3)
65.446 – 65.805 µs: # (7)
66.522 – 66.880 µs: ## (10)
```

### `active_capture --dry-run`

```
Dry run: exercising fallback frame path without PHX capture
[FRAME 1] source=fallback-cudaMalloc ptr=0x7fc10ce00000
Dry run complete. Frame 1 | kernel=0.272576 ms | threshold=ok ✅
```

> Note: `pthread_setschedparam failed: Operation not permitted` is expected for non-root.
> Grant with: `sudo setcap cap_sys_nice=ep ./build/active_capture`

---

## 5. fstab Configuration — Windows D: Drive Auto-Mount

Added to `/etc/fstab` for automatic NTFS mount on boot:

```
UUID=7B60CECA750C6248 /media/teink/7B60CECA750C6248 ntfs-3g defaults,uid=1000,gid=1000,dmask=027,fmask=137,noatime,big_writes 0 0
```

Options:
- `uid=1000,gid=1000` — owned by user `teink`
- `dmask=027` — directories: `rwxr-x---` (750)
- `fmask=137` — files: `rw-r-----` (640)
- `noatime` — skip access time updates for performance
- `big_writes` — increase write throughput

---

## 6. Verified System State Checklist

| Check | Status |
|---|---|
| `uname -r` → `5.15.0-179-lowlatency` | ✅ |
| `nvidia-smi` → RTX A2000, driver 595.71.05, CUDA 13.2 | ✅ |
| `cat /sys/devices/system/cpu/isolated` → `2-3` | ✅ |
| `cat /proc/sys/kernel/sched_rt_runtime_us` → `-1` | ✅ |
| `ulimit -l` → unlimited | ✅ |
| `sudo modprobe nvidia` → success | ✅ |
| `sudo modprobe nvidia-peermem` → success | ✅ |
| ActiveSDK `latency_benchmark` builds & runs | ✅ |
| ActiveSDK `active_capture` builds & runs (dry-run) | ✅ |
| Windows D: drive in `/etc/fstab` | ✅ |

---

## 7. File Change Log

| File | Change |
|---|---|
| `/etc/apt/sources.list` | Taiwan → TUNA China mirror |
| `/etc/default/grub` | Added `isolcpus=2,3 nohz_full=2,3 rcu_nocbs=2,3 processor.max_cstate=1 amd_idle.max_cstate=0` |
| `/etc/sysctl.d/99-realtime.conf` | Created: `kernel.sched_rt_runtime_us=-1` |
| `/etc/security/limits.conf` | Added `* hard/soft memlock unlimited` |
| `/etc/sudoers.d/teink-nopasswd` | Created: passwordless sudo for `teink` |
| `/etc/fstab` | Added Windows D: drive (UUID) auto-mount entry |
| `/tmp/MOK.key`, `/tmp/MOK.der` | Created: NVIDIA module signing key pair |
| `ActiveSDK/CMakeLists.txt` | Added `find_package(CUDAToolkit)`, `CUDAToolkit_INCLUDE_DIRS`, `atomic` link |
| `ActiveSDK/src/capture_worker.cpp` | Added `#include <sys/mman.h>`, namespace-qualified `active_sdk::` calls |
| `ActiveSDK/src/memory_manager.cpp` | Wrapped definitions in `namespace active_sdk {}` |
| `ActiveSDK/include/config.h` | Fixed `__align__(16)` → `alignas(16)` for GCC compatibility |

---

## 8. Build Commands (Quick Reference)

```bash
# Configure and build
export PATH=/usr/local/cuda-12.6/bin:$PATH
cd /media/teink/7B60CECA750C6248/MartriQ-FPGA/ActiveSDK
cmake -B build
cmake --build build -j$(nproc)

# Run tests
./build/latency_benchmark
./build/active_capture --dry-run

# Grant RT scheduling capability
sudo setcap cap_sys_nice=ep ./build/active_capture

# Full capture (requires vendor SDK at PHX_ROOT)
export PHX_ROOT=/path/to/ActiveSDK
cmake -B build -DPHX_ROOT=$PHX_ROOT
cmake --build build -j$(nproc)
sudo ./build/active_capture
```

---

## 9. Key Lessons

1. **TUNA mirror is essential** from mainland China — 2-second `apt update` vs. timeout from Taiwan mirror.
2. **Lowlatency kernel** needs matching `linux-headers` for NVIDIA module compilation.
3. **SecureBoot + custom modules** requires MOK key generation, signing, and enrollment — a one-time reboot process.
4. **`find_package(CUDAToolkit)`** is the modern CMake way to get CUDA include paths; `CMAKE_CUDA_COMPILER` alone does not set include paths for CXX targets.
5. **`std::atomic<T>` for T > 8 bytes** needs `-latomic` on x86_64 GCC.
6. **Namespace discipline** matters in C++ — functions declared inside `namespace active_sdk {}` in the header must be defined in the same namespace in the `.cpp` file.
