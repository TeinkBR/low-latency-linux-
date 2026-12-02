# GPUDirect RDMA Compatibility

## Tested Platform

| Component | Version |
|-----------|---------|
| GPU | NVIDIA RTX series (30xx / 40xx / 50xx) |
| Linux kernel | **5.15.0-179-lowlatency** (Ubuntu 22.04.3) |
| NVIDIA driver | **550.x** (verified with CUDA 12.6) |
| CUDA toolkit | **12.6** (sm_86 / sm_89) |
| nvidia-peermem | In-tree module (available via `apt install nvidia-peermem`) |
| FireBird UMD | Custom user-mode driver (see `FIREBIRD_REVERSE_ENGINEERING.md`) |
| Kernel modules | `aslenum`, `aslcxp`, `aslser`, `asldma` (patched — gate bypass applied) |

> **Note:** The Active Silicon vendor SDK (`libphxapi.so` / `libastl.so`) is **not required**. All hardware access is performed through the custom UMD (`firebird_umd.cpp`) which communicates directly with the kernel modules via ioctls and BAR0 mmap.

## Prerequisites

### 1. BIOS settings

- Enable `Above 4G Decoding`
- Enable `Resizable BAR` (Resizable BAR on supported GPUs)
- Disable IOMMU or set to passthrough mode if possible
- If IOMMU must be enabled, verify GPU is in the same IOMMU group as the FireBird

### 2. Kernel modules

```bash
sudo apt install nvidia-peermem
sudo modprobe nvidia-peermem
```

### 3. Verify GPUDirect is enabled

```bash
nvidia-smi --query-gpu=gpu_bus_id --format=csv,noheader
# Check that BAR1 is large enough
nvidia-smi --query-gpu=memory.bar1 --format=csv
```

### 4. Load FireBird kernel modules (patched)

```bash
# Load in dependency order (must be after nvidia-peermem for GPUDirect)
sudo modprobe aslenum
sudo modprobe aslcxp
sudo modprobe aslser
sudo modprobe asldma

# Verify device nodes
ls -la /dev/aslenum* /dev/aslcxp* /dev/asldma*
```

> **⚠️ asldma.ko must be patched** to bypass the exclusive-access gatekeeper. See `HARDWARE_BRINGUP.md` for the NOP-patch procedure (file offset 0x82c, 6× NOP replacing `jne` to EBUSY).

### 5. Verify UMD hardware access

```bash
# Build UMD test tool
g++ -std=c++17 -O2 -o /tmp/firebird_umd_test \
    ActiveSDK/tools/firebird_umd_test.cpp \
    ActiveSDK/src/firebird_umd.cpp -lpthread

# Run info test
sudo /tmp/firebird_umd_test --info
```

## DMA Buffer Strategy with UMD

The UMD supports three DMA buffer strategies, depending on PHX_ALLOC availability:

### Strategy A: PHX_ALLOC (Preferred — True DMA buffers)

If the PHX_ALLOC ioctl (`0xc030440b`) can be enabled (module parameter still under investigation):

```cpp
// 1. Allocate DMA buffer via kernel driver
ioctl(dma_fd, PHX_ALLOC, &alloc_req);
// → returns physically-contiguous buffer with PCIe physical address

// 2. Register with nvidia-peermem for GPUDirect P2P
// (physical address passed to GPU driver)

// 3. Map to userspace
void* buf = mmap(NULL, size, PROT_READ|PROT_WRITE, MAP_SHARED, dma_fd, 0);
```

### Strategy B: Registered Host Buffers (Fallback — Working)

Using the working PHX_REGISTER (`0xc030440d`) ioctl with host-allocated memory:

```cpp
// 1. Allocate page-aligned host memory
void* buf = aligned_alloc(4096, size);

// 2. Register with kernel driver
struct phx_ioctl_data reg = {};
reg.field_0x08 = (uint64_t)buf;   // pointer to buffer
// Call PHX_REGISTER ioctl

// 3. Register with CUDA for GPU access
cudaHostRegister(buf, size, cudaHostRegisterMapped);
```

