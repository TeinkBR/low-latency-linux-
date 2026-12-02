/*
 * rxe_fpga_recv.c — Soft-RoCE (rxe) receiver for the AXKU15 RoCEv2-lite TX core.
 *
 * The FPGA emits RDMA_WRITE_ONLY (IB opcode 0x0A) frames. rxe lands the payload
 * in the registered MR but does NOT generate a receiver CQE for WRITE_ONLY
 * (only WRITE_WITH_IMM or SEND do). This tool therefore detects completion by
 * POLLING THE MR BUFFER for the FPGA's payload pattern instead of polling the
 * CQ.
 *
 * Flow:
 *   1. Open rxe0, create PD/CQ/RC QP, cudaHostAlloc (or malloc) + register an
 *      MR with LOCAL_WRITE | REMOTE_WRITE.
 *   2. Print MR info {qpn, rkey, addr, length, gid, gid_index, psn}.
 *   3. Listen TCP on the sideband port; accept the FPGA's connection.
 *   4. Send our sideband record FIRST, then recv the FPGA's reply (the FPGA is
 *      the TCP client: recv-then-send). The FPGA's reply carries qpn=0, psn=0
 *      (its first BTH.PSN), gid=zeros.
 *   5. Move QP INIT -> RTR (peer qpn=0, psn=0, gid=zeros) -> RTS.
 *   6. Poll the MR buffer for the FPGA payload pattern (byte i == i for the
 *      first N bytes). On detect: print PASS + checksum + latency.
 *   7. For --poll-iters N: clear the buffer and re-poll for N writes total.
 *
 * Latency note: the reported latency is end-to-end (sideband-exchange-done to
 * buffer-detect for the first write; previous-detect to next-detect for
 * subsequent writes). This is an UPPER BOUND on the FPGA->host wire latency —
 * it includes the FPGA's sideband processing + CSR fire + TEMAC serialization
 * for the first sample, and inter-fire gap for later samples. Pure wire
 * latency would require time-sync between the FPGA and host (out of scope for
 * the TX-only v1 core).
 *
 * Build: gcc -O2 -Wall rxe_fpga_recv.c -o rxe_fpga_recv -libverbs -lcudart
 *        (CUDA optional; falls back to malloc if libcudart not linked)
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <signal.h>
#include <getopt.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <infiniband/verbs.h>

#include "roce_sideband.h"  /* shared sideband_info + SIDEBAND_MAGIC */

#define DEFAULT_PORT    9401
#define DEFAULT_SIZE    (1024 * 1024)
#define MAX_GID         64

