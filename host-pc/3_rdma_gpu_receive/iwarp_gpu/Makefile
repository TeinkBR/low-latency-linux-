# iwarp_gpu_test Makefile
CUDA ?= /usr/local/cuda
CC    ?= gcc
CFLAGS = -O2 -Wall -Wextra -I$(CUDA)/include
LDFLAGS = -L$(CUDA)/lib64 -lrdmacm -libverbs -lcudart \
          -Wl,-rpath,$(CUDA)/lib64

BIN = iwarp_gpu_test

.PHONY: all clean
all: $(BIN)

$(BIN): iwarp_gpu_test.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

clean:
	rm -f $(BIN)