### Strategy C: memfd + cudaHostRegister (Current Implementation)

Current placeholder — no physical DMA address, but sufficient for testing the pipeline:

```cpp
// From firebird_umd.cpp dma_alloc()
int fd = memfd_create("asl-dma", MFD_CLOEXEC);
ftruncate(fd, size);
void* buf = mmap(NULL, size, PROT_READ|PROT_WRITE, MAP_SHARED, fd, 0);

// Register with CUDA
cudaHostRegister(buf, size, cudaHostRegisterMapped);
```

## Known Working Combinations

| Kernel | NVIDIA Driver | nvidia-peermem | FireBird Modules | Status |
|--------|---------------|----------------|------------------|--------|
| **5.15.0-179-lowlatency** | **550.x** | **in-tree** | **aslenum/aslcxp/aslser/asldma (patched)** | **✅ Verified** |
| 6.2.0-26-generic | 545.23.08 | built-in | Not tested on this kernel | ⚠️ May need module rebuild |
| 6.5.0-14-generic | 550.54.15 | built-in | Not tested on this kernel | ⚠️ May need module rebuild |
| 6.8.x | 550.xx | built-in | Not tested on this kernel | ⚠️ May need module rebuild |

## Troubleshooting

### nvidia-peermem fails to load

```bash
# Check kernel version
uname -r

# Manually insert
sudo modprobe nvidia-peermem

# Check for errors
dmesg | grep nvidia_peermem
```

### PHX_ALLOC returns ENOTSUPP (524)

This is expected — the PHX_ALLOC ioctl checks a global module parameter (flag at VMA 0xc41 in `asldma.ko`). The exact parameter name or initialization sequence is still under investigation.

**Workaround:** Use Strategy B (PHX_REGISTER with host buffers) or Strategy C (memfd + cudaHostRegister) instead.

### EBUSY on DMA ioctls (even after patch)

```bash
# Verify patched module is actually loaded
lsmod | grep asldma

# Check module bytes
sudo dd if=/lib/modules/$(uname -r)/kernel/drivers/misc/asldma.ko \
  bs=1 skip=$((0x82c)) count=6 2>/dev/null | xxd
# Expected: 90 90 90 90 90 90

# If unpatched: reload from backup, re-apply patch, restart
```

### ISR callback not firing

- The UMD uses epoll-based interrupt monitoring (not kernel ISR callbacks)
- Verify epoll fd creation: `create_interrupt_epoll()` must be called after `open_board()`
- Check interrupt register: `BAR0 + DMA_base + 0x1008` — write 1 to acknowledge
- Test with `firebird_umd_test --intr` (timed wait, no hardware interrupt required)

### Camera not detected by DCAM-API

```bash
# Verify CXP link status
sudo /tmp/firebird_umd_test --regs
# Link 0 CXP status should read 0x1F (bits 0-4)

# Test DCAM-API detection (independent of UMD)
python3 dcam_control/dcam_test_usb.py --info
```

## Fallback: Host-RAM Path

If GPUDirect fails, fall back to host-RAM buffers:

```cpp
cudaHostAlloc(&ptr, size, cudaHostAllocDefault);
// Pass to phx_register_buffer (UMD records the pointer)
// Then cudaMemcpy from host to device in the worker thread
```

Or use the UMD's memfd-based allocation which supports `cudaHostRegister` for GPU access without physical DMA addresses.

## References

- `FIREBIRD_REVERSE_ENGINEERING.md` — Full kernel module disassembly, gate bypass, ioctl handler map
- `HARDWARE_BRINGUP.md` — Step-by-step bringup with kernel module patch procedure
- `UMD_ARCHITECTURE.md` — UMD design, ioctl interface, interrupt model
- `nvidia-peermem` — https://docs.nvidia.com/cuda/gpudirect-rdma/
