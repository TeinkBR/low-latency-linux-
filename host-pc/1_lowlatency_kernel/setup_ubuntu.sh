#!/usr/bin/env bash
# setup_ubuntu.sh — MartriQ-FPGA Ubuntu 22.04 post-install automation
# Run this on bare-metal Ubuntu after dual-boot installation.
# Source: LINUX_DEPLOYMENT_PLAN.md
# Date: 2026-06-01
set -euo pipefail

echo "=== Step 1: System update ==="
sudo apt update && sudo apt upgrade -y

echo "=== Step 2: NVIDIA driver ==="
sudo ubuntu-drivers autoinstall

echo "=== Step 3: Build tools ==="
sudo apt install build-essential cmake git -y

echo "=== Step 4: CUDA 12.6 ==="
wget -q https://developer.download.nvidia.com/compute/cuda/repos/ubuntu2204/x86_64/cuda-keyring_1.1-1_all.deb
sudo dpkg -i cuda-keyring_1.1-1_all.deb
sudo apt update
sudo apt install cuda-toolkit-12-6 -y

echo "=== Step 5: nvidia-peermem (GPUDirect RDMA) ==="
sudo apt install nvidia-peermem -y

echo "=== Step 6: 16 GB swapfile ==="
sudo fallocate -l 16G /swapfile
sudo chmod 600 /swapfile
sudo mkswap /swapfile
sudo swapon /swapfile
echo '/swapfile none swap sw 0 0' | sudo tee -a /etc/fstab

echo "=== Step 7: Mount Windows D: drive ==="
echo "Finding NTFS partition UUID..."
sudo blkid | grep -i ntfs || echo "WARNING: No NTFS partition found. Mount manually later."
echo "Add this line to /etc/fstab if NTFS drive detected:"
echo "# UUID=<D_UUID> /mnt/windows_d ntfs-3g defaults,uid=1000,gid=1000,umask=022 0 0"

echo "=== Step 8: Lowlatency kernel ==="
sudo apt install linux-lowlatency -y

echo "=== Step 9: GRUB tuning for real-time ==="
echo "Edit /etc/default/grub — change GRUB_CMDLINE_LINUX_DEFAULT to:"
echo 'GRUB_CMDLINE_LINUX_DEFAULT="quiet splash isolcpus=2,3 nohz_full=2,3 rcu_nocbs=2,3 processor.max_cstate=1 amd_idle.max_cstate=0"'
echo "Then run: sudo update-grub"

echo "=== Step 10: Real-time scheduling limits ==="
echo "kernel.sched_rt_runtime_us=-1" | sudo tee /etc/sysctl.d/99-realtime.conf
echo '*               hard    memlock         unlimited' | sudo tee -a /etc/security/limits.conf
echo '*               soft    memlock         unlimited' | sudo tee -a /etc/security/limits.conf

echo ""
echo "=========================================="
echo "ALL STEPS COMPLETED."
echo "Next: sudo update-grub && sudo reboot"
echo "After reboot, select lowlatency kernel in GRUB Advanced."
echo "Then verify:"
echo "  uname -r   # should contain 'lowlatency'"
echo "  cat /sys/devices/system/cpu/isolated"
echo "  nvidia-smi"
echo "  sudo ./build/latency_benchmark  (from MartriQ-FPGA)"
echo "=========================================="
