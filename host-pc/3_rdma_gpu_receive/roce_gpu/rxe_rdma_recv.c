/*
 * rxe_rdma_recv.c — Soft-RoCE (rxe) RDMA WRITE receiver with CUDA pinned-host
 * landing + cudaMemcpyAsync H2D ingest.
 *
 * PROTOCOL CHOICE — RAW QP + TCP SIDEBAND (no rdma_cm)
 * ----------------------------------------------------
 * The target FPGA RoCEv2-lite is TX-only and does NOT implement RDMA CM
 * (connection manager / address resolution / MRA / REP / RTU handshake).
 * rxe in the kernel does accept raw RoCEv2 frames that match an established
 * RC QP, but the QP must first be moved to RTR/RTS with peer {QPN, PSN,
 * GID, LID} known on both sides. We therefore use a tiny TCP sideband
 * socket to exchange the QP/MR tuple, then drive both ends to RTR/RTS
 * and let the initiator post raw RDMA WRITEs.
 *
 * This is exactly the path the FPGA will use: the FPGA will read these
 * same {local_addr, rkey, length, qpn, psn, gid, dgid} values from the
 * receiver's stdout (or via a CSR write from a small host app) and emit
 * raw RoCEv2 BTH/RETH/DETH headers against the receiver's QPN.
 *
 * LOOPBACK TEST (host<->host, both on rxe0):
 *   Terminal 1 (receiver):
 *     ./rxe_rdma_recv --listen -d rxe0 -b 127.0.0.1 -p 9400 -s 1048576
 *   Terminal 2 (sender):
 *     ./rxe_rdma_recv --connect -d rxe0 -a 127.0.0.1 -p 9400 -s 1048576
 *
 * LATENCY TEST (varying sizes, TX timestamp in payload):
 *   Terminal 1:
 *     ./rxe_rdma_recv --listen --latency-test -d rxe0 -b 127.0.0.1 -p 9400 -n 1000
 *   Terminal 2:
 *     ./rxe_rdma_recv --connect --latency-test -d rxe0 -a 127.0.0.1 -p 9400 -n 1000
 *
 * BUILD (gcc, no nvcc):
 *   gcc -O2 -Wall -Wextra rxe_rdma_recv.c -o rxe_rdma_recv \
 *       -libverbs -lrdmacm -L/usr/local/cuda/lib64 -lcudart \
 *       -Wl,-rpath,/usr/local/cuda/lib64 -lm
 *
 * HONESTY NOTE
 *   This is software RoCE (rxe) on the kernel, NOT hardware RNIC RDMA.
 * The RDMA verbs API is the real libibverbs surface that a ConnectX-class
 * RNIC would also expose. The FPGA's RoCEv2-lite emitter targets the same
 * UDP/4791 + BTH/RETH wire format that rxe decodes in software.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <errno.h>
#include <getopt.h>
#include <time.h>
#include <math.h>
#include <signal.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <infiniband/verbs.h>

/* rdma/rdma_cma.h pulled in only for IBV_PORT_* / gid helpers we reuse; we
 * do NOT use rdmacm CM, but the header provides IBV_LINK_LAYER_INFINITY etc. */
#include <rdma/rdma_cma.h>

#include <cuda_runtime_api.h>

#define MAX_WR          64
#define MAX_SGE         1
#define DEFAULT_PORT    9400
#define SIDEBAND_PORT   9401   /* TCP exchange of QP/MR tuple */
#define MAX_LAT_SIZES   8
#define RX_CHUNK        4096   /* rxe/loopback chunk; keep <= active_mtu */

/* Sideband exchange record. Packed, network-order fields. This is what the
 * FPGA (or a sideband agent) must learn about the receiver before it can
 * emit raw RoCEv2 WRITEs. */
struct sideband_info {
    uint32_t qpn;           /* receiver QPN (host byte order on the wire) */
    uint32_t psn;           /* receiver starting PSN */
    uint32_t rkey;          /* receiver MR rkey */
    uint32_t length;        /* receiver MR length (bytes) */
    uint64_t remote_addr;   /* receiver MR base vaddr */
    uint8_t  gid[16];       /* receiver GID (raw, big-endian on the wire) */
    uint16_t lid;           /* receiver LID (0 for RoCE/Ethernet) */
    uint8_t  gid_index;     /* receiver gid_index used */
    uint8_t  _pad[3];
    uint32_t magic;         /* 0xR0CE0001 sanity */
} __attribute__((packed));

#define SIDEBAND_MAGIC 0x524F4345u /* "ROCE" */

struct ctx {
    const char        *dev_name;
    const char        *bind_addr;
    const char        *dst_addr;
    int                sideband_port;
    int                rdma_port_hint; /* unused for raw QP; kept for docs */
    int                size;
    int                n_iter;
    int                latency_test;
    int                is_listen;
    /* IB */
    struct ibv_device *dev;
    struct ibv_context *ctxt;
    struct ibv_pd     *pd;
    struct ibv_cq     *cq;
    struct ibv_qp     *qp;
    struct ibv_mr     *mr;       /* data MR (pinned on server, source on client) */
    void              *buf;      /* cudaHostAlloc (server) or malloc (client) */
    /* latency recv MR (server only) — kept here so we can dereg at teardown */
    struct ibv_mr     *imm_mr;
    void              *imm_buf;
    /* CUDA (server only) */
    void              *d_dst;
    /* sideband */
    int                sb_fd;    /* TCP fd (server: accept child; client: connect) */
    /* GID */
    uint8_t            gid[16];
    uint16_t           lid;
    uint8_t            gid_index;
    uint32_t           qpn;
    uint32_t           psn;
};

/* ---------- small helpers ---------- */

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint32_t checksum32(const uint8_t *p, size_t n) {
    uint32_t s = 0;
    for (size_t i = 0; i < n; i++)
        s = ((s + p[i]) * 16777619u) & 0xFFFFFFFFu;
    return s;
}

