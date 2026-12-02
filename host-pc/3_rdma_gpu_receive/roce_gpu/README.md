# RoCE / GPU host bench scaffolding (Stage 3)

Host-side checks for **RDMA verbs → GPU** on a ConnectX-class (or equivalent) RoCE NIC.

**Architecture lock**

- FPGA does **not** run Soft-RoCE / ERNIC.
- Stage 2 FPGA IP = CMAC US+ + stream DMA ([`CMAC_STREAM_DMA_STAGE_GATE.md`](../../../docs/axku15/ethernet/CMAC_STREAM_DMA_STAGE_GATE.md)).
- Stage 3 verbs + GPUDirect/peermem run on the **host RNIC**.

## Scripts

| Script | Purpose |
|--------|---------|
| `check_ibv_devices.sh` | `ibv_devices` / RNIC inventory; exit 2 if missing |
| `check_peermem.sh` | `nvidia-peermem` availability / load state |
| `run_perftest_host.sh` | `ib_*_bw` wrapper; `--check` refuses invented BW |
| `check_stage_gates.sh` | Stage 2+3 dry-run summary |

## Typical dry-run

```bash
bash tools/bench/roce_gpu/check_stage_gates.sh
bash tools/bench/cmac/check_cmac_stage_gate.sh
```

## When an RNIC is installed

```bash
sudo apt-get install -y rdma-core ibverbs-utils perftest
sudo modprobe nvidia-peermem   # if module present; see ActiveSDK/docs/GPUDIRECT_COMPAT.md
bash tools/bench/roce_gpu/run_perftest_host.sh --check
# Then real numbers only from an actual run, e.g.:
# bash tools/bench/roce_gpu/run_perftest_host.sh --server --test ib_write_bw
# bash tools/bench/roce_gpu/run_perftest_host.sh --client <peer> --test ib_write_bw -- -F
```

Record measured output in [`RDMA_GPU_ETHERNET_VERIFY_REPORT.md`](../../../docs/axku15/ethernet/RDMA_GPU_ETHERNET_VERIFY_REPORT.md). **Do not invent perftest bandwidth.**
