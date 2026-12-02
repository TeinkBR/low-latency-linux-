/*
 * iwarp_gpu_test.c — siw iWARP RDMA WRITE into a CUDA pinned host MR,
 * followed by cudaMemcpyAsync H2D into a GPU buffer + checksum verify.
 *
 * This is NOT GPUDirect RDMA / NOT zero-copy to VRAM.
 * siw does software TCP RDMA into host pinned memory; GPU access requires
 * cudaMemcpyAsync.
 *
 * Topology (loopback via veth + network namespaces):
 *   ns_a / siw_a / 10.0.0.1  = CLIENT (RDMA writer)
 *   ns_b / siw_b / 10.0.0.2  = SERVER (pinned MR + GPU)
 *
 * Build:
 *   gcc -O2 -Wall iwarp_gpu_test.c -o iwarp_gpu_test \
 *       -lrdmacm -libverbs -L/usr/local/cuda/lib64 -lcudart -Wl,-rpath,/usr/local/cuda/lib64
 *
 * Server (ns_b): sudo ip netns exec ns_b ./iwarp_gpu_test server -d siw_b \
 *                   -b 10.0.0.2 -p 9400 -s 1048576
 * Client (ns_a): sudo ip netns exec ns_a ./iwarp_gpu_test client -d siw_a \
 *                   -b 10.0.0.1 -p 9400 -a 10.0.0.2 -s 1048576
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <errno.h>
#include <getopt.h>
#include <time.h>
#include <arpa/inet.h>
#include <infiniband/verbs.h>
#include <rdma/rdma_cma.h>

/* CUDA runtime via dynamic link (no nvcc needed) */
#include <cuda_runtime_api.h>

#define MAX_WR         16
#define DONE_MARKER    0xDEADBEEFu
#define WR_ID_FLAG     0xD0DEull   /* server: recv done-marker WR id */
#define WR_ID_DONE     0xF1EDull   /* client: send done-marker WR id */
#define CHUNK          65536       /* siw over veth breaks at >=128KB; keep 64KB */

/* MR info exchanged in rdma_cm private data (iWARP allows up to 136 bytes
 * private data; we use 24). */
struct mr_info {
    uint64_t addr;
    uint32_t rkey;
    uint32_t size;
} __attribute__((packed));

struct ctx {
    const char        *dev;
    const char        *bind_addr;
    int                port;
    int                size;          /* total transfer bytes */
    struct rdma_event_channel *ec;
    struct rdma_cm_id *id;
    struct ibv_pd     *pd;
    struct ibv_cq     *cq;
    struct ibv_mr     *mr;            /* server: pinned host MR; client: source MR */
    struct ibv_mr     *flag_mr;       /* server: recv flag buffer MR */
    /* CUDA (server only) */
    void              *pinned;        /* cudaHostAlloc pointer */
    void              *d_dst;         /* cudaMalloc pointer */
    void              *d_scratch;     /* cudaMalloc verify scratch */
};

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static uint32_t checksum32(const uint8_t *p, size_t n) {
    uint32_t s = 0;
    for (size_t i = 0; i < n; i++) s = ((s + p[i]) * 16777619u) & 0xFFFFFFFFu;
    return s;
}

static void die(const char *msg) {
    fprintf(stderr, "FATAL: %s (errno=%d %s)\n", msg, errno, strerror(errno));
    exit(1);
}

/* ---------- rdma_cm helpers ---------- */

static int open_dev_and_pd(struct ctx *c) {
    struct ibv_context *ctx = c->id->verbs;
    if (!ctx) die("no verbs context on cm_id");
    c->pd = ibv_alloc_pd(ctx);
    if (!c->pd) die("ibv_alloc_pd");
    c->cq = ibv_create_cq(ctx, MAX_WR + 4, NULL, NULL, 0);
    if (!c->cq) die("ibv_create_cq");
    /* Verify it is the requested device */
    if (c->dev && strcmp(ctx->device->name, c->dev) != 0) {
        fprintf(stderr, "WARN: cm_id bound to device %s, expected %s\n",
                ctx->device->name, c->dev);
    }
    return 0;
}

static int await_event(struct rdma_event_channel *ec,
                       enum rdma_cm_event_type want,
                       struct rdma_cm_id **out_id,
                       struct rdma_cm_event **ev_out) {
    struct rdma_cm_event *ev = NULL;
    if (rdma_get_cm_event(ec, &ev)) die("rdma_get_cm_event");
    if (ev->event != want) {
        fprintf(stderr, "rdma_cm: got %s, expected %s\n",
                rdma_event_str(ev->event), rdma_event_str(want));
        rdma_ack_cm_event(ev);
        return -1;
    }
    if (out_id) *out_id = ev->id;
    if (ev_out) *ev_out = ev;
    else rdma_ack_cm_event(ev);
    return 0;
}