static void die(const char *msg) {
    fprintf(stderr, "FATAL: %s (errno=%d %s)\n", msg, errno, strerror(errno));
    exit(1);
}

static void hex_gid(const uint8_t *g, char *out, size_t outsz) {
    snprintf(out, outsz,
        "%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x",
        g[0],g[1],g[2],g[3],g[4],g[5],g[6],g[7],
        g[8],g[9],g[10],g[11],g[12],g[13],g[14],g[15]);
}

/* ---------- IB device open ---------- */

static struct ibv_device *find_dev(const char *name) {
    int num = 0;
    struct ibv_device **list = ibv_get_device_list(&num);
    if (!list) die("ibv_get_device_list");
    struct ibv_device *found = NULL;
    for (int i = 0; i < num; i++) {
        if (!name || strcmp(list[i]->name, name) == 0) { found = list[i]; break; }
    }
    if (!found) {
        fprintf(stderr, "device '%s' not found; available:\n", name ? name : "<any>");
        for (int i = 0; i < num; i++) fprintf(stderr, "  %s\n", list[i]->name);
        ibv_free_device_list(list);
        exit(2);
    }
    ibv_free_device_list(list);
    return found;
}

/* Pick a GID index for the port. For rxe, index 0 is the IPv6 link-local GID
 * (fe80::...) which does NOT route over loopback/IPv4 and produces
 * ENETUNREACH at ibv_modify_qp RTR. We prefer an IPv4-mapped RoCEv2 GID
 * (::ffff:<ipv4>) which rxe derives from the netdev's IPv4 address. Falls
 * back to index 0 only if no IPv4-mapped GID is present. */
static int pick_gid_index(struct ibv_context *ctxt, int port,
                          uint8_t *gid_out, union ibv_gid *raw_out) {
    if (port < 1) port = 1;
    int fallback = -1;
    for (int g = 0; g < 64; g++) {
        union ibv_gid gtmp;
        if (ibv_query_gid(ctxt, port, g, &gtmp)) continue;
        if (gtmp.global.interface_id == 0 && gtmp.global.subnet_prefix == 0)
            continue;
        /* IPv4-mapped RoCEv2 GID: bytes [0..9]=0, [10..11]=0xFF, [12..15]=IPv4 */
        const uint8_t *r = gtmp.raw;
        int is_v4_mapped =
            r[0]==0 && r[1]==0 && r[2]==0 && r[3]==0 &&
            r[4]==0 && r[5]==0 && r[6]==0 && r[7]==0 &&
            r[8]==0 && r[9]==0 && r[10]==0xFF && r[11]==0xFF;
        if (is_v4_mapped) {
            memcpy(gid_out, gtmp.raw, 16);
            if (raw_out) *raw_out = gtmp;
            return g;
        }
        if (fallback < 0) {
            memcpy(gid_out, gtmp.raw, 16);
            if (raw_out) *raw_out = gtmp;
            fallback = g;
        }
    }
    if (fallback >= 0) return fallback;
    /* nothing — use index 0 with zero GID (will likely fail RTR) */
    memset(gid_out, 0, 16);
    if (raw_out) memset(raw_out, 0, sizeof(*raw_out));
    return 0;
}

static void open_ib(struct ctx *c) {
    c->dev = find_dev(c->dev_name);
    c->ctxt = ibv_open_device(c->dev);
    if (!c->ctxt) die("ibv_open_device");

    struct ibv_port_attr pattr;
    if (ibv_query_port(c->ctxt, 1, &pattr)) die("ibv_query_port");
    c->lid = pattr.lid; /* 0 for RoCE/Ethernet */

    c->gid_index = (uint8_t)pick_gid_index(c->ctxt, 1, c->gid, NULL);

    c->pd = ibv_alloc_pd(c->ctxt);
    if (!c->pd) die("ibv_alloc_pd");
    int cq_depth = MAX_WR + 8;
    if (c->latency_test) cq_depth = c->n_iter + 32;
    c->cq = ibv_create_cq(c->ctxt, cq_depth, NULL, NULL, 0);
    if (!c->cq) die("ibv_create_cq");
}

static struct ibv_qp *create_qp(struct ctx *c) {
    struct ibv_qp_init_attr qia;
    memset(&qia, 0, sizeof(qia));
    qia.send_cq = c->cq;
    qia.recv_cq = c->cq;
    /* In latency mode the server posts one recv WR per RDMA_WRITE_WITH_IMM
     * iteration up-front, so the recv queue must hold n_iter+slack. Scale
     * the CQ to match. */
    int recv_wr = MAX_WR;
    int send_wr = MAX_WR;
    if (c->latency_test) {
        recv_wr = c->n_iter + 16;
        send_wr = c->n_iter + 16;
    }
    qia.cap.max_send_wr = send_wr;
    qia.cap.max_recv_wr = recv_wr;
    qia.cap.max_send_sge = MAX_SGE;
    qia.cap.max_recv_sge = MAX_SGE;
    qia.cap.max_inline_data = 64; /* small inline for latency path */
    qia.qp_type = IBV_QPT_RC;
    struct ibv_qp *qp = ibv_create_qp(c->pd, &qia);
    if (!qp) die("ibv_create_qp");
    return qp;
}

