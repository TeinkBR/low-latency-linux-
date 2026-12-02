## ActiveSDK Dual Boot Deployment Plan

I've reviewed the entire ActiveSDK codebase. Here's my analysis of **why you need dual boot specifically**, followed by the step-by-step plan.

---

### Why WSL2 Won't Work for ActiveSDK Testing

The ActiveSDK pipeline requires **direct hardware access** that WSL2 cannot provide:

| Requirement | WSL2 | Dual Boot |
|---|---|---|
| **FireBird PCIe card access** (PHX_init, PHX_BufferRegister) | ❌ No PCIe passthrough | ✅ Full hardware access |
| **nvidia-peermem kernel module** (GPUDirect DMA to GPU VRAM) | ❌ Module loads on Windows host, not WSL | ✅ Native kernel module |
| **SCHED_FIFO real-time priority** (priority 90, mlockall) | ⚠️ Limited by Windows scheduler | ✅ Full RT scheduling |
| **isolcpus + nohz_full** (CPU isolation for deterministic latency) | ❌ No kernel cmdline control | ✅ GRUB cmdline params |
| **PCIe MMIO BAR access** (PciSwitcher class mmap's sysfs) | ❌ No sysfs PCIe access | ✅ Direct /sys/bus/pci access |
| **GPU physical address for GPUDirect** (nvidia-peermem) | ❌ No GPU phys addr in WSL2 | ✅ Native CUDA + peermem |

**Conclusion:** Dual boot is **necessary**, not optional, for ActiveSDK hardware testing.

---

### Phase 1: Disk Preparation (Windows Side)

**Current partition layout:**
```
Partition 1: 300 MB  — EFI System Partition (ESP)
Partition 2:  16 MB  — MSR (Reserved)
Partition 3: 300 GB  — C: (Windows)
Partition 4: 1.4 TB  — D: (Data)
```

**Action:** Shrink D: by 100 GB to create space for Ubuntu root + swap:

```powershell
# PowerShell as Administrator
# Shrink D: by 100 GB
Resize-Partition -DriveLetter D -Size ((Get-Partition -DriveLetter D).Size - 100GB)
```

After shrinking, you'll have 100 GB unallocated space at the end of the disk for:
- **Ubuntu root partition** (ext4, ~85 GB) — `/`
- **Swap partition** (16 GB) — matches your 32 GB RAM recommendation
- Leave remaining free for future flexibility

---

### Phase 2: Create Bootable USB with Rufus/Ventoy

Since your previous attempt (extracting ISO to U: partition) failed, the simplest approach is a **USB installer**:

**Option A: Rufus (Recommended)**
```powershell
# Download Rufus from https://rufus.ie
# Insert 8 GB+ USB stick
# Rufus → Device: USB → Boot selection: D:\ubuntu-22.04.5-desktop-amd64.iso
# Partition scheme: GPT → Target: UEFI (non-CSM)
# START → Write in ISO mode (not DD mode)
```

**Option B: Ventoy** (already has `ventoy_setup.ps1` on D:)
- Install Ventoy to USB (it creates a multi-boot data partition)
- Copy the ISO file to the Ventoy data partition
- Boot from USB → select the Ubuntu ISO from Ventoy menu

---

### Phase 3: Install Ubuntu 22.04

1. **Enter BIOS** (F2/Del at boot):
   - Set boot order: **USB first**
   - Disable Secure Boot temporarily (re-enable after install)
   - Enable **Above 4G Decoding**
   - Enable **Resizable BAR**
   - Set IOMMU to **disabled** or **passthrough** if the BIOS has this option

2. **Boot from USB** → Select "Install Ubuntu"

3. **Partitioning** — Choose "Something else" and set up:
   ```
   /dev/nvme0n1p5 (85 GB) → ext4 → mount: /
   /dev/nvme0n1p6 (16 GB) → swap → use as: swap
   ```
   - **Do NOT** touch the EFI partition (Windows bootloader stays safe)

4. **Installation options:**
   - Create user account
   - Choose "Install third-party software" (for NVIDIA driver)
   - Wait for install to complete
   - Reboot (remember to remove USB)

---

### Phase 4: Post-Install — Run `setup_ubuntu.sh`

I've already created the automation script at **`d:\MartriQ-FPGA\setup_ubuntu.sh`** (62 lines). After Ubuntu boots:

```bash
# Mount the Windows D: drive to access the script
sudo mkdir -p /mnt/windows_d
sudo mount -t ntfs-3g /dev/nvme0n1p4 /mnt/windows_d

# Copy and run the setup script
cp /mnt/windows_d/MartriQ-FPGA/setup_ubuntu.sh ~/
chmod +x setup_ubuntu.sh
./setup_ubuntu.sh
```

This will:
1. ✅ System update & upgrade
2. ✅ NVIDIA driver via `ubuntu-drivers autoinstall`
3. ✅ Build tools (build-essential, cmake, git)
4. ✅ CUDA 12.6 toolkit
5. ✅ `nvidia-peermem` for GPUDirect RDMA
6. ✅ 16 GB swapfile
7. ✅ Mount Windows D: drive (ntfs-3g)
8. ✅ Lowlatency kernel (`linux-lowlatency`)
9. ✅ GRUB tuning: `isolcpus=2,3 nohz_full=2,3 rcu_nocbs=2,3`
10. ✅ Real-time scheduling limits (`sched_rt_runtime_us=-1`, `memlock unlimited`)

Then reboot and select the **lowlatency kernel** in GRUB Advanced.

---

### Phase 5: Build & Test ActiveSDK

After reboot with lowlatency kernel:

```bash
# 1. Verify the system
uname -r                  # should show 'lowlatency'
cat /sys/devices/system/cpu/isolated  # should show 2,3
nvidia-smi                # should detect GPU

# 2. Mount D: drive and copy ActiveSDK
sudo mkdir -p /mnt/windows_d
sudo mount /dev/nvme0n1p4 /mnt/windows_d
cp -r /mnt/windows_d/MartriQ-FPGA/ActiveSDK ~/
cd ~/ActiveSDK

# 3. Set PHX_ROOT (Active Silicon SDK)
export PHX_ROOT=/opt/ActiveSilicon/ActiveSDK

# 4. Build
cmake -B build
cmake --build build

# 5. Test
./build/latency_benchmark                    # GPU kernel benchmark (no HW needed)
./build/active_capture --dry-run             # Software-only capture test

# 6. Full hardware test (with FireBird card)
sudo ./build/active_capture                  # Real capture pipeline
```

---

### Key Files Already Created & Ready

| File | Purpose | Location |
|---|---|---|
| `LINUX_DEPLOYMENT_PLAN.md` | Full 4-method deployment plan | `D:\MartriQ-FPGA\` |
| `setup_ubuntu.sh` | **Post-install automation script** (62 lines) | `D:\MartriQ-FPGA\` |
| `check_boot.ps1` | Pre-boot diagnostics | `Desktop\` |
| ActiveSDK/ | 18 source files, all build-ready | `D:\MartriQ-FPGA\ActiveSDK\` |

---

### Estimated Time

| Step | Duration |
|---|---|
| Shrink D: partition | 5 min |
| Create USB installer | 10 min |
| Ubuntu installation | 20 min |
| Run setup_ubuntu.sh | 15 min (downloads NVIDIA driver + CUDA) |
| Build ActiveSDK | 3 min |
| **Total** | **~53 min** |

---

### Question Before We Proceed

Do you have:
1. **A USB stick (8 GB+)** available for creating the installer?
2. The **Active Silicon FireBird hardware** (PCIe card + camera) connected to this machine?
3. The **Active Silicon ActiveSDK vendor package** (`PHX_ROOT` — the Phoenix API headers/libs from Active Silicon)?
4. Do you know your **BIOS key**? (F2, Del, F10 — ASUS is usually F2 or Del)

This will help me adjust the plan to match exactly what you have available.

## Dual Boot Deployment Plan — Ubuntu 22.04 for ActiveSDK Testing

### Prerequisites Confirmed
| Item | Status |
|---|---|
| USB stick | ✅ **61.9 GB FAT32 at E:** |
| Ubuntu ISO | ✅ `D:\ubuntu-22.04.5-desktop-amd64.iso` (4.76 GB) |
| D: drive | ✅ 1.38 TB — can shrink by 100 GB |
| ActiveSDK code | ✅ 18 source files in `D:\MartriQ-FPGA\ActiveSDK\` |
| Post-install script | ✅ `setup_ubuntu.sh` ready |

---

### Step 1: Shrink D: Partition (5 min)
Create 100 GB of unallocated space for Ubuntu.

```powershell
# Run in PowerShell as Administrator:
Resize-Partition -DriveLetter D -Size ((Get-Partition -DriveLetter D).Size - 100GB)
```

This leaves D: at ~1.3 TB and creates 100 GB unallocated space.

---

### Step 2: Create Bootable USB with Rufus (10 min)

1. Download Rufus from https://rufus.ie (portable version)
2. Plug in the USB stick (E: drive, 61.9 GB)
3. **Rufus settings:**
   - **Device:** Select the USB drive (E:)
   - **Boot selection:** `D:\ubuntu-22.04.5-desktop-amd64.iso`
   - **Partition scheme:** **GPT**
   - **Target system:** **UEFI (non-CSM)**
   - Click **START** → When prompted, choose **"Write in ISO mode"** (not DD mode)
4. Wait for Rufus to finish (3-5 min)

> **Why Rufus:** It extracts the ISO contents onto FAT32 properly. Even though FAT32 has a 4 GB file limit, Rufus handles this by splitting files as needed. Ventoy would also work, but Rufus is simpler for a single-OS installer.

---

### Step 3: Enter BIOS and Configure (5 min)

Restart your PC. Press **F2** or **Del** repeatedly during boot. Make these changes:

1. **Secure Boot → Disabled** (temporarily; re-enable after install)
2. **Boot order → USB drive first** (move above Windows Boot Manager)
3. **Above 4G Decoding → Enabled** (needed for GPU GPUDirect DMA)
4. **Resizable BAR → Enabled** (for NVIDIA GPU performance)
5. **IOMMU → Disabled** (if available; improves GPUDirect)
6. **Save & Exit (F10)**

---

### Step 4: Install Ubuntu 22.04 (20 min)

1. Boot from USB → GRUB menu → **"Try or Install Ubuntu"**
2. Click **Install Ubuntu**
3. **Keyboard layout:** Your choice
4. **Updates & apps:** Choose "Normal installation" + check "Install third-party software for graphics and Wi-Fi"
5. **Installation type:** Select **"Something else"** (manual partitioning)

**Manual partitioning** (using the 100 GB unallocated space):
```
Free space → + → Size: 85000 MB → Use as: ext4 → Mount: / → OK
Free space → + → Size: 15000 MB → Use as: swap area → OK
```
- **Device for bootloader installation:** Select the NVMe disk (`/dev/nvme0n1` or similar) — NOT the USB
- **Do NOT modify:** The EFI System Partition (300 MB) — Windows bootloader stays untouched

6. Select your timezone, create username/password
7. Click **Install**, wait for completion (~10 min)
8. Click **Restart now**, remove USB when prompted

---

### Step 5: First Boot — GRUB Menu

After restart, you'll see **GRUB** with options:
- **Ubuntu** (default, auto-boots after 10s)
- **Advanced options for Ubuntu**
- **Windows Boot Manager** (boots Windows 11)

**Select Ubuntu.** Login. Then mount the Windows D: drive:

```bash
sudo mkdir -p /mnt/windows_d
sudo mount -t ntfs-3g /dev/nvme0n1p4 /mnt/windows_d
cd /mnt/windows_d/MartriQ-FPGA/
```

---

### Step 6: Post-Install Setup (15 min)

Run the automation script I created at `D:\MartriQ-FPGA\setup_ubuntu.sh`. This installs:

| Package | Purpose |
|---|---|
| NVIDIA driver | GPU access for CUDA |
| CUDA 12.6 Toolkit | GPU compute for threshold kernels |
| nvidia-peermem | GPUDirect RDMA module |
| build-essential, cmake, git | Build tools |
| 16 GB swapfile | Memory pressure relief |
| linux-lowlatency | Low-latency kernel for RT |
| GRUB tuning | `isolcpus=2,3 nohz_full=2,3 rcu_nocbs=2,3` |
| RT sysctl | `sched_rt_runtime_us=-1`, `memlock unlimited` |

```bash
cp setup_ubuntu.sh ~/
chmod +x ~/setup_ubuntu.sh
~/setup_ubuntu.sh
```

When the script prompts about GRUB tuning (Step 9), it will suggest editing `/etc/default/grub`. After running the script:

```bash
sudo update-grub
sudo reboot
```

---

### Step 7: Boot Lowlatency Kernel & Build ActiveSDK

After reboot → GRUB → **Advanced options for Ubuntu** → Select the kernel containing **"lowlatency"**.

```bash
# Verify
uname -r                           # should show 'lowlatency'
cat /sys/devices/system/cpu/isolated  # should show 2,3
nvidia-smi                         # should detect GPU

# Mount D: and build
sudo mount /dev/nvme0n1p4 /mnt/windows_d
cd /mnt/windows_d/MartriQ-FPGA/ActiveSDK

# Stub-mode build (no FireBird hardware needed for initial test)
export PHX_ROOT=""                 # or unset, enables stub mode
cmake -B build
cmake --build build

# Run tests
./build/latency_benchmark          # GPU kernel timing benchmark
./build/active_capture --dry-run   # Software-only capture pipeline test
```

---

### Step 8: Re-enable Secure Boot (optional, after confirming everything works)

```bash
sudo systemctl reboot --firmware-setup
```
Enter BIOS → Re-enable Secure Boot → Save & Exit. Ubuntu's signed shim works with Secure Boot.

---

### Summary of Files Ready

| File | Location | Purpose |
|---|---|---|
| `setup_ubuntu.sh` | `D:\MartriQ-FPGA\` | **Post-install automation** (62 lines) |
| `LINUX_DEPLOYMENT_PLAN.md` | `D:\MartriQ-FPGA\` | Full documented plan |
| `ActiveSDK/` | `D:\MartriQ-FPGA\` | 18 source files, build-ready |
| `check_boot.ps1` | Desktop | Diagnostics script |
| USB | E: (61.9 GB) | Target for Rufus |

---

### Quick Answers to Likely Questions

**Q: Will this break my Windows install?**
No. The EFI partition is untouched. Ubuntu creates a new GRUB entry alongside Windows. If you ever want to remove Ubuntu, just delete its partitions from Windows Disk Management.

**Q: How do I choose Windows vs Ubuntu at boot?**
GRUB shows both options. Select "Windows Boot Manager" to boot Windows. Ubuntu is the default after 10 seconds.

**Q: Why only 85 GB root partition?**
ActiveSDK and CUDA toolkit are relatively small (~5 GB). You access large Vivado/FPGA project files from the Windows D: drive via `/mnt/windows_d`. If you need more space later, you can resize the Ubuntu partition.

---

**Does this plan look good to you?** If you approve and want to proceed, please toggle to **Act Mode** and I'll execute Step 1 (shrink D: and create the USB installer).