/* ---------- SERVER ---------- */

static int run_server(struct ctx *c) {
    printf("[server] bind=%s port=%d size=%d dev=%s\n",
           c->bind_addr, c->port, c->size, c->dev);

    /* 1. CUDA pinned host buffer + device buffer */
    cudaError_t e;
    e = cudaHostAlloc(&c->pinned, c->size, cudaHostAllocDefault);
    if (e != cudaSuccess) { fprintf(stderr, "cudaHostAlloc: %s\n", cudaGetErrorString(e)); return 2; }
    e = cudaMalloc(&c->d_dst, c->size);
    if (e != cudaSuccess) { fprintf(stderr, "cudaMalloc d_dst: %s\n", cudaGetErrorString(e)); return 2; }
    e = cudaMalloc(&c->d_scratch, c->size);
    if (e != cudaSuccess) { fprintf(stderr, "cudaMalloc d_scratch: %s\n", cudaGetErrorString(e)); return 2; }
    memset(c->pinned, 0, c->size);
    printf("[server] pinned=%p d_dst=%p size=%d\n", c->pinned, c->d_dst, c->size);

    /* 2. rdma_cm listen */
    c->ec = rdma_create_event_channel();
    if (!c->ec) die("rdma_create_event_channel");
    if (rdma_create_id(c->ec, &c->id, NULL, RDMA_PS_TCP)) die("rdma_create_id");

    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons(c->port);
    inet_pton(AF_INET, c->bind_addr, &sin.sin_addr);

    if (rdma_bind_addr(c->id, (struct sockaddr *)&sin)) die("rdma_bind_addr");
    if (rdma_listen(c->id, 1)) die("rdma_listen");
    printf("[server] listening on %s:%d\n", c->bind_addr, c->port);

    /* 3. Accept connection request */
    struct rdma_cm_id *child = NULL;
    if (await_event(c->ec, RDMA_CM_EVENT_CONNECT_REQUEST, &child, NULL)) return 3;
    c->id = child;  /* use the child id */

    /* 4. Open device + register pinned MR */
    open_dev_and_pd(c);
    c->mr = ibv_reg_mr(c->pd, c->pinned, c->size,
                       IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE);
    if (!c->mr) die("ibv_reg_mr pinned");
    printf("[server] pinned MR addr=%p rkey=0x%x len=%zu\n",
           (void *)(uintptr_t)c->mr->addr, c->mr->rkey, c->mr->length);

    /* flag buffer for the client's "done" send */
    uint32_t *flag = calloc(1, sizeof(uint32_t));
    c->flag_mr = ibv_reg_mr(c->pd, flag, sizeof(uint32_t), IBV_ACCESS_LOCAL_WRITE);
    if (!c->flag_mr) die("ibv_reg_mr flag");

    /* Post a receive WR for the done marker */
    struct ibv_qp_init_attr qp_attr;
    memset(&qp_attr, 0, sizeof(qp_attr));
    qp_attr.send_cq = c->cq;
    qp_attr.recv_cq = c->cq;
    qp_attr.cap.max_send_wr = MAX_WR;
    qp_attr.cap.max_recv_wr = 4;
    qp_attr.cap.max_send_sge = 1;
    qp_attr.cap.max_recv_sge = 1;
    qp_attr.qp_type = IBV_QPT_RC;
    if (rdma_create_qp(c->id, c->pd, &qp_attr)) die("rdma_create_qp");

    struct ibv_sge flag_sge = { .addr=(uintptr_t)flag, .length=sizeof(uint32_t), .lkey=c->flag_mr->lkey };
    struct ibv_recv_wr flag_wr;
    memset(&flag_wr, 0, sizeof(flag_wr));
    flag_wr.wr_id = WR_ID_FLAG;
    flag_wr.sg_list = &flag_sge;
    flag_wr.num_sge = 1;
    struct ibv_recv_wr *bad;
    if (ibv_post_recv(c->id->qp, &flag_wr, &bad)) die("ibv_post_recv flag");

    /* 5. Accept, sending MR info in private data */
    struct mr_info mi;
    mi.addr = (uint64_t)(uintptr_t)c->mr->addr;
    mi.rkey = c->mr->rkey;
    mi.size = (uint32_t)c->mr->length;
    struct rdma_conn_param cp;
    memset(&cp, 0, sizeof(cp));
    cp.private_data = &mi;
    cp.private_data_len = sizeof(mi);
    cp.responder_resources = 1;
    cp.initiator_depth = 1;
    if (rdma_accept(c->id, &cp)) die("rdma_accept");
    if (await_event(c->ec, RDMA_CM_EVENT_ESTABLISHED, NULL, NULL)) return 4;
    printf("[server] connection established; awaiting RDMA writes + done marker\n");

    /* 6. Poll CQ for the done recv */
    int got_done = 0;
    double t_first = 0, t_done = 0;
    struct timespec tspec;
    clock_gettime(CLOCK_MONOTONIC, &tspec);
    t_first = tspec.tv_sec + tspec.tv_nsec/1e9;
    while (!got_done) {
        struct ibv_wc wc;
        int n = ibv_poll_cq(c->cq, 1, &wc);
        if (n < 0) die("ibv_poll_cq");
        if (n == 1) {
            if (wc.status != IBV_WC_SUCCESS) {
                fprintf(stderr, "server WC error: status %s wr_id=0x%lx\n",
                        ibv_wc_status_str(wc.status), wc.wr_id);
                return 5;
            }
            if (wc.wr_id == WR_ID_FLAG) {
                got_done = 1;
                clock_gettime(CLOCK_MONOTONIC, &tspec);
                t_done = tspec.tv_sec + tspec.tv_nsec/1e9;
                printf("[server] done marker received: flag=0x%x\n", *flag);
            }
        }
    }
    double rdma_window = t_done - t_first;

    /* 7. cudaMemcpyAsync H2D pinned -> device */
    double c0 = now_s();
    cudaError_t ce = cudaMemcpyAsync(c->d_dst, c->pinned, c->size, cudaMemcpyHostToDevice, 0);
    if (ce != cudaSuccess) { fprintf(stderr, "cudaMemcpyAsync H2D: %s\n", cudaGetErrorString(ce)); return 6; }
    cudaDeviceSynchronize();
    double c1 = now_s();
    double h2d_s = c1 - c0;

    /* 8. Verify: D2H copy back + checksum */
    uint8_t *host_back = malloc(c->size);
    ce = cudaMemcpy(host_back, c->d_dst, c->size, cudaMemcpyDeviceToHost);
    if (ce != cudaSuccess) { fprintf(stderr, "cudaMemcpy D2H: %s\n", cudaGetErrorString(ce)); return 7; }

    /* Expected pattern: byte i = (i & 0xFF) ^ 0xA5 (set by client) */
    uint8_t *expected = malloc(c->size);
    for (int i = 0; i < c->size; i++) expected[i] = (uint8_t)((i & 0xFF) ^ 0xA5);

    uint32_t csum_pinned = checksum32((uint8_t *)c->pinned, c->size);
    uint32_t csum_gpu    = checksum32(host_back, c->size);
    uint32_t csum_exp    = checksum32(expected, c->size);
    int ok = (csum_pinned == csum_exp) && (csum_gpu == csum_exp) &&
             (memcmp(host_back, expected, c->size) == 0);

    double rdma_gbps = (c->size * 8.0) / (rdma_window * 1e9);
    double h2d_gbps  = (c->size * 8.0) / (h2d_s * 1e9);

    printf("\n========== IWARP_GPU_SERVER_RESULT ==========\n");
    printf("transfer_bytes       = %d\n", c->size);
    printf("rdma_window_s        = %.6f\n", rdma_window);
    printf("rdma_write_Gbps      = %.3f   (into pinned host MR)\n", rdma_gbps);
    printf("h2d_copy_s           = %.6f\n", h2d_s);
    printf("h2d_copy_Gbps        = %.3f   (pinned host -> GPU VRAM)\n", h2d_gbps);
    printf("checksum_pinned      = 0x%08x\n", csum_pinned);
    printf("checksum_gpu         = 0x%08x\n", csum_gpu);
    printf("checksum_expected    = 0x%08x\n", csum_exp);
    printf("byte_match           = %s\n", memcmp(host_back, expected, c->size) == 0 ? "YES" : "NO");
    printf("RESULT               = %s\n", ok ? "PASS" : "FAIL");
    printf("NOTE: This is NOT GPUDirect RDMA / NOT zero-copy to VRAM.\n");
    printf("      siw does software TCP RDMA into host pinned memory;\n");
    printf("      GPU access requires cudaMemcpyAsync.\n");
    printf("=============================================\n");

    /* teardown */
    rdma_disconnect(c->id);
    await_event(c->ec, RDMA_CM_EVENT_DISCONNECTED, NULL, NULL);
    free(host_back); free(expected); free(flag);
    ibv_dereg_mr(c->mr); ibv_dereg_mr(c->flag_mr);
    cudaFree(c->d_dst); cudaFree(c->d_scratch); cudaFreeHost(c->pinned);
    return ok ? 0 : 10;
}