/* Move QP INIT -> RTR (receiver). peer_* come from sideband. */
static void qp_to_rtr(struct ibv_qp *qp, uint32_t peer_qpn, uint32_t peer_psn,
                      const uint8_t *peer_gid, uint8_t my_gid_index,
                      uint8_t port) {
    struct ibv_qp_attr attr;
    memset(&attr, 0, sizeof(attr));
    attr.qp_state           = IBV_QPS_RTR;
    attr.path_mtu           = IBV_MTU_1024;
    attr.dest_qp_num        = peer_qpn;
    attr.rq_psn             = peer_psn;
    attr.max_dest_rd_atomic = 1;
    attr.min_rnr_timer      = 12;
    attr.ah_attr.dlid       = 0;            /* RoCE: ignored, use GRH */
    attr.ah_attr.sl         = 0;
    attr.ah_attr.src_path_bits = 0;
    attr.ah_attr.port_num   = port;
    attr.ah_attr.is_global  = 1;
    attr.ah_attr.grh.hop_limit = 64;
    attr.ah_attr.grh.traffic_class = 0;
    attr.ah_attr.grh.sgid_index = my_gid_index;
    memcpy(attr.ah_attr.grh.dgid.raw, peer_gid, 16);

    int flags = IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU |
                IBV_QP_DEST_QPN | IBV_QP_RQ_PSN |
                IBV_QP_MAX_DEST_RD_ATOMIC | IBV_QP_MIN_RNR_TIMER;
    if (ibv_modify_qp(qp, &attr, flags)) die("ibv_modify_qp RTR");
}

/* Move QP RTR -> RTS (sender). */
static void qp_to_rts(struct ibv_qp *qp, uint32_t my_psn, uint8_t port) {
    (void)port;
    struct ibv_qp_attr attr;
    memset(&attr, 0, sizeof(attr));
    attr.qp_state          = IBV_QPS_RTS;
    attr.sq_psn            = my_psn;
    attr.timeout           = 14;
    attr.retry_cnt         = 7;
    attr.rnr_retry         = 7;
    attr.max_rd_atomic     = 1;
    int flags = IBV_QP_STATE | IBV_QP_SQ_PSN | IBV_QP_TIMEOUT |
                IBV_QP_RETRY_CNT | IBV_QP_RNR_RETRY | IBV_QP_MAX_QP_RD_ATOMIC;
    if (ibv_modify_qp(qp, &attr, flags)) die("ibv_modify_qp RTS");
}

static void qp_to_init(struct ibv_qp *qp, uint8_t port, uint8_t gid_index) {
    (void)gid_index;
    struct ibv_qp_attr attr;
    memset(&attr, 0, sizeof(attr));
    attr.qp_state        = IBV_QPS_INIT;
    attr.port_num        = port;
    attr.pkey_index      = 0;
    attr.qp_access_flags = IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE |
                           IBV_ACCESS_REMOTE_READ;
    int flags = IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS;
    if (ibv_modify_qp(qp, &attr, flags)) die("ibv_modify_qp INIT");
}

/* ---------- sideband (TCP) ---------- */

static int sb_listen(struct ctx *c) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) die("socket");
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons(c->sideband_port);
    if (c->bind_addr) inet_pton(AF_INET, c->bind_addr, &sin.sin_addr);
    if (bind(s, (struct sockaddr *)&sin, sizeof(sin)) < 0) die("bind sideband");
    if (listen(s, 1) < 0) die("listen sideband");
    fprintf(stderr, "[sideband] listening on %s:%d\n",
            c->bind_addr ? c->bind_addr : "0.0.0.0", c->sideband_port);
    struct sockaddr_in peer;
    socklen_t plen = sizeof(peer);
    int a = accept(s, (struct sockaddr *)&peer, &plen);
    if (a < 0) die("accept sideband");
    close(s);
    fprintf(stderr, "[sideband] accepted from %s:%d\n",
            inet_ntoa(peer.sin_addr), ntohs(peer.sin_port));
    return a;
}

static int sb_connect(struct ctx *c) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) die("socket");
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons(c->sideband_port);
    if (!c->dst_addr) die("no --dst for sideband connect");
    inet_pton(AF_INET, c->dst_addr, &sin.sin_addr);
    if (connect(s, (struct sockaddr *)&sin, sizeof(sin)) < 0) die("connect sideband");
    fprintf(stderr, "[sideband] connected to %s:%d\n",
            c->dst_addr, c->sideband_port);
    return s;
}

static int sb_send(int fd, const void *p, size_t n) {
    size_t off = 0;
    while (off < n) {
        ssize_t w = send(fd, (const char *)p + off, n - off, 0);
        if (w <= 0) die("sb_send");
        off += w;
    }
    return 0;
}

static int sb_recv(int fd, void *p, size_t n) {
    size_t off = 0;
    while (off < n) {
        ssize_t r = recv(fd, (char *)p + off, n - off, 0);
        if (r <= 0) die("sb_recv");
        off += r;
    }
    return 0;
}

static void sb_xchg(int fd, struct sideband_info *mine, struct sideband_info *peer) {
    /* simple half-duplex exchange: smaller-side sends first; we choose:
     * sender (client) sends first, receiver replies. Caller sets mine. */
    sb_send(fd, mine, sizeof(*mine));
    sb_recv(fd, peer, sizeof(*peer));
    if (peer->magic != SIDEBAND_MAGIC) {
        fprintf(stderr, "sideband magic mismatch: 0x%08x\n", peer->magic);
        exit(3);
    }
}

/* ---------- receiver (server) ---------- */