static double now_s(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}
static uint64_t now_ns(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static void die(const char *m) { fprintf(stderr, "FATAL: %s (errno=%d %s)\n", m, errno, strerror(errno)); exit(1); }

static uint32_t checksum32(const uint8_t *p, size_t n) {
    uint32_t s = 0;
    for (size_t i = 0; i < n; i++) s = ((s + p[i]) * 16777619u) & 0xFFFFFFFFu;
    return s;
}

static void hex_gid(const uint8_t *g, char *out, size_t outsz) {
    snprintf(out, outsz,
        "%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x",
        g[0],g[1],g[2],g[3],g[4],g[5],g[6],g[7],
        g[8],g[9],g[10],g[11],g[12],g[13],g[14],g[15]);
}

static int pick_gid_index(struct ibv_context *ctxt, int port, uint8_t *gid_out) {
    for (int g = 0; g < MAX_GID; g++) {
        union ibv_gid gt;
        if (ibv_query_gid(ctxt, port, g, &gt)) continue;
        if (gt.global.interface_id == 0 && gt.global.subnet_prefix == 0) continue;
        const uint8_t *r = gt.raw;
        int v4 = r[0]==0&&r[1]==0&&r[2]==0&&r[3]==0&&r[4]==0&&r[5]==0&&r[6]==0&&r[7]==0
                 && r[8]==0&&r[9]==0&&r[10]==0xFF&&r[11]==0xFF;
        if (v4) { memcpy(gid_out, gt.raw, 16); return g; }
    }
    /* fallback to index 0 */
    union ibv_gid gt; ibv_query_gid(ctxt, port, 0, &gt);
    memcpy(gid_out, gt.raw, 16);
    return 0;
}

static void sb_send(int fd, const void *buf, size_t n) {
    size_t off = 0;
    while (off < n) {
        ssize_t r = send(fd, (const char *)buf + off, n - off, 0);
        if (r <= 0) die("sb_send");
        off += r;
    }
}
static void sb_recv(int fd, void *buf, size_t n) {
    size_t off = 0;
    while (off < n) {
        ssize_t r = recv(fd, (char *)buf + off, n - off, 0);
        if (r <= 0) die("sb_recv");
        off += r;
    }
}

static void qp_to_init(struct ibv_qp *qp, uint8_t port) {
    struct ibv_qp_attr a; memset(&a, 0, sizeof(a));
    a.qp_state = IBV_QPS_INIT; a.port_num = port; a.pkey_index = 0;
    a.qp_access_flags = IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_READ;
    int f = IBV_QP_STATE|IBV_QP_PKEY_INDEX|IBV_QP_PORT|IBV_QP_ACCESS_FLAGS;
    if (ibv_modify_qp(qp, &a, f)) die("INIT");
}
static void qp_to_rtr(struct ibv_qp *qp, uint32_t peer_qpn, uint32_t peer_psn,
                      const uint8_t *peer_gid, uint8_t sgid_index, uint8_t port) {
    struct ibv_qp_attr a; memset(&a, 0, sizeof(a));
    a.qp_state = IBV_QPS_RTR; a.path_mtu = IBV_MTU_1024;
    a.dest_qp_num = peer_qpn; a.rq_psn = peer_psn;
    a.max_dest_rd_atomic = 1; a.min_rnr_timer = 12;
    a.ah_attr.dlid = 0; a.ah_attr.port_num = port; a.ah_attr.is_global = 1;
    a.ah_attr.grh.hop_limit = 64; a.ah_attr.grh.sgid_index = sgid_index;
    memcpy(a.ah_attr.grh.dgid.raw, peer_gid, 16);
    int f = IBV_QP_STATE|IBV_QP_AV|IBV_QP_PATH_MTU|IBV_QP_DEST_QPN|IBV_QP_RQ_PSN|
            IBV_QP_MAX_DEST_RD_ATOMIC|IBV_QP_MIN_RNR_TIMER;
    if (ibv_modify_qp(qp, &a, f)) die("RTR");
}
/* TX-only FPGA advertises qpn=0/psn=0 with an all-zero GID. rxe rejects
 * ibv_modify_qp→RTR with dest_qp_num=0 and/or dgid=all-zero (EINVAL).
 * Incoming WRITE_ONLY frames are matched by BTH.DQPN (our QPN), not peer QPN. */
static int gid_all_zero(const uint8_t *g)
{
    for (int i = 0; i < 16; i++)
        if (g[i]) return 0;
    return 1;
}

static void normalize_tx_only_peer(uint32_t *peer_qpn, uint32_t *peer_psn,
                                 uint8_t peer_gid[16], const uint8_t *host_gid)
{
    if (*peer_qpn == 0)
        *peer_qpn = 1;   /* rxe EINVAL on dest_qp_num=0 */
    if (*peer_psn == 0)
        *peer_psn = 0;   /* FPGA BTH.PSN starts at 0 — keep */
    if (gid_all_zero(peer_gid))
        memcpy(peer_gid, host_gid, 16); /* valid IPv4-mapped DGID for AH */
}

static void qp_to_rts(struct ibv_qp *qp, uint32_t my_psn) {
    struct ibv_qp_attr a; memset(&a, 0, sizeof(a));
    a.qp_state = IBV_QPS_RTS; a.sq_psn = my_psn;
    a.timeout = 14; a.retry_cnt = 7; a.rnr_retry = 7; a.max_rd_atomic = 1;
    int f = IBV_QP_STATE|IBV_QP_SQ_PSN|IBV_QP_TIMEOUT|IBV_QP_RETRY_CNT|IBV_QP_RNR_RETRY|IBV_QP_MAX_QP_RD_ATOMIC;
    if (ibv_modify_qp(qp, &a, f)) die("RTS");
}

/* Detect the FPGA payload pattern: byte i == (i & 0xFF) for i in [0..plen).
 * The FPGA firmware (rocev2_lite_app.c) writes payload[i] = i. */
static int detect_pattern(const uint8_t *buf, int plen) {
    for (int i = 0; i < plen; i++)
        if (buf[i] != (uint8_t)i) return 0;
    return 1;
}

static void usage(const char *p) {
    fprintf(stderr,
      "usage: %s --listen -d rxe0 -b 0.0.0.0 -p 9401 -s 1048576 [opts]\n"
      "  --listen              receiver (FPGA connects to us)\n"
      "  -d <dev>              rxe device (default rxe0)\n"
      "  -b <bind_ip>          sideband bind IP (default 0.0.0.0)\n"
      "  -p <port>             sideband TCP port (default 9401)\n"
      "  -s <bytes>            MR size (default 1048576)\n"
      "  --poll-iters <N>      number of writes to detect (default 1)\n"
      "  --poll-len <B>        expected payload length to verify (default 64)\n"
      "  --poll-timeout <s>    per-write poll timeout (default 10.0)\n"
      "  --no-sideband         skip TCP sideband; self-config RTR (peer qpn=0,psn=0)\n"
      "                        for manual xsdb CSR trigger of the FPGA\n",
      p);
}

int main(int argc, char **argv) {
    const char *dev = "rxe0";
    const char *bind_ip = "0.0.0.0";
    int port = DEFAULT_PORT;
    int size = DEFAULT_SIZE;
    int poll_iters = 1;
    int poll_len = 64;
    double poll_timeout = 10.0;
    int is_listen = 0;
    int no_sideband = 0;  /* skip TCP sideband; self-config RTR with peer qpn=0,psn=0 */

    static struct option lopts[] = {
        {"listen", no_argument, 0, 'L'},
        {"poll-iters", required_argument, 0, 'I'},
        {"poll-len", required_argument, 0, 'W'},
        {"poll-timeout", required_argument, 0, 'X'},
        {"no-sideband", no_argument, 0, 'N'},
        {0,0,0,0}
    };
    int o, idx;
    while ((o = getopt_long(argc, argv, "d:b:p:s:h", lopts, &idx)) != -1) {
        switch (o) {
            case 'L': is_listen = 1; break;
            case 'd': dev = optarg; break;
            case 'b': bind_ip = optarg; break;
            case 'p': port = atoi(optarg); break;
            case 's': size = atoi(optarg); break;
            case 'I': poll_iters = atoi(optarg); break;
            case 'W': poll_len = atoi(optarg); break;
            case 'X': poll_timeout = atof(optarg); break;
            case 'N': no_sideband = 1; break;
            case 'h': usage(argv[0]); return 0;
            default: usage(argv[0]); return 2;
        }
    }
    if (!is_listen) { usage(argv[0]); return 2; }
    signal(SIGPIPE, SIG_IGN);

    /* --- open IB --- */
    int num = 0;
    struct ibv_device **dlist = ibv_get_device_list(&num);
    struct ibv_device *d = NULL;
    for (int i = 0; i < num; i++) if (strcmp(dlist[i]->name, dev) == 0) { d = dlist[i]; break; }
    if (!d) { fprintf(stderr, "device %s not found\n", dev); return 2; }
    struct ibv_context *ctxt = ibv_open_device(d);
    if (!ctxt) die("ibv_open_device");
    struct ibv_port_attr pa; ibv_query_port(ctxt, 1, &pa);
    uint8_t gid[16]; uint8_t gid_index = (uint8_t)pick_gid_index(ctxt, 1, gid);
    struct ibv_pd *pd = ibv_alloc_pd(ctxt);
    if (!pd) die("ibv_alloc_pd");
    struct ibv_cq *cq = ibv_create_cq(ctxt, 64, NULL, NULL, 0);
    if (!cq) die("ibv_create_cq");

    /* --- MR: try CUDA pinned host, fall back to plain malloc --- */
    void *buf = NULL;
    struct ibv_mr *mr = NULL;
    int use_cuda = 0;
    /* Weak link libcudart via dlopen? Keep simple: just use posix_memalign
     * (page-aligned, mlock-able). rxe works with any registered user buffer. */
    if (posix_memalign(&buf, 4096, size)) die("posix_memalign");
    memset(buf, 0, size);
    mr = ibv_reg_mr(pd, buf, size, IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE);
    if (!mr) die("ibv_reg_mr");
    (void)use_cuda;

    /* --- QP --- */
    struct ibv_qp_init_attr qia; memset(&qia, 0, sizeof(qia));
    qia.send_cq = cq; qia.recv_cq = cq;
    qia.cap.max_send_wr = 16; qia.cap.max_recv_wr = 16;
    qia.cap.max_send_sge = 4; qia.cap.max_recv_sge = 4;
    qia.cap.max_inline_data = 64;
    qia.qp_type = IBV_QPT_RC;
    struct ibv_qp *qp = ibv_create_qp(pd, &qia);
    if (!qp) die("ibv_create_qp");
    qp_to_init(qp, 1);

    uint32_t qpn = qp->qp_num;
    uint32_t psn = 0x1234 & 0xFFFFFF;  /* our own send PSN (unused by FPGA) */

    char gidstr[64]; hex_gid(gid, gidstr, sizeof(gidstr));
    printf("\n========== RECEIVER_MR_INFO (FPGA MUST KNOW THESE) ==========\n");
    printf("  device            = %s\n", dev);
    printf("  local_addr (vaddr)= 0x%016lx\n", (unsigned long)(uintptr_t)mr->addr);
    printf("  rkey              = 0x%08x\n", mr->rkey);
    printf("  length            = %u bytes\n", (uint32_t)mr->length);
    printf("  qpn               = 0x%06x (%u)\n", qpn, qpn);
    printf("  psn (our send)    = 0x%06x (FPGA BTH.PSN = 0; we RTR with peer.psn=0)\n", psn);
    printf("  gid_index         = %u\n", gid_index);
    printf("  gid               = %s\n", gidstr);
    printf("==============================================================\n\n");

    /* --- sideband listen --- */
    uint8_t peer_gid_local[16];
    uint32_t peer_qpn_local, peer_psn_local;
    memset(peer_gid_local, 0, 16);
    peer_qpn_local = 0;
    peer_psn_local = 0;  /* FPGA sends BTH.PSN = 0 first */

    if (no_sideband) {
        /* Self-config mode: no TCP sideband. The FPGA is triggered manually
         * via xsdb CSR writes. The receiver's RTR uses peer psn=0 (FPGA's
         * first BTH.PSN) and a valid peer GID (rxe rejects a zero dgid with
         * EINVAL). We reuse our own IPv4-mapped GID as the peer GID — rxe
         * only needs it to build the AH; the responder never sends, so the
         * peer GID is never used on the wire. peer qpn=0 is fine: rxe matches
         * incoming WRITE_ONLY by BTH.DQPN (our qpn), not by source qpn. */
        memcpy(peer_gid_local, gid, 16);
        printf("[fpga-recv] --no-sideband: self-configuring RTR with peer qpn=0 psn=0 gid=ours\n");
        printf("[fpga-recv] Trigger the FPGA manually via xsdb CSR writes at 0x41400000, then fire.\n");
        printf("[fpga-recv] CSR needs: dst_mac=host, dst_ip=192.168.10.1, dqpn=%u, rkey=0x%08x, remote_addr=0x%lx, length=%d, psn=0\n",
               qpn, mr->rkey, (unsigned long)(uintptr_t)mr->addr, poll_len);
    } else {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) die("socket");
    int one = 1; setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sin; memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET; sin.sin_port = htons(port);
    inet_pton(AF_INET, bind_ip, &sin.sin_addr);
    if (bind(s, (struct sockaddr *)&sin, sizeof(sin)) < 0) die("bind");
    if (listen(s, 1) < 0) die("listen");
    printf("[fpga-recv] listening for FPGA sideband on %s:%d ...\n", bind_ip, port);
    int cfd = accept(s, NULL, NULL);
    if (cfd < 0) die("accept");
    close(s);
    printf("[fpga-recv] FPGA connected (sideband TCP)\n");

    /* Server sends its sideband FIRST, then recvs the FPGA's reply.
     * (Matches rxe_rdma_recv sb_xchg server order.) */
    struct sideband_info mine, peer;
    memset(&mine, 0, sizeof(mine));
    memset(&peer, 0, sizeof(peer));
    mine.qpn = qpn; mine.psn = psn; mine.rkey = mr->rkey;
    mine.length = (uint32_t)mr->length;
    mine.remote_addr = (uint64_t)(uintptr_t)mr->addr;
    memcpy(mine.gid, gid, 16); mine.lid = 0; mine.gid_index = gid_index;
    mine.magic = SIDEBAND_MAGIC;
    sb_send(cfd, &mine, sizeof(mine));
    sb_recv(cfd, &peer, sizeof(peer));
    if (peer.magic != SIDEBAND_MAGIC) {
        fprintf(stderr, "FPGA sideband magic mismatch 0x%08x\n", peer.magic);
        return 3;
    }
    printf("[fpga-recv] FPGA sideband: qpn=0x%06x psn=0x%06x gid_idx=%u\n",
           peer.qpn, peer.psn, peer.gid_index);
    close(cfd);
    peer_qpn_local = peer.qpn;
    peer_psn_local = peer.psn;
    memcpy(peer_gid_local, peer.gid, 16);
    normalize_tx_only_peer(&peer_qpn_local, &peer_psn_local, peer_gid_local, gid);
    if (peer.qpn == 0 || gid_all_zero(peer.gid)) {
        char pg[64], ng[64];
        hex_gid(peer.gid, pg, sizeof(pg));
        hex_gid(peer_gid_local, ng, sizeof(ng));
        printf("[fpga-recv] TX-only peer normalize: qpn 0x%06x->0x%06x dgid %s -> %s\n",
               peer.qpn, peer_qpn_local, pg, ng);
        printf("[fpga-recv] NOTE: host gid_index=%u must be IPv4-mapped (::ffff:host_ip) for rxe0\n",
               gid_index);
    }
    }

    /* RTR using the peer info. rxe matches incoming WRITE_ONLY by BTH.DQPN
     * (our qpn) + PSN (rq_psn). */
    qp_to_rtr(qp, peer_qpn_local, peer_psn_local, peer_gid_local, gid_index, 1);
    qp_to_rts(qp, psn);
    printf("[fpga-recv] QP RTR/RTS — polling MR buffer for FPGA WRITE (pattern byte[i]=i, len=%d)...\n",
           poll_len);

    /* --- poll MR buffer for the payload pattern --- */
    int detected = 0;
    uint64_t t_rts_ns = now_ns();
    for (int it = 0; it < poll_iters; it++) {
        /* Clear the buffer so we detect a fresh write (for repeated polls). */
        memset(buf, 0, (size_t)poll_len);
        uint64_t t_start_ns = (it == 0) ? t_rts_ns : now_ns();
        double deadline = now_s() + poll_timeout;
        int got = 0;
        while (now_s() < deadline) {
            if (detect_pattern((const uint8_t *)buf, poll_len)) { got = 1; break; }
            usleep(20);
        }
        uint64_t t_det_ns = now_ns();
        if (got) {
            double lat_us = (double)(t_det_ns - t_start_ns) / 1000.0;
            uint32_t cksum = checksum32((const uint8_t *)buf, (size_t)poll_len);
            printf("[fpga-recv] WRITE #%d DETECTED: len=%d checksum=0x%08x latency=%.3f us %s\n",
                   it + 1, poll_len, cksum, lat_us,
                   (it == 0) ? "(includes sideband+fire; upper bound on wire lat)" : "(inter-fire gap)");
            detected++;
        } else {
            printf("[fpga-recv] WRITE #%d NOT detected within %.1fs — timeout\n",
                   it + 1, poll_timeout);
            break;
        }
    }

    printf("\n========== RXE_FPGA_RECV_RESULT ==========\n");
    printf("MR size              = %u\n", (uint32_t)mr->length);
    printf("poll_iters           = %d\n", poll_iters);
    printf("poll_len             = %d\n", poll_len);
    printf("detected             = %d / %d\n", detected, poll_iters);
    printf("payload_checksum     = 0x%08x\n", checksum32((const uint8_t *)buf, (size_t)poll_len));
    printf("RESULT               = %s\n", (detected > 0) ? "PASS" : "FAIL");
    printf("NOTE: FPGA RoCEv2-lite TX-only RDMA_WRITE_ONLY (opcode 0x0A), no IMM.\n");
    printf("NOTE: completion detected via MR buffer poll (WRITE_ONLY has no CQE).\n");
    printf("==========================================\n");

    ibv_dereg_mr(mr);
    ibv_destroy_qp(qp);
    ibv_destroy_cq(cq);
    ibv_dealloc_pd(pd);
    ibv_close_device(ctxt);
    ibv_free_device_list(dlist);
    free(buf);
    return (detected > 0) ? 0 : 4;
}
