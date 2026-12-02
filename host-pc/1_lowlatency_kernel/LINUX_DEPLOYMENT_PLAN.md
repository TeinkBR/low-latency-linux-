# Linux Server Deployment Plan — MartriQ-FPGA Workstation

**Hardware:** 2 TB NVMe, 32 GB RAM, Windows 11, UEFI/GPT, Secure Boot capable  
**Goal:** Full Linux environment for FPGA/Vivado toolchain development + server workloads  
**ISO available:** `D:\ubuntu-22.04.5-desktop-amd64.iso` (4.76 GB)

---

## Table of Contents
1. [Method Comparison](#1-method-comparison)
2. [Recommended Approach: WSL2 + Docker + Fallback Dual Boot](#2-recommended-approach-wsl2--docker--fallback-dual-boot)
3. [Method A: WSL2 with systemd (Start here)](#3-method-a-wsl2-with-systemd-start-here)
4. [Method B: Docker Desktop (Already installed)](#4-method-b-docker-desktop-already-installed)
5. [Method C: Proper Dual Boot (USB-free via GRUB)](#5-method-c-proper-dual-boot-usb-free-via-grub)
6. [Method D: VirtualBox / VMware](#6-method-d-virtualbox--vmware)
7. [Troubleshooting Secure Boot](#7-troubleshooting-secure-boot)
8. [Roadmap & Decision Tree](#8-roadmap--decision-tree)

---

## 1. Method Comparison

| Method | Performance | GPU Access | Vivado Compat | Complexity | Disk Space |
|--------|-------------|-----------|---------------|------------|------------|
| **WSL2 + systemd** | ⭐⭐⭐ | ⭐ (GPU via CUDA/WSLg) | ✅ | ⭐ Very Easy | ~5 GB |
| **Docker Desktop** | ⭐⭐⭐⭐ | ⭐⭐ (nvidia-docker) | ⚠️ Limited | ⭐⭐ Easy | ~1 GB per image |
| **Dual Boot (GRUB)** | ⭐⭐⭐⭐⭐ | ⭐⭐⭐⭐⭐ (Full HW) | ✅✅ Best | ⭐⭐⭐⭐ Hard | 50-100 GB |
| **VirtualBox/VMware** | ⭐⭐ | ⭐ (No GPU pass-through) | ⚠️ Limited | ⭐⭐ Easy | 30-50 GB |

**Key insight:** For FPGA development with Vivado (which needs direct access to USB/JTAG hardware and large synthesis workloads), **Dual Boot** is ultimately the best. But **WSL2 + Docker** can handle 80% of dev tasks immediately with zero boot risk.

---

## 2. Recommended Approach: WSL2 + Docker + Fallback Dual Boot

### Phase 1 (Today): Enable systemd in WSL2
- You already have WSL2 Ubuntu running
- Turn on systemd support (one config change)
- This gives you a near-full Linux server for CLI/Vivado batch workflows

### Phase 2 (Optional): Docker for containerized toolchains
- Already have Docker Desktop
- Can run Ubuntu containers with Vivado pre-installed

### Phase 3 (If needed): Proper dual boot
- Only if WSL2/Docker can't meet your JTAG/Vivado needs
- Uses GRUB from WSL (no USB drive, no external downloads needed)
- Works WITH Secure Boot using signed GRUB

---

## 3. Method A: WSL2 with systemd (Start here)

**Status:** WSL2 Ubuntu already installed ✅  

### Step 1: Enable systemd
```bash
# On Windows, edit %USERPROFILE%\.wslconfig
# Or just run in PowerShell as admin:
notepad "$env:USERPROFILE\.wslconfig"
```
Add:
```ini
[wsl2]
kernelCommandLine = systemd.unified_cgroup_hierarchy=1
```

Then restart WSL:
```powershell
wsl --shutdown
wsl -d Ubuntu
```

### Step 2: Verify systemd is running
```bash
systemctl list-units --type=service --state=running
```

### Step 3: Install server tools
```bash
# Install Docker inside WSL (lightweight, no Docker Desktop needed)
sudo apt install docker.io docker-compose-v2

# Install common server tools
sudo apt install nginx postgresql redis-server python3-pip nodejs npm build-essential

# For Vivado CLI work
sudo apt install libtinfo5 libncurses5 libncursesw5 libc6-i386 libstdc++6:i386
```

### Step 4: Access Windows files from WSL
```bash
# D: drive is at:
ls /mnt/d/
# Your ISO is at:
ls -lh /mnt/d/ubuntu-22.04.5-desktop-amd64.iso
```

### Pros/Cons of WSL2
✅ **Pros:**
- Zero boot risk (no partition changes)
- Full Linux kernel (unlike WSL1)
- systemd support since WSL 0.67.6+
- Can run Docker natively inside WSL
- WSLg gives you GUI apps
- File sharing with Windows (via /mnt/)

❌ **Cons:**
- No direct USB device access (Vivado hardware manager may not work)
- Slight I/O overhead on /mnt/ mounts
- No real systemd boot sequence (services start on WSL launch)

---

## 4. Method B: Docker Desktop (Already installed)

**Status:** Docker Desktop already installed ✅  

### For FPGA toolchains in containers:
```dockerfile
FROM ubuntu:22.04
RUN apt update && apt install -y libtinfo5 libncurses5 libc6-i386 libstdc++6:i386 xvfb
# Mount Vivado installation as volume
VOLUME /tools/Xilinx
CMD ["/bin/bash"]
```

### Run with GPU access (if NVIDIA GPU present):
```powershell
docker run --gpus all -it --rm -v D:\tools:/tools ubuntu:22.04 bash
```

### Pros/Cons
✅ Lightweight, reproducible environments  
✅ Easy to share/collaborate  
❌ JTAG/USB passthrough is complex  
❌ Container overhead for large Vivado builds  

---

## 5. Method C: Proper Dual Boot (USB-free via GRUB)

**Use this only if WSL2/Docker cannot meet your needs.**  
The previous approach (extracting ISO to U:\ partition) cannot work because GRUB needs to loopback-mount the actual ISO file, not extracted files.

### Requirements
- 50+ GB free space on D:\
- ISO file at `D:\ubuntu-22.04.5-desktop-amd64.iso` (exists ✅)
- GRUB installed in WSL (done ✅)

### Step 1: Create a small GRUB partition
```powershell
# As Administrator in PowerShell:
# 1. Shrink D: by 200 MB
Resize-Partition -DriveLetter D -Size ((Get-Partition -DriveLetter D).Size - 200MB)

# 2. Create a small FAT32 partition for GRUB
New-Partition -DiskNumber 0 -Size 200MB -DriveLetter G
Format-Volume -DriveLetter G -FileSystem FAT32 -NewFileSystemLabel "GRUB"
```

### Step 2: Install GRUB to the partition from WSL
```bash
# In WSL Ubuntu:
sudo mkdir -p /mnt/g
sudo mount -t vfat /dev/sdX5 /mnt/g  # adjust device
sudo grub-install --target=x86_64-efi --efi-directory=/mnt/g --boot-directory=/mnt/g/boot --removable
```

### Step 3: Create a custom grub.cfg that loopback-mounts the ISO
```bash
# /mnt/g/boot/grub/grub.cfg
cat > /mnt/g/boot/grub/grub.cfg << 'EOF'
set timeout=10

menuentry "Install Ubuntu 22.04 from ISO" {
    set isofile="/ubuntu-22.04.5-desktop-amd64.iso"
    loopback loop (hd0,gpt4)$isofile
    linux (loop)/casper/vmlinuz boot=casper iso-scan/filename=$isofile quiet splash
    initrd (loop)/casper/initrd
}

menuentry "Boot Windows 11" {
    chainloader (hd0,gpt1)/EFI/Microsoft/Boot/bootmgfw.efi
}
EOF
```

### Step 4: Add UEFI boot entry
```powershell
bcdedit /create /d "Ubuntu Installer" /application osloader
# Copy the GUID from output, then:
bcdedit /set {guid} device partition=G:
bcdedit /set {guid} path \EFI\BOOT\BOOTx64.EFI
bcdedit /displayorder {guid} /addlast
```

### Step 5: Reboot and install
1. Reboot → Windows Boot Manager → "Ubuntu Installer"
2. GRUB menu → "Install Ubuntu 22.04 from ISO"
3. During installation: choose "Install alongside Windows" or "Something else"
4. For "Something else": create ext4 root partition + swap from D:\ free space

### Secure Boot Note
GRUB installed via `--removable` flag uses Microsoft's certificate chain, so it will load even with Secure Boot enabled. If Secure Boot still blocks it, you'll need to temporarily disable it in BIOS (see Section 7).

---

## 6. Method D: VirtualBox / VMware

### If you need a full VM with better device support than WSL2:
1. Download VirtualBox: https://www.virtualbox.org/
2. Create new VM: Linux → Ubuntu 22.04 → 8 GB RAM → 64 GB VDI
3. Attach the ISO: `D:\ubuntu-22.04.5-desktop-amd64.iso`
4. Install normally inside the VM

### USB passthrough for Vivado:
```powershell
# Install VirtualBox Extension Pack (free for personal use)
# Then: VM → Settings → USB → Add USB filter for Xilinx JTAG cable
```

### Pros/Cons
✅ Full Linux experience in a window  
✅ USB passthrough possible (Vivado JTAG)  
✅ Snapshots for backup  
❌ Performance overhead for synthesis  
❌ No native GPU acceleration without expensive licensing  

---

## 7. Troubleshooting Secure Boot

### How to find Secure Boot settings in your BIOS:
1. **Restart your PC**
2. **During boot, repeatedly press the key to enter BIOS:**
   - Most common: **F2** or **Del** (Delete)
   - Others: **F10**, **F1**, **Esc**, or **F12**
   - HP: **F10**
   - Dell: **F2**
   - Lenovo: **F1** or **Enter** then **F1**
   - ASUS: **F2** or **Del**
   - Acer: **F2**

3. **Secure Boot location depends on BIOS vendor:**
   - **ASUS:** Boot → Secure Boot → OS Type → "Other OS"
   - **Gigabyte:** BIOS → Secure Boot → Disabled
   - **MSI:** Settings → Security → Secure Boot → Disabled
   - **Dell:** Secure Boot → Secure Boot Enable → Disabled
   - **HP:** Security → Secure Boot Configuration → Disabled

### If you don't see Secure Boot at all:
- You may need to set an **Administrator Password** first (BIOS → Security → Set Supervisor Password)
- Some BIOSes hide Secure Boot settings until a password is set
- Switch to **Advanced Mode** if your BIOS has an EZ Mode/Advanced Mode toggle (usually F7)

### Temporary Secure Boot disable:
1. Enter BIOS
2. Disable Secure Boot
3. Set Boot Mode to **UEFI** (not Legacy/CSM)
4. Save & Exit (usually F10)
5. Boot from GRUB/USB
6. **Re-enable Secure Boot after Ubuntu is installed** — Ubuntu's signed shim works with it

---

## 8. Roadmap & Decision Tree

```
START HERE
    │
    ├── Phase 1: WSL2 + systemd (30 min)
    │   └── Can this handle your needs?
    │       ├── YES → Done! You have a Linux server.
    │       └── NO → Continue
    │
    ├── Phase 2: Docker Desktop (15 min)
    │   └── Can you containerize your workflow?
    │       ├── YES → Run Linux tools in containers.
    │       └── NO → Continue
    │
    ├── Phase 3a: Dual Boot (1-2 hours)
    │   └── Use GRUB method (Section 5)
    │
    └── Phase 3b: Virtual Machine (1 hour, parallel)
        └── VirtualBox + Ubuntu ISO (Section 6)
```

**TL;DR:** Enable systemd in your existing WSL2 first. That gives you a proper Linux server environment in 5 minutes with no partition changes. Only attempt dual boot if you absolutely need direct hardware access for Vivado JTAG.

---

*Generated: 2026-06-01 | System: Windows 11 on ASUS/unknown UEFI | 32 GB RAM | 2 TB NVMe*