static int run_server(struct ctx *c) {
    printf("[server] dev=%s bind=%s size=%d sideband=%d%s\n",
           c->dev_name, c->bind_addr ? c->bind_addr : "0.0.0.0",
           c->size, c->sideband_port, c->latency_test ? " LATENCY" : "");

    open_ib(c);

    /* CUDA pinned host buffer + device buffer (server only) */
    cudaError_t e;
    e = cudaHostAlloc(&c->buf, c->size, cudaHostAllocDefault);
    if (e != cudaSuccess) {
        fprintf(stderr, "cudaHostAlloc: %s\n", cudaGetErrorString(e));
        return 2;
    }
    e = cudaMalloc(&c->d_dst, c->size);
    if (e != cudaSuccess) {
        fprintf(stderr, "cudaMalloc: %s\n", cudaGetErrorString(e));
        return 2;
    }
    memset(c->buf, 0, c->size);

    /* MR on pinned host memory with remote write access */
    c->mr = ibv_reg_mr(c->pd, c->buf, c->size,
                       IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE);
    if (!c->mr) die("ibv_reg_mr pinned");

    c->qp = create_qp(c);
    qp_to_init(c->qp, 1, c->gid_index);

    c->qpn = c->qp->qp_num;
    c->psn = 0x1234 & 0xFFFFFF;

    /* Print MR info — this is what the FPGA needs to know */
    char gidstr[64];
    hex_gid(c->gid, gidstr, sizeof(gidstr));
    printf("\n========== RECEIVER_MR_INFO (FPGA MUST KNOW THESE) ==========\n");
    printf("  device            = %s\n", c->dev_name);
    printf("  local_addr (vaddr)= 0x%016lx\n", (unsigned long)(uintptr_t)c->mr->addr);
    printf("  rkey              = 0x%08x\n", c->mr->rkey);
    printf("  length            = %u bytes\n", (uint32_t)c->mr->length);
    printf("  qpn               = 0x%06x (%u)\n", c->qpn, c->qpn);
    printf("  psn (expected)    = 0x%06x\n", c->psn);
    printf("  gid_index         = %u\n", c->gid_index);
    printf("  gid (dgid for FPGA TX) = %s\n", gidstr);
    printf("  lid               = %u (0 for RoCE/Ethernet)\n", c->lid);
    printf("  cuda pinned host  = %p\n", c->buf);
    printf("  cuda device dst   = %p\n", c->d_dst);
    printf("==============================================================\n\n");

    /* sideband listen + exchange. Server replies with its info. */
    c->sb_fd = sb_listen(c);
    struct sideband_info mine, peer;
    memset(&mine, 0, sizeof(mine));
    memset(&peer, 0, sizeof(peer));
    /* Receiver sends first so the sender can build the AH. */
    mine.qpn        = c->qpn;
    mine.psn        = c->psn;
    mine.rkey       = c->mr->rkey;
    mine.length     = (uint32_t)c->mr->length;
    mine.remote_addr= (uint64_t)(uintptr_t)c->mr->addr;
    memcpy(mine.gid, c->gid, 16);
    mine.lid        = c->lid;
    mine.gid_index  = c->gid_index;
    mine.magic      = SIDEBAND_MAGIC;
    sb_xchg(c->sb_fd, &mine, &peer);

    printf("[server] peer (sender) qpn=0x%06x psn=0x%06x gid=",
           peer.qpn, peer.psn);
    char pgid[64]; hex_gid(peer.gid, pgid, sizeof(pgid)); printf("%s\n", pgid);

    /* Move to RTR + RTS using peer info */
    qp_to_rtr(c->qp, peer.qpn, peer.psn, peer.gid, c->gid_index, 1);
    qp_to_rts(c->qp, c->psn, 1);

    /* Post receive WRs so the CQ produces a completion per RDMA WRITE (we
     * use RDMA_WRITE only, no immediate, so we must post receives only if
     * we want a WC. rxe does NOT generate a recv WC for plain RDMA_WRITE
     * without immediate. So we instead detect completion via a magic
     * footer the sender writes as the final byte, plus a SEND done marker. */

    /* Allocate a small flag buffer + MR for the sender's SEND "done" marker.
     * In latency mode this recv WR MUST be posted AFTER the per-iteration
     * latency recv WRs, because the RQ is FIFO and RDMA_WRITE_WITH_IMM
     * consumes recv WRs in posting order. If the flag WR is posted first,
     * the first WRITE_WITH_IMM would consume it (and the final SEND done
     * marker would land in a latency slot, producing a spurious size=0
     * completion). So we defer posting the flag WR until after the latency
     * recv WRs are posted. */
    uint32_t *flag = calloc(1, sizeof(uint32_t));
    struct ibv_mr *flag_mr = ibv_reg_mr(c->pd, flag, sizeof(uint32_t),
                                        IBV_ACCESS_LOCAL_WRITE);
    if (!flag_mr) die("ibv_reg_mr flag");
    struct ibv_sge flag_sge = { .addr=(uintptr_t)flag, .length=sizeof(uint32_t),
                                .lkey=flag_mr->lkey };
    struct ibv_recv_wr flag_wr;
    memset(&flag_wr, 0, sizeof(flag_wr));
    flag_wr.wr_id = 0xD0DEull;
    flag_wr.sg_list = &flag_sge;
    flag_wr.num_sge = 1;
    struct ibv_recv_wr *bad;
    if (!c->latency_test) {
        /* non-latency: only the flag WR is needed (single SEND done marker) */
        if (ibv_post_recv(c->qp, &flag_wr, &bad)) die("ibv_post_recv flag");
    }

    /* Per-iteration recv WRs for latency mode (one for each sender
     * RDMA_WRITE_WITH_IMM that carries the per-iter size as imm_data).
     * Posted BEFORE the flag WR so the FIFO RQ hands the first WRITE_WITH_IMM
     * a latency recv, not the flag recv. */
    if (c->latency_test) {
        c->imm_buf = calloc(c->n_iter, sizeof(uint32_t));
        c->imm_mr = ibv_reg_mr(c->pd, c->imm_buf,
                                c->n_iter * sizeof(uint32_t),
                                IBV_ACCESS_LOCAL_WRITE);
        if (!c->imm_mr) die("ibv_reg_mr imm");
        for (int i = 0; i < c->n_iter; i++) {
            struct ibv_sge sge = { .addr=(uintptr_t)((uint32_t *)c->imm_buf + i),
                                   .length=sizeof(uint32_t),
                                   .lkey=c->imm_mr->lkey };
            struct ibv_recv_wr rw;
            memset(&rw, 0, sizeof(rw));
            rw.wr_id = 0x100000000ull | (uint64_t)i; /* bit 32 = latency flag */
            rw.sg_list = &sge;
            rw.num_sge = 1;
            struct ibv_recv_wr *b;
            if (ibv_post_recv(c->qp, &rw, &b)) die("ibv_post_recv imm");
        }
        /* Now post the flag WR AFTER the latency recv WRs so the FIFO RQ
         * reserves it for the final SEND done marker. */
        if (ibv_post_recv(c->qp, &flag_wr, &bad)) die("ibv_post_recv flag (lat)");
    }

    /* ---- Receive loop ---- */
    double t_first = now_s();
    uint64_t t_first_ns = now_ns();

    /* Latency bookkeeping */
    int      n_done = 0;
    int      sizes[MAX_LAT_SIZES] = {64, 256, 512, 1024, 1400, 0, 0, 0};
    int      n_sizes = 5;
    /* per-size latency arrays (cap per-size at n_iter) */
    double  *lat_us = calloc(c->n_iter > 0 ? c->n_iter : 1, sizeof(double));
    int     *lat_sz = calloc(c->n_iter > 0 ? c->n_iter : 1, sizeof(int));
    double  *h2d_us = calloc(c->n_iter > 0 ? c->n_iter : 1, sizeof(double));
    int      lat_count = 0;
    int      expect_iter = c->latency_test ? c->n_iter : 1;

    int got_done = 0;
    while (!got_done || (c->latency_test && n_done < expect_iter)) {
        struct ibv_wc wc;
        int n = ibv_poll_cq(c->cq, 1, &wc);
        if (n < 0) die("ibv_poll_cq server");
        if (n == 0) continue;
        if (wc.status != IBV_WC_SUCCESS) {
            fprintf(stderr, "server WC error: %s wr_id=0x%lx\n",
                    ibv_wc_status_str(wc.status), wc.wr_id);
            return 5;
        }
        if (wc.wr_id == 0xD0DEull) {
            got_done = 1;
            printf("[server] done marker (SEND) received: flag=0x%x\n", *flag);
            continue;
        }
        if ((wc.wr_id & 0x100000000ull) == 0x100000000ull) {
            /* latency iteration completion (RDMA_WRITE_WITH_IMM) */
            int idx = (int)(wc.wr_id & 0xFFFFFF);
            uint32_t sz = wc.imm_data;
            /* Read TX timestamp embedded in first 8 bytes of the written MR.
             * The sender wrote: [uint64_t tx_ns][payload...]. */
            uint64_t tx_ns;
            memcpy(&tx_ns, c->buf, sizeof(tx_ns));
            uint64_t cq_ns = now_ns();
            double lat = (double)(cq_ns - tx_ns) / 1000.0; /* us */
            lat_us[lat_count] = lat;
            lat_sz[lat_count] = (int)sz;
            lat_count++;
            n_done++;
            if (idx % 200 == 0)
                printf("[server] iter %d/%d sz=%u lat=%.3f us\n",
                       idx, expect_iter, sz, lat);
            continue;
        }
        /* Unknown WR id: ignore */
    }

    double t_end = now_s();
    double total_s = t_end - t_first;
    (void)t_first_ns;

    /* Per-size H2D microbenchmark (latency mode only).
     * Decoupled from the RDMA loop so the rxe latency measurement is not
     * polluted by 1000 synchronous GPU copies. For each size we run a short
     * warmup then N timed cudaMemcpyAsync+sync iterations into the GPU. */
    double h2d_avg_us[MAX_LAT_SIZES] = {0};
    if (c->latency_test) {
        int h2d_iters = 100;
        for (int s_i = 0; s_i < n_sizes; s_i++) {
            int sz = sizes[s_i];
            /* warmup */
            for (int w = 0; w < 10; w++) {
                cudaMemcpyAsync(c->d_dst, c->buf, sz, cudaMemcpyHostToDevice, 0);
                cudaDeviceSynchronize();
            }
            double h0 = now_s();
            for (int it = 0; it < h2d_iters; it++) {
                cudaMemcpyAsync(c->d_dst, c->buf, sz, cudaMemcpyHostToDevice, 0);
                cudaDeviceSynchronize();
            }
            double h1 = now_s();
            h2d_avg_us[s_i] = (h1 - h0) * 1e6 / h2d_iters;
        }
    }

    /* Bulk H2D copy of the final buffer (always — needed for GPU verify) */
    double h2d_s = 0;
    if (!c->latency_test) {
        double h0 = now_s();
        cudaError_t ce = cudaMemcpyAsync(c->d_dst, c->buf, c->size,
                                         cudaMemcpyHostToDevice, 0);
        if (ce != cudaSuccess) {
            fprintf(stderr, "cudaMemcpyAsync H2D: %s\n", cudaGetErrorString(ce));
            return 6;
        }
        cudaDeviceSynchronize();
        double h1 = now_s();
        h2d_s = h1 - h0;
    } else {
        cudaMemcpyAsync(c->d_dst, c->buf, 1400, cudaMemcpyHostToDevice, 0);
        cudaDeviceSynchronize();
    }

    /* Verify: D2H copy back + checksum.
     * Sender writes [uint64_t tx_ns][payload pattern...]. The pattern starts
     * at byte 8: byte (8+i) = ((8+i) & 0xFF) ^ 0xA5. We verify only the
     * payload region (skip the 8-byte timestamp slot). In latency mode the
     * last write is 1400 B total => 1392 B of payload. */
    int last_write = c->latency_test ? 1400 : c->size;
    int verify_off = 8;
    int verify_len = last_write - 8;
    if (verify_len < 0) verify_len = 0;
    uint8_t *host_back = malloc(verify_len);
    if (verify_len > 0)
        cudaMemcpy(host_back, (uint8_t *)c->d_dst + verify_off, verify_len,
                   cudaMemcpyDeviceToHost);
    uint8_t *expected = malloc(verify_len);
    for (int i = 0; i < verify_len; i++)
        expected[i] = (uint8_t)(((i + verify_off) & 0xFF) ^ 0xA5);
    uint32_t csum_pinned = checksum32((uint8_t *)c->buf + verify_off, verify_len);
    uint32_t csum_gpu    = checksum32(host_back, verify_len);
    uint32_t csum_exp    = checksum32(expected, verify_len);
    int ok = (verify_len > 0) && (csum_gpu == csum_exp) &&
             (csum_pinned == csum_exp);

    if (!c->latency_test) {
        double rdma_gbps = (c->size * 8.0) / (total_s * 1e9);
        double h2d_gbps  = (c->size * 8.0) / (h2d_s * 1e9);
        printf("\n========== RXE_RDMA_SERVER_RESULT ==========\n");
        printf("transfer_bytes       = %d\n", c->size);
        printf("rdma_total_s         = %.6f\n", total_s);
        printf("rdma_write_Gbps      = %.3f   (into pinned host MR via rxe)\n", rdma_gbps);
        printf("h2d_copy_s           = %.6f\n", h2d_s);
        printf("h2d_copy_Gbps        = %.3f   (pinned host -> GPU VRAM)\n", h2d_gbps);
        printf("checksum_pinned      = 0x%08x\n", csum_pinned);
        printf("checksum_gpu         = 0x%08x\n", csum_gpu);
        printf("checksum_expected    = 0x%08x\n", csum_exp);
        printf("RESULT               = %s\n", ok ? "PASS" : "FAIL");
        printf("NOTE: software RoCE (rxe). NOT GPUDirect RDMA.\n");
        printf("=============================================\n");
    } else {
        /* Per-size latency aggregation (H2D avg from separate microbenchmark) */
        printf("\n========== RXE_RDMA_LATENCY_RESULT ==========\n");
        printf("iterations           = %d\n", lat_count);
        printf("protocol             = rxe RDMA_WRITE_WITH_IMM (loopback)\n");
        printf("h2d_meas             = separate cudaMemcpyAsync+sync microbench (100 iters)\n");
        printf("size_B  n   min_us   avg_us   med_us   p99_us   max_us   h2d_avg_us\n");
        for (int s_i = 0; s_i < n_sizes; s_i++) {
            int sz = sizes[s_i];
            int cnt = 0;
            double *v = calloc(lat_count, sizeof(double));
            for (int k = 0; k < lat_count; k++)
                if (lat_sz[k] == sz) v[cnt++] = lat_us[k];
            if (cnt == 0) { free(v); continue; }
            for (int a = 0; a < cnt; a++)
                for (int b = a + 1; b < cnt; b++)
                    if (v[b] < v[a]) { double t = v[a]; v[a] = v[b]; v[b] = t; }
            double mn = v[0], mx = v[cnt-1], sum = 0;
            for (int a = 0; a < cnt; a++) sum += v[a];
            double avg = sum / cnt;
            double med = v[cnt/2];
            int p99i = (int)(0.99 * cnt); if (p99i >= cnt) p99i = cnt - 1;
            double p99 = v[p99i];
            printf("%-7d %-3d %-8.2f %-8.2f %-8.2f %-8.2f %-8.2f %-8.2f\n",
                   sz, cnt, mn, avg, med, p99, mx, h2d_avg_us[s_i]);
            free(v);
        }
        printf("checksum_gpu         = 0x%08x (expected 0x%08x) %s\n",
               csum_gpu, csum_exp, ok ? "PASS" : "FAIL");
        printf("NOTE: software RoCE (rxe). Latency = CQ_poll - tx_ns in payload.\n");
        printf("==============================================\n");

        /* CSV dump: per-iter RDMA latency (h2d measured separately, not per-iter) */
        printf("\n--- CSV: iter,size_B,rdma_lat_us ---\n");
        for (int k = 0; k < lat_count; k++)
            printf("%d,%d,%.3f\n", k, lat_sz[k], lat_us[k]);
        printf("--- CSV: size_B,h2d_avg_us ---\n");
        for (int s_i = 0; s_i < n_sizes; s_i++)
            printf("%d,%.3f\n", sizes[s_i], h2d_avg_us[s_i]);
    }

    /* teardown */
    close(c->sb_fd);
    ibv_dereg_mr(c->mr);
    ibv_dereg_mr(flag_mr);
    free(flag); free(host_back); free(expected);
    free(lat_us); free(lat_sz); free(h2d_us);
    if (c->imm_mr) { ibv_dereg_mr(c->imm_mr); free(c->imm_buf); }
    cudaFree(c->d_dst);
    cudaFreeHost(c->buf);
    ibv_destroy_qp(c->qp);
    ibv_destroy_cq(c->cq);
    ibv_dealloc_pd(c->pd);
    ibv_close_device(c->ctxt);
    return ok ? 0 : 10;
}

