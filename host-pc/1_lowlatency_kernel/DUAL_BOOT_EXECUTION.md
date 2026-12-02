# Dual Boot Execution Guide — Ubuntu 22.04 for ActiveSDK

## Current Status (2026-06-01 15:25)

| Step | Status | Action Needed |
|------|--------|---------------|
| **1. Shrink D: partition** | ✅ Done (1407→1307 GB, 100 GB freed) | Nothing |
| **2. Create bootable USB** | ⏳ Rufus downloaded to Desktop | **You do this** (GUI) |
| **3. BIOS configuration** | ⏳ Not started | **You do this** |
| **4. Install Ubuntu** | ⏳ Not started | **You do this** |
| **5. Post-install setup** | ⏳ `setup_ubuntu.sh` ready | Run script after install |
| **6. Build ActiveSDK** | ⏳ Code ready | Build after setup |

---

## Step 2: Create Bootable USB (You do this — 5 min)

Double-click **`C:\Users\PC\Desktop\rufus.exe`**

**Rufus settings:**
```
Device:      [Select your USB stick — E: drive, 61.9 GB]
Boot selection:  D:\ubuntu-22.04.5-desktop-amd64.iso
Partition scheme:  GPT
Target system:     UEFI (non-CSM)
```
**Click START** → When prompted, choose **"Write in ISO mode"** → Wait 3-5 min → **CLOSE**

---

## Step 3: BIOS Settings (You do this — 3 min)

1. **Restart PC**
2. Press **F2** or **Del** repeatedly during boot
3. Find and change:
   - `Secure Boot` → **Disabled**
   - `Boot Order` → **USB first**
   - `Above 4G Decoding` → **Enabled**
   - `Resizable BAR` → **Enabled**
   - `IOMMU` → **Disabled** (if you see it)
4. **Save & Exit (F10)**

---

## Step 4: Install Ubuntu 22.04 (You do this — 15 min)

1. **Boot from USB** → Press Enter at "Try or Install Ubuntu"
2. Click **Install Ubuntu**
3. Choose **"Normal installation"** + check **"Install third-party software"**
4. **Installation type:** Select **"Something else"**
5. **Partition the 100 GB free space:**

   ```
   Free space → + → 85000 MB → ext4 → mount: / → OK
   Free space → + → 15000 MB → swap area → OK
   ```

6. **Device for bootloader:** Select `/dev/nvme0n1` (the NVMe disk)
   ⚠️ **Do NOT touch** the existing Windows partitions (300 MB ESP, 300 GB C:, 1307 GB D:)
7. Set timezone, create user, click Install
8. **Restart** when done → Remove USB

---

## Step 5: Post-Install (After Ubuntu boots)

At the GRUB menu, select **Ubuntu**. Login.

Open Terminal and run:

```bash
# Mount Windows D: drive
sudo mkdir -p /mnt/windows_d
sudo mount -t ntfs-3g /dev/nvme0n1p4 /mnt/windows_d

# Run the automated setup
cd /mnt/windows_d/MartriQ-FPGA
chmod +x setup_ubuntu.sh
./setup_ubuntu.sh
```

After script completes:

```bash
sudo update-grub
sudo reboot
```

---

## Step 6: Build ActiveSDK

After reboot → GRUB → **Advanced options** → Select **lowlatency kernel**

```bash
# Verify
uname -r                              # should show 'lowlatency'
nvidia-smi                            # should show GPU
cat /sys/devices/system/cpu/isolated  # should show 2,3

# Mount D: and build
sudo mount /dev/nvme0n1p4 /mnt/windows_d
cd /mnt/windows_d/MartriQ-FPGA/ActiveSDK
cmake -B build
cmake --build build

# Test
./build/latency_benchmark             # GPU benchmark (no HW needed)
./build/active_capture --dry-run      # Pipeline test
```

---

## Troubleshooting: Boot to Windows instead of Ubuntu

- At GRUB, select **Windows Boot Manager**
- Or: Enter BIOS → Set **Windows Boot Manager** as first boot
- To boot Ubuntu: Press F12 at POST → Select **Ubuntu**

## Troubleshooting: Need to reinstall Ubuntu

1. Boot Windows → Disk Management → Delete the ext4 and swap partitions
2. Boot from USB → Reinstall using the freed space
