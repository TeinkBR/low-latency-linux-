#ifndef ROCE_SIDEBAND_H
#define ROCE_SIDEBAND_H

#include <stdint.h>

/*
 * Sideband exchange record — MUST match tools/bench/roce_gpu/rxe_rdma_recv.c
 * struct sideband_info exactly (packed, host byte order on the wire for
 * scalar fields; gid raw big-endian).
 *
 * Total size: 4+4+4+4+8+16+2+1+3+4 = 50 bytes.
 */

struct sideband_info {
    uint32_t qpn;           /* receiver QPN */
    uint32_t psn;           /* receiver starting PSN (sender uses peer.psn for its BTH.PSN) */
    uint32_t rkey;          /* receiver MR rkey */
    uint32_t length;        /* receiver MR length (bytes) */
    uint64_t remote_addr;   /* receiver MR base vaddr */
    uint8_t  gid[16];       /* receiver GID (raw) */
    uint16_t lid;           /* 0 for RoCE/Ethernet */
    uint8_t  gid_index;     /* receiver gid_index used */
    uint8_t  _pad[3];
    uint32_t magic;         /* 0x524F4345 ("ROCE") */
} __attribute__((packed));

#define SIDEBAND_MAGIC 0x524F4345u

#endif /* ROCE_SIDEBAND_H */