/* ---------- sender (client) — simulates FPGA TX path ---------- */

static int run_client(struct ctx *c) {
    printf("[client] dev=%s dst=%s sideband=%d size=%d%s\n",
           c->dev_name, c->dst_addr, c->sideband_port, c->size,
           c->latency_test ? " LATENCY" : "");

    open_ib(c);

    /* Source buffer (malloc, not pinned — client is the FPGA stand-in) */
    c->buf = malloc(c->size);
    if (!c->buf) die("malloc src");
    memset(c->buf, 0, c->size);
    /* Pattern after the 8-byte TX timestamp slot */
    for (int i = 8; i < c->size; i++)
        ((uint8_t *)c->buf)[i] = (uint8_t)((i & 0xFF) ^ 0xA5);
    c->mr = ibv_reg_mr(c->pd, c->buf, c->size, IBV_ACCESS_LOCAL_WRITE);
    if (!c->mr) die("ibv_reg_mr src");

    c->qp = create_qp(c);
    qp_to_init(c->qp, 1, c->gid_index);
    c->qpn = c->qp->qp_num;
    c->psn = 0x4321 & 0xFFFFFF;

    /* sideband connect: receive receiver info, send our info */
    c->sb_fd = sb_connect(c);
    struct sideband_info mine, peer;
    memset(&mine, 0, sizeof(mine));
    memset(&peer, 0, sizeof(peer));
    /* Receiver sent first; we send after receiving. But sb_xchg sends first.
     * Implement explicit ordering: recv peer, then send mine. */
    sb_recv(c->sb_fd, &peer, sizeof(peer));
    if (peer.magic != SIDEBAND_MAGIC) {
        fprintf(stderr, "peer sideband magic mismatch 0x%08x\n", peer.magic);
        return 3;
    }
    mine.qpn = c->qpn; mine.psn = c->psn;
    mine.rkey = c->mr->rkey; mine.length = (uint32_t)c->mr->length;
    mine.remote_addr = (uint64_t)(uintptr_t)c->mr->addr;
    memcpy(mine.gid, c->gid, 16); mine.lid = c->lid;
    mine.gid_index = c->gid_index; mine.magic = SIDEBAND_MAGIC;
    sb_send(c->sb_fd, &mine, sizeof(mine));

    char pgid[64]; hex_gid(peer.gid, pgid, sizeof(pgid));
    printf("[client] receiver qpn=0x%06x psn=0x%06x rkey=0x%08x "
           "addr=0x%016lx len=%u gid=%s\n",
           peer.qpn, peer.psn, peer.rkey, (unsigned long)peer.remote_addr,
           peer.length, pgid);

    /* Move to RTR (we will receive the done ack if any) + RTS */
    qp_to_rtr(c->qp, peer.qpn, peer.psn, peer.gid, c->gid_index, 1);
    qp_to_rts(c->qp, c->psn, 1);

    if (!c->latency_test) {
        /* Single RDMA WRITE of full size, then a SEND done marker */
        uint64_t tx_ns = now_ns();
        memcpy(c->buf, &tx_ns, sizeof(tx_ns));

        struct ibv_sge sge = { .addr=(uintptr_t)c->buf,
                               .length=(uint32_t)c->size,
                               .lkey=c->mr->lkey };
        struct ibv_send_wr wr;
        memset(&wr, 0, sizeof(wr));
        wr.wr_id = 0x1;
        wr.sg_list = &sge;
        wr.num_sge = 1;
        wr.opcode = IBV_WR_RDMA_WRITE;
        wr.send_flags = IBV_SEND_SIGNALED;
        wr.wr.rdma.remote_addr = peer.remote_addr;
        wr.wr.rdma.rkey = peer.rkey;
        struct ibv_send_wr *bad;
        if (ibv_post_send(c->qp, &wr, &bad)) die("ibv_post_send RDMA_WRITE");
        /* poll */
        for (;;) {
            struct ibv_wc wc; int n = ibv_poll_cq(c->cq, 1, &wc);
            if (n == 1 && wc.status == IBV_WC_SUCCESS && wc.wr_id == 0x1) break;
            if (n == 1 && wc.status != IBV_WC_SUCCESS) {
                fprintf(stderr, "client write WC: %s\n", ibv_wc_status_str(wc.status));
                return 7;
            }
        }

        /* SEND done marker so the server knows we're finished */
        uint32_t *done = calloc(1, sizeof(uint32_t)); *done = 0xDEADBEEFu;
        struct ibv_mr *done_mr = ibv_reg_mr(c->pd, done, sizeof(uint32_t),
                                            IBV_ACCESS_LOCAL_WRITE);
        struct ibv_sge ds = { .addr=(uintptr_t)done, .length=sizeof(uint32_t),
                              .lkey=done_mr->lkey };
        struct ibv_send_wr dw; memset(&dw, 0, sizeof(dw));
        dw.wr_id = 0x2; dw.sg_list = &ds; dw.num_sge = 1;
        dw.opcode = IBV_WR_SEND; dw.send_flags = IBV_SEND_SIGNALED;
        if (ibv_post_send(c->qp, &dw, &bad)) die("ibv_post_send done");
        for (;;) {
            struct ibv_wc wc; int n = ibv_poll_cq(c->cq, 1, &wc);
            if (n == 1 && wc.status == IBV_WC_SUCCESS && wc.wr_id == 0x2) break;
            if (n == 1 && wc.status != IBV_WC_SUCCESS) {
                fprintf(stderr, "client done WC: %s\n", ibv_wc_status_str(wc.status));
                break;
            }
        }
        printf("[client] RDMA WRITE %d bytes + done marker sent\n", c->size);
        ibv_dereg_mr(done_mr); free(done);
    } else {
        /* Latency mode: N iterations cycling through sizes; each iteration
         * uses RDMA_WRITE_WITH_IMM (imm_data = size) so the server gets a
         * WC per write. Embed tx_ns in first 8 bytes. */
        int sizes[MAX_LAT_SIZES] = {64, 256, 512, 1024, 1400};
        int n_sizes = 5;
        int n_per_size = c->n_iter / n_sizes;
        if (n_per_size < 1) n_per_size = 1;
        int total = n_per_size * n_sizes;
        printf("[client] latency: %d iters total (%d per size x %d sizes)\n",
               total, n_per_size, n_sizes);
        int posted = 0;
        for (int s_i = 0; s_i < n_sizes; s_i++) {
            int sz = sizes[s_i];
            for (int it = 0; it < n_per_size; it++) {
                /* set TX timestamp + payload pattern */
                uint64_t tx_ns = now_ns();
                memcpy(c->buf, &tx_ns, sizeof(tx_ns));
                for (int i = 8; i < sz; i++)
                    ((uint8_t *)c->buf)[i] = (uint8_t)((i & 0xFF) ^ 0xA5);
                struct ibv_sge sge = { .addr=(uintptr_t)c->buf,
                                       .length=(uint32_t)sz,
                                       .lkey=c->mr->lkey };
                struct ibv_send_wr wr; memset(&wr, 0, sizeof(wr));
                wr.wr_id = 0x100000ull | (uint64_t)posted;
                wr.sg_list = &sge; wr.num_sge = 1;
                wr.opcode = IBV_WR_RDMA_WRITE_WITH_IMM;
                wr.imm_data = (uint32_t)sz;
                wr.send_flags = IBV_SEND_SIGNALED;
                wr.wr.rdma.remote_addr = peer.remote_addr;
                wr.wr.rdma.rkey = peer.rkey;
                struct ibv_send_wr *bad;
                if (ibv_post_send(c->qp, &wr, &bad)) {
                    fprintf(stderr, "post_send lat iter %d: %s\n",
                            posted, strerror(errno));
                    return 7;
                }
                /* poll this WR to completion before next (no pipelining:
                 * we want clean per-iter latency on the server side) */
                for (;;) {
                    struct ibv_wc wc; int n = ibv_poll_cq(c->cq, 1, &wc);
                    if (n == 1 && wc.status == IBV_WC_SUCCESS &&
                        wc.wr_id == wr.wr_id) break;
                    if (n == 1 && wc.status != IBV_WC_SUCCESS) {
                        fprintf(stderr, "client lat WC: %s wr_id=0x%lx\n",
                                ibv_wc_status_str(wc.status), wc.wr_id);
                        return 7;
                    }
                }
                posted++;
            }
        }
        /* SEND done marker */
        uint32_t *done = calloc(1, sizeof(uint32_t)); *done = 0xDEADBEEFu;
        struct ibv_mr *done_mr = ibv_reg_mr(c->pd, done, sizeof(uint32_t),
                                            IBV_ACCESS_LOCAL_WRITE);
        struct ibv_sge ds = { .addr=(uintptr_t)done, .length=sizeof(uint32_t),
                              .lkey=done_mr->lkey };
        struct ibv_send_wr dw; memset(&dw, 0, sizeof(dw));
        dw.wr_id = 0x2; dw.sg_list = &ds; dw.num_sge = 1;
        dw.opcode = IBV_WR_SEND; dw.send_flags = IBV_SEND_SIGNALED;
        struct ibv_send_wr *bad;
        if (ibv_post_send(c->qp, &dw, &bad)) die("ibv_post_send done");
        for (;;) {
            struct ibv_wc wc; int n = ibv_poll_cq(c->cq, 1, &wc);
            if (n == 1 && wc.status == IBV_WC_SUCCESS && wc.wr_id == 0x2) break;
            if (n == 1 && wc.status != IBV_WC_SUCCESS) break;
        }
        printf("[client] latency test done: %d RDMA_WRITE_WITH_IMM sent\n",
               posted);
        ibv_dereg_mr(done_mr); free(done);
    }

    close(c->sb_fd);
    ibv_dereg_mr(c->mr);
    free(c->buf);
    ibv_destroy_qp(c->qp);
    ibv_destroy_cq(c->cq);
    ibv_dealloc_pd(c->pd);
    ibv_close_device(c->ctxt);
    return 0;
}

