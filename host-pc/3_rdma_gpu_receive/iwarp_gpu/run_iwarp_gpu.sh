#!/bin/bash
# Run the iwarp_gpu_test across ns_a (client/writer) <-> ns_b (server/GPU).
# Results -> /tmp/iwgpu_server.log + /tmp/iwgpu_client.log
set +e
BIN=/media/teink/7B60CECA750C6248/MartriQ-FPGA/tools/bench/iwarp_gpu/iwarp_gpu_test
PORT=${1:-9400}
SIZE=${2:-1048576}
SL=/tmp/iwgpu_server.log
CL=/tmp/iwgpu_client.log
: > "$SL"; : > "$CL"
pkill -f iwarp_gpu_test 2>/dev/null; sleep 1

# Server in ns_b (GPU side, pinned MR)
sudo ip netns exec ns_b "$BIN" server -d siw_b -b 10.0.0.2 -p "$PORT" -s "$SIZE" > "$SL" 2>&1 &
SRV=$!
sleep 2
# Client in ns_a (RDMA writer)
sudo ip netns exec ns_a "$BIN" client -d siw_a -b 10.0.0.1 -a 10.0.0.2 -p "$PORT" -s "$SIZE" > "$CL" 2>&1
CLI_RC=$?
wait $SRV 2>/dev/null
echo "===== iwarp_gpu_test size=$SIZE client_rc=$CLI_RC ====="
echo "=== SERVER LOG ==="; cat "$SL"
echo "=== CLIENT LOG ==="; cat "$CL"
