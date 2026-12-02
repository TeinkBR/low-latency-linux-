# rxe_rdma_recv Makefile — Soft-RoCE RDMA WRITE receiver + CUDA H2D ingest
CUDA ?= /usr/local/cuda
CC    ?= gcc
CFLAGS = -O2 -Wall -Wextra -I$(CUDA)/include
LDFLAGS = -libverbs -lrdmacm -L$(CUDA)/lib64 -lcudart \
          -Wl,-rpath,$(CUDA)/lib64 -lm

BIN = rxe_rdma_recv
PC_BIN = pc_rx_gpu_bench

.PHONY: all clean install install-pc
all: $(BIN) $(PC_BIN)

$(BIN): rxe_rdma_recv.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

$(PC_BIN): pc_rx_gpu_bench.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

# NTFS workspace cannot hold an executable; copy to /tmp for exec.
install: $(BIN)
	cp $(BIN) /tmp/ && chmod +x /tmp/$(BIN)
	@echo "Installed to /tmp/$(BIN)"

install-pc: $(PC_BIN)
	cp $(PC_BIN) /tmp/ && chmod +x /tmp/$(PC_BIN)
	@echo "Installed to /tmp/$(PC_BIN)"

clean:
	rm -f $(BIN) $(PC_BIN)