/* ---------- CLIENT ---------- */

static int run_client(struct ctx *c) {
    printf("[client] bind=%s dst=%s port=%d size=%d dev=%s\n",
           c->bind_addr, c->bind_addr, c->port, c->size, c->dev);
    (void)c->bind_addr;
    char *dst = (char *)c->bind_addr;  /* reused; see main */

    /* source buffer with known pattern */
    uint8_t *src = malloc(c->size);
    for (int i = 0; i < c->size; i++) src[i] = (uint8_t)((i & 0xFF) ^ 0xA5);

    c->ec = rdma_create_event_channel();
    if (!c->ec) die("rdma_create_event_channel");
    if (rdma_create_id(c->ec, &c->id, NULL, RDMA_PS_TCP)) die("rdma_create_id");

    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons(c->port);
    inet_pton(AF_INET, dst, &sin.sin_addr);

    if (rdma_resolve_addr(c->id, NULL, (struct sockaddr *)&sin, 2000)) die("rdma_resolve_addr");
    if (await_event(c->ec, RDMA_CM_EVENT_ADDR_RESOLVED, NULL, NULL)) return 3;
    if (rdma_resolve_route(c->id, 2000)) die("rdma_resolve_route");
    if (await_event(c->ec, RDMA_CM_EVENT_ROUTE_RESOLVED, NULL, NULL)) return 4;

    open_dev_and_pd(c);
    c->mr = ibv_reg_mr(c->pd, src, c->size, IBV_ACCESS_LOCAL_WRITE);
    if (!c->mr) die("ibv_reg_mr src");

    struct ibv_qp_init_attr qp_attr;
    memset(&qp_attr, 0, sizeof(qp_attr));
    qp_attr.send_cq = c->cq;
    qp_attr.recv_cq = c->cq;
    qp_attr.cap.max_send_wr = MAX_WR + 4;
    qp_attr.cap.max_recv_wr = 4;
    qp_attr.cap.max_send_sge = 1;
    qp_attr.cap.max_recv_sge = 1;
    qp_attr.qp_type = IBV_QPT_RC;
    if (rdma_create_qp(c->id, c->pd, &qp_attr)) die("rdma_create_qp");

    struct rdma_conn_param cp;
    memset(&cp, 0, sizeof(cp));
    cp.responder_resources = 1;
    cp.initiator_depth = 1;
    if (rdma_connect(c->id, &cp)) die("rdma_connect");

    struct rdma_cm_event *ev = NULL;
    if (await_event(c->ec, RDMA_CM_EVENT_ESTABLISHED, NULL, &ev)) return 5;
    struct mr_info mi;
    memset(&mi, 0, sizeof(mi));
    if (ev->param.conn.private_data_len >= (int)sizeof(mi)) {
        memcpy(&mi, ev->param.conn.private_data, sizeof(mi));
    } else {
        fprintf(stderr, "no MR private data from server (len=%d)\n",
                ev->param.conn.private_data_len);
        rdma_ack_cm_event(ev);
        return 6;
    }
    rdma_ack_cm_event(ev);
    printf("[client] server MR addr=0x%lx rkey=0x%x size=%u\n",
           (unsigned long)mi.addr, mi.rkey, mi.size);

    /* RDMA WRITE loop: split into CHUNK-byte WRs to stay under siw/veth limit */
    int n_wr = (c->size + CHUNK - 1) / CHUNK;
    double t0 = now_s();

    int posted = 0, completed = 0;
    int wr_idx = 0;
    struct ibv_send_wr wrs[MAX_WR];
    struct ibv_sge sges[MAX_WR];
    while (completed < n_wr) {
        /* post up to MAX_WR outstanding */
        while (posted - completed < MAX_WR && posted < n_wr) {
            int off = posted * CHUNK;
            int len = (off + CHUNK <= c->size) ? CHUNK : (c->size - off);
            sges[wr_idx].addr   = (uintptr_t)(src + off);
            sges[wr_idx].length = len;
            sges[wr_idx].lkey   = c->mr->lkey;
            memset(&wrs[wr_idx], 0, sizeof(wrs[wr_idx]));
            wrs[wr_idx].wr_id      = (uint64_t)posted;
            wrs[wr_idx].sg_list    = &sges[wr_idx];
            wrs[wr_idx].num_sge    = 1;
            wrs[wr_idx].opcode     = IBV_WR_RDMA_WRITE;
            wrs[wr_idx].send_flags = IBV_SEND_SIGNALED;
            wrs[wr_idx].wr.rdma.remote_addr = mi.addr + off;
            wrs[wr_idx].wr.rdma.rkey        = mi.rkey;
            struct ibv_send_wr *bad;
            if (ibv_post_send(c->id->qp, &wrs[wr_idx], &bad)) {
                fprintf(stderr, "ibv_post_send failed at wr %d: %s\n",
                        posted, strerror(errno));
                return 7;
            }
            posted++;
            wr_idx = (wr_idx + 1) % MAX_WR;
        }
        /* poll completions */
        struct ibv_wc wc;
        int n = ibv_poll_cq(c->cq, 1, &wc);
        if (n < 0) die("ibv_poll_cq client");
        if (n == 1) {
            if (wc.status != IBV_WC_SUCCESS) {
                fprintf(stderr, "client WC error: status %s wr_id=0x%lx\n",
                        ibv_wc_status_str(wc.status), wc.wr_id);
                return 8;
            }
            completed++;
        }
    }
    double t1 = now_s();
    double wr_s = t1 - t0;
    double wr_gbps = (c->size * 8.0) / (wr_s * 1e9);

    /* Send DONE marker */
    uint32_t *done = malloc(sizeof(uint32_t));
    *done = DONE_MARKER;
    struct ibv_mr *done_mr = ibv_reg_mr(c->pd, done, sizeof(uint32_t),
                                        IBV_ACCESS_LOCAL_WRITE);
    struct ibv_sge ds = { .addr=(uintptr_t)done, .length=sizeof(uint32_t), .lkey=done_mr->lkey };
    struct ibv_send_wr dw;
    memset(&dw, 0, sizeof(dw));
    dw.wr_id      = WR_ID_DONE;
    dw.sg_list    = &ds;
    dw.num_sge    = 1;
    dw.opcode     = IBV_WR_SEND;
    dw.send_flags = IBV_SEND_SIGNALED;
    struct ibv_send_wr *bad_s;
    if (ibv_post_send(c->id->qp, &dw, &bad_s)) die("ibv_post_send done");
    /* poll done completion */
    for (;;) {
        struct ibv_wc wc;
        int n = ibv_poll_cq(c->cq, 1, &wc);
        if (n == 1) {
            if (wc.status != IBV_WC_SUCCESS) {
                fprintf(stderr, "client done WC error: %s\n", ibv_wc_status_str(wc.status));
                break;
            }
            if (wc.wr_id == WR_ID_DONE) break;
        }
    }

    printf("\n========== IWARP_GPU_CLIENT_RESULT ==========\n");
    printf("transfer_bytes   = %d (in %d WRs of <= %d bytes)\n", c->size, n_wr, CHUNK);
    printf("rdma_write_s     = %.6f\n", wr_s);
    printf("rdma_write_Gbps  = %.3f  (host->host over siw iWARP)\n", wr_gbps);
    printf("DONE marker sent = 0x%x\n", *done);
    printf("==============================================\n");

    rdma_disconnect(c->id);
    await_event(c->ec, RDMA_CM_EVENT_DISCONNECTED, NULL, NULL);
    ibv_dereg_mr(c->mr); ibv_dereg_mr(done_mr);
    free(src); free(done);
    return 0;
}

/* ---------- main ---------- */

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr,
            "usage: %s <server|client> [-d dev] [-b bind] [-a dst] [-p port] [-s size]\n",
            argv[0]);
        return 2;
    }
    const char *mode = argv[1];
    struct ctx c;
    memset(&c, 0, sizeof(c));
    c.dev = NULL; c.bind_addr = NULL; c.port = 9400; c.size = 1048576;
    char *dst = NULL;

    optind = 2;
    int o;
    while ((o = getopt(argc, argv, "d:b:a:p:s:")) != -1) {
        switch (o) {
            case 'd': c.dev = optarg; break;
            case 'b': c.bind_addr = optarg; break;
            case 'a': dst = optarg; break;
            case 'p': c.port = atoi(optarg); break;
            case 's': c.size = atoi(optarg); break;
            default: return 2;
        }
    }
    if (!c.bind_addr) c.bind_addr = "10.0.0.2";
    if (!dst) dst = "10.0.0.2";

    if (!strcmp(mode, "server")) {
        return run_server(&c);
    } else if (!strcmp(mode, "client")) {
        c.bind_addr = dst;  /* client connects to dst */
        return run_client(&c);
    }
    fprintf(stderr, "unknown mode %s\n", mode);
    return 2;
}