/* ---------- main ---------- */

static void usage(const char *prog) {
    fprintf(stderr,
      "usage: %s --listen | --connect [opts]\n"
      "  --listen              receiver mode (pinned host MR + GPU)\n"
      "  --connect             sender mode (simulates FPGA TX)\n"
      "  --latency-test        N varying-size RDMA_WRITE_WITH_IMM iters\n"
      "  -d <dev>              rxe device (default rxe0)\n"
      "  -b <bind_ip>          bind IP (listen side)\n"
      "  -a <dst_ip>           destination IP (connect side)\n"
      "  -p <port>             sideband TCP port (default 9401)\n"
      "  -s <bytes>            transfer size (default 1048576)\n"
      "  -n <iters>            latency iterations (default 1000)\n",
      prog);
}

int main(int argc, char **argv) {
    struct ctx c;
    memset(&c, 0, sizeof(c));
    c.dev_name = "rxe0";
    c.bind_addr = NULL;
    c.dst_addr = NULL;
    c.sideband_port = SIDEBAND_PORT;
    c.size = 1048576;
    c.n_iter = 1000;
    c.latency_test = 0;
    c.is_listen = -1;

    static struct option lopts[] = {
        {"listen",       no_argument,       0, 'L'},
        {"connect",      no_argument,       0, 'C'},
        {"latency-test", no_argument,       0, 'T'},
        {"dev",          required_argument, 0, 'd'},
        {"bind",         required_argument, 0, 'b'},
        {"addr",         required_argument, 0, 'a'},
        {"port",         required_argument, 0, 'p'},
        {"size",         required_argument, 0, 's'},
        {"iters",        required_argument, 0, 'n'},
        {"help",         no_argument,       0, 'h'},
        {0,0,0,0}
    };
    int o, idx;
    while ((o = getopt_long(argc, argv, "d:b:a:p:s:n:h", lopts, &idx)) != -1) {
        switch (o) {
            case 'L': c.is_listen = 1; break;
            case 'C': c.is_listen = 0; break;
            case 'T': c.latency_test = 1; break;
            case 'd': c.dev_name = optarg; break;
            case 'b': c.bind_addr = optarg; break;
            case 'a': c.dst_addr = optarg; break;
            case 'p': c.sideband_port = atoi(optarg); break;
            case 's': c.size = atoi(optarg); break;
            case 'n': c.n_iter = atoi(optarg); break;
            case 'h': usage(argv[0]); return 0;
            default: usage(argv[0]); return 2;
        }
    }
    if (c.is_listen < 0) { usage(argv[0]); return 2; }
    if (c.is_listen && !c.bind_addr) c.bind_addr = "0.0.0.0";
    if (!c.is_listen && !c.dst_addr) { fprintf(stderr, "need --addr for connect\n"); return 2; }

    /* ignore SIGPIPE so a closed sideband doesn't kill us */
    signal(SIGPIPE, SIG_IGN);

    return c.is_listen ? run_server(&c) : run_client(&c);
}
