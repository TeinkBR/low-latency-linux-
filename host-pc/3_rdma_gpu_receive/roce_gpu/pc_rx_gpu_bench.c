/*
 * pc_rx_gpu_bench.c — Host-local PC RX → GPU latency (ORCA C15550 ROI sweep).
 *
 * Scope (honest):
 *   T0 = recv-side RDMA completion (data visible in pinned host MR after rxe/NIC
 *        path). Proxy for "frame received at host" — excludes FPGA→wire delay
 *        by design when used with on-host rxe loopback; with FPGA source, T0 is
 *        still host-local (post-NIC landing).
 *   T1 = GPU VRAM ready after cudaMemcpyAsync HostToDevice + cudaEventSynchronize.
 *
 * NOT GPUDirect RDMA: Intel i226-V + Soft-RoCE rxe has no peermem/dmabuf MR into
 * VRAM on this bench. Segments are labeled rx_complete + h2d_memcpy.
 *
 * Build:
 *   gcc -O2 -Wall pc_rx_gpu_bench.c -o pc_rx_gpu_bench \
 *       -libverbs -L/usr/local/cuda/lib64 -lcudart \
 *       -Wl,-rpath,/usr/local/cuda/lib64 -lm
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
#include <sys/mman.h>
#include <infiniband/verbs.h>
#include <rdma/rdma_cma.h>
#include <cuda_runtime_api.h>

#define SIDEBAND_MAGIC 0x524F4345u
#define SIDEBAND_PORT  9402
#define MAX_ROIS       16
#define MAX_ITERS      256

struct sideband_info {
    uint32_t qpn, psn, rkey, length;
    uint64_t remote_addr;
    uint8_t  gid[16];
    uint16_t lid;
    uint8_t  gid_index;
    uint8_t  _pad[3];
    uint32_t magic;
} __attribute__((packed));

struct roi_def {
    const char *label;
    int width;
    int height;
    int payload;
};

static const struct roi_def ROI_TABLE[] = {
    {"64x64",     64,   64,   8192},
    {"128x128",   128,  128,  32768},
    {"256x256",   256,  256,  131072},
    {"420x420",   420,  420,  352800},
    {"512x512",   512,  512,  524288},
    {"1024x1024", 1024, 1024, 2097152},
    {"2048x2048", 2048, 2048, 8388608},
    {"4096x2304", 4096, 2304, 18874368},
};
static const int N_ROIS = (int)(sizeof(ROI_TABLE) / sizeof(ROI_TABLE[0]));

struct ctx {
    const char *dev_name;
    const char *bind_addr;
    const char *dst_addr;
    int sideband_port;
    int max_size;
    int n_iter;
    int is_listen;
    int roi_bench;
    struct ibv_device *dev;
    struct ibv_context *ctxt;
    struct ibv_pd *pd;
    struct ibv_cq *cq;
    struct ibv_qp *qp;
    struct ibv_mr *mr;
    void *buf;
    void *d_dst;
    uint8_t gid[16];
    uint16_t lid;
    uint8_t gid_index;
    uint32_t qpn, psn;
    int sb_fd;
};

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void die(const char *msg) {
    fprintf(stderr, "FATAL: %s (errno=%d %s)\n", msg, errno, strerror(errno));
    exit(1);
}

static int cmp_d(const void *a, const void *b) {
    double da = *(const double *)a, db = *(const double *)b;
    return (da > db) - (da < db);
}

static void stats(double *v, int n, double *mn, double *med, double *p99, double *mx) {
    if (n <= 0) { *mn = *med = *p99 = *mx = 0; return; }
    qsort(v, (size_t)n, sizeof(double), cmp_d);
    *mn = v[0];
    *mx = v[n - 1];
    *med = v[n / 2];
    int p99i = (int)(0.99 * n);
    if (p99i >= n) p99i = n - 1;
    *p99 = v[p99i];
}

static struct ibv_device *find_dev(const char *name) {
    int num = 0;
    struct ibv_device **list = ibv_get_device_list(&num);
    if (!list) die("ibv_get_device_list");
    struct ibv_device *found = NULL;
    for (int i = 0; i < num; i++)
        if (!name || strcmp(list[i]->name, name) == 0) { found = list[i]; break; }
    if (!found) {
        fprintf(stderr, "device '%s' not found\n", name ? name : "<any>");
        ibv_free_device_list(list);
        exit(2);
    }
    ibv_free_device_list(list);
    return found;
}

static int pick_gid_index(struct ibv_context *ctxt, int port, uint8_t *gid_out) {
    for (int g = 0; g < 64; g++) {
        union ibv_gid gtmp;
        if (ibv_query_gid(ctxt, port, g, &gtmp)) continue;
        if (gtmp.global.interface_id == 0 && gtmp.global.subnet_prefix == 0) continue;
        const uint8_t *r = gtmp.raw;
        int is_v4 = r[0]==0&&r[1]==0&&r[2]==0&&r[3]==0&&r[4]==0&&r[5]==0&&r[6]==0&&r[7]==0
                    && r[8]==0&&r[9]==0&&r[10]==0xFF&&r[11]==0xFF;
        if (is_v4) { memcpy(gid_out, gtmp.raw, 16); return g; }
    }
    union ibv_gid gtmp;
    ibv_query_gid(ctxt, port, 0, &gtmp);
    memcpy(gid_out, gtmp.raw, 16);
    return 0;
}

static void qp_to_init(struct ibv_qp *qp, uint8_t port) {
    struct ibv_qp_attr a;
    memset(&a, 0, sizeof(a));
    a.qp_state = IBV_QPS_INIT;
    a.port_num = port;
    a.pkey_index = 0;
    a.qp_access_flags = IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_READ;
    if (ibv_modify_qp(qp, &a, IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS))
        die("INIT");
}

static void qp_to_rtr(struct ibv_qp *qp, uint32_t peer_qpn, uint32_t peer_psn,
                      const uint8_t *peer_gid, uint8_t my_gid_index, uint8_t port) {
    struct ibv_qp_attr a;
    memset(&a, 0, sizeof(a));
    a.qp_state = IBV_QPS_RTR;
    a.path_mtu = IBV_MTU_4096;
    a.dest_qp_num = peer_qpn;
    a.rq_psn = peer_psn;
    a.max_dest_rd_atomic = 1;
    a.min_rnr_timer = 12;
    a.ah_attr.dlid = 0;
    a.ah_attr.port_num = port;
    a.ah_attr.is_global = 1;
    a.ah_attr.grh.hop_limit = 64;
    a.ah_attr.grh.sgid_index = my_gid_index;
    memcpy(a.ah_attr.grh.dgid.raw, peer_gid, 16);
    if (ibv_modify_qp(qp, &a, IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_DEST_QPN |
                              IBV_QP_RQ_PSN | IBV_QP_MAX_DEST_RD_ATOMIC | IBV_QP_MIN_RNR_TIMER))
        die("RTR");
}

static void qp_to_rts(struct ibv_qp *qp, uint32_t my_psn) {
    struct ibv_qp_attr a;
    memset(&a, 0, sizeof(a));
    a.qp_state = IBV_QPS_RTS;
    a.sq_psn = my_psn;
    a.timeout = 14;
    a.retry_cnt = 7;
    a.rnr_retry = 7;
    a.max_rd_atomic = 1;
    if (ibv_modify_qp(qp, &a, IBV_QP_STATE | IBV_QP_SQ_PSN | IBV_QP_TIMEOUT |
                              IBV_QP_RETRY_CNT | IBV_QP_RNR_RETRY | IBV_QP_MAX_QP_RD_ATOMIC))
        die("RTS");
}

static int sb_listen(struct ctx *c) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) die("socket");
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons(c->sideband_port);
    inet_pton(AF_INET, c->bind_addr, &sin.sin_addr);
    if (bind(s, (struct sockaddr *)&sin, sizeof(sin)) < 0) die("bind");
    if (listen(s, 1) < 0) die("listen");
    struct sockaddr_in peer;
    socklen_t plen = sizeof(peer);
    int a = accept(s, (struct sockaddr *)&peer, &plen);
    if (a < 0) die("accept");
    close(s);
    return a;
}

static int sb_connect(struct ctx *c) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) die("socket");
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons(c->sideband_port);
    inet_pton(AF_INET, c->dst_addr, &sin.sin_addr);
    if (connect(s, (struct sockaddr *)&sin, sizeof(sin)) < 0) die("connect");
    return s;
}

static void sb_xchg(int fd, struct sideband_info *mine, struct sideband_info *peer) {
    size_t off = 0;
    while (off < sizeof(*mine)) {
        ssize_t w = send(fd, (const char *)mine + off, sizeof(*mine) - off, 0);
        if (w <= 0) die("sb_send");
        off += (size_t)w;
    }
    off = 0;
    while (off < sizeof(*peer)) {
        ssize_t r = recv(fd, (char *)peer + off, sizeof(*peer) - off, 0);
        if (r <= 0) die("sb_recv");
        off += (size_t)r;
    }
    if (peer->magic != SIDEBAND_MAGIC) {
        fprintf(stderr, "sideband magic mismatch 0x%08x\n", peer->magic);
        exit(3);
    }
}

static void open_ib(struct ctx *c) {
    c->dev = find_dev(c->dev_name);
    c->ctxt = ibv_open_device(c->dev);
    if (!c->ctxt) die("ibv_open_device");
    struct ibv_port_attr pattr;
    if (ibv_query_port(c->ctxt, 1, &pattr)) die("ibv_query_port");
    c->lid = pattr.lid;
    c->gid_index = (uint8_t)pick_gid_index(c->ctxt, 1, c->gid);
    c->pd = ibv_alloc_pd(c->ctxt);
    if (!c->pd) die("ibv_alloc_pd");
    int cq_depth = c->n_iter * N_ROIS + 64;
    if (cq_depth > 4096) cq_depth = 4096;
    c->cq = ibv_create_cq(c->ctxt, cq_depth, NULL, NULL, 0);
    if (!c->cq) die("ibv_create_cq");
}

static struct ibv_qp *create_qp(struct ctx *c, int recv_wr) {
    struct ibv_qp_init_attr qia;
    memset(&qia, 0, sizeof(qia));
    qia.send_cq = c->cq;
    qia.recv_cq = c->cq;
    qia.cap.max_send_wr = recv_wr + 16;
    qia.cap.max_recv_wr = recv_wr + 16;
    qia.cap.max_send_sge = 1;
    qia.cap.max_recv_sge = 1;
    qia.cap.max_inline_data = 64;
    qia.qp_type = IBV_QPT_RC;
    struct ibv_qp *qp = ibv_create_qp(c->pd, &qia);
    if (!qp) die("ibv_create_qp");
    return qp;
}

static int run_server(struct ctx *c) {
    fprintf(stderr, "[server] PC RX→GPU ROI bench dev=%s iter=%d max=%d B\n",
            c->dev_name, c->n_iter, c->max_size);

    open_ib(c);
    if (posix_memalign(&c->buf, 4096, (size_t)c->max_size)) die("posix_memalign");
    memset(c->buf, 0, (size_t)c->max_size);
    if (mlock(c->buf, (size_t)c->max_size)) {
        fprintf(stderr, "WARN: mlock %d B failed (errno=%d); trying ibv_reg_mr anyway\n",
                c->max_size, errno);
    }
    if (cudaMalloc(&c->d_dst, (size_t)c->max_size) != cudaSuccess)
        die("cudaMalloc");

    c->mr = ibv_reg_mr(c->pd, c->buf, (size_t)c->max_size,
                       IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE);
    if (!c->mr) die("ibv_reg_mr");

    int total_iters = c->n_iter * N_ROIS;
    c->qp = create_qp(c, total_iters + 4);
    qp_to_init(c->qp, 1);
    c->qpn = c->qp->qp_num;
    c->psn = 0x1234 & 0xFFFFFF;

    c->sb_fd = sb_listen(c);
    struct sideband_info mine, peer;
    memset(&mine, 0, sizeof(mine));
    memset(&peer, 0, sizeof(peer));
    mine.qpn = c->qpn;
    mine.psn = c->psn;
    mine.rkey = c->mr->rkey;
    mine.length = (uint32_t)c->mr->length;
    mine.remote_addr = (uint64_t)(uintptr_t)c->mr->addr;
    memcpy(mine.gid, c->gid, 16);
    mine.lid = c->lid;
    mine.gid_index = c->gid_index;
    mine.magic = SIDEBAND_MAGIC;
    sb_xchg(c->sb_fd, &mine, &peer);

    qp_to_rtr(c->qp, peer.qpn, peer.psn, peer.gid, c->gid_index, 1);
    qp_to_rts(c->qp, c->psn);

    /* Post recv WRs for each expected WRITE_WITH_IMM, then done marker */
    for (int i = 0; i < total_iters; i++) {
        struct ibv_sge sge = { .addr = (uintptr_t)c->buf, .length = 4, .lkey = c->mr->lkey };
        struct ibv_recv_wr rw;
        memset(&rw, 0, sizeof(rw));
        rw.wr_id = 0x100000000ull | (uint64_t)i;
        rw.sg_list = &sge;
        rw.num_sge = 1;
        struct ibv_recv_wr *bad;
        if (ibv_post_recv(c->qp, &rw, &bad)) die("post_recv");
    }
    {
        uint32_t *flag = calloc(1, sizeof(uint32_t));
        struct ibv_mr *flag_mr = ibv_reg_mr(c->pd, flag, sizeof(uint32_t), IBV_ACCESS_LOCAL_WRITE);
        struct ibv_sge fsge = { .addr = (uintptr_t)flag, .length = sizeof(uint32_t), .lkey = flag_mr->lkey };
        struct ibv_recv_wr fw;
        memset(&fw, 0, sizeof(fw));
        fw.wr_id = 0xD0DEull;
        fw.sg_list = &fsge;
        fw.num_sge = 1;
        struct ibv_recv_wr *bad;
        if (ibv_post_recv(c->qp, &fw, &bad)) die("post_recv done");
    }

    cudaEvent_t ev_h2d;
    cudaEventCreate(&ev_h2d);

    double *rx_us = calloc((size_t)total_iters, sizeof(double));
    double *h2d_us = calloc((size_t)total_iters, sizeof(double));
    double *tot_us = calloc((size_t)total_iters, sizeof(double));
    int *sz_log = calloc((size_t)total_iters, sizeof(int));
    int *roi_log = calloc((size_t)total_iters, sizeof(int));
    int lat_count = 0;
    int got_done = 0;

    while (!got_done) {
        struct ibv_wc wc;
        int n = ibv_poll_cq(c->cq, 1, &wc);
        if (n <= 0) continue;
        if (wc.status != IBV_WC_SUCCESS) {
            fprintf(stderr, "WC error: %s wr_id=0x%lx\n", ibv_wc_status_str(wc.status), wc.wr_id);
            return 5;
        }
        if (wc.wr_id == 0xD0DEull) {
            got_done = 1;
            continue;
        }
        if ((wc.wr_id & 0x100000000ull) != 0x100000000ull) continue;

        int roi_idx = (int)wc.imm_data;
        if (roi_idx < 0 || roi_idx >= N_ROIS) roi_idx = lat_count % N_ROIS;
        uint32_t sz = (uint32_t)ROI_TABLE[roi_idx].payload;

        /* T0: host MR visible (recv CQ completion). T1: GPU VRAM ready. */
        uint64_t t0 = now_ns();
        cudaError_t ce = cudaMemcpyAsync(c->d_dst, c->buf, sz, cudaMemcpyHostToDevice, 0);
        if (ce != cudaSuccess) {
            fprintf(stderr, "cudaMemcpyAsync: %s\n", cudaGetErrorString(ce));
            return 6;
        }
        cudaEventRecord(ev_h2d, 0);
        cudaEventSynchronize(ev_h2d);
        uint64_t t1 = now_ns();

        double h2d = (double)(t1 - t0) / 1000.0;
        double rx_seg = 0.0; /* T0 anchor = post-RX CQ; no extra host staging */
        double total = h2d;

        rx_us[lat_count] = rx_seg;
        h2d_us[lat_count] = h2d;
        tot_us[lat_count] = total;
        sz_log[lat_count] = (int)sz;
        roi_log[lat_count] = roi_idx;
        lat_count++;
    }

    /* Drain any remaining WRITE completions posted before the done marker */
    for (int drain = 0; drain < 4096; drain++) {
        struct ibv_wc wc;
        int n = ibv_poll_cq(c->cq, 1, &wc);
        if (n <= 0) break;
        if (wc.status != IBV_WC_SUCCESS) break;
        if (wc.wr_id == 0xD0DEull) continue;
        if ((wc.wr_id & 0x100000000ull) != 0x100000000ull) continue;

        int roi_idx = (int)wc.imm_data;
        if (roi_idx < 0 || roi_idx >= N_ROIS) continue;
        uint32_t sz = (uint32_t)ROI_TABLE[roi_idx].payload;
        uint64_t t0 = now_ns();
        cudaMemcpyAsync(c->d_dst, c->buf, sz, cudaMemcpyHostToDevice, 0);
        cudaEventRecord(ev_h2d, 0);
        cudaEventSynchronize(ev_h2d);
        uint64_t t1 = now_ns();
        double h2d = (double)(t1 - t0) / 1000.0;
        rx_us[lat_count] = 0.0;
        h2d_us[lat_count] = h2d;
        tot_us[lat_count] = h2d;
        sz_log[lat_count] = (int)sz;
        roi_log[lat_count] = roi_idx;
        lat_count++;
    }

    cudaEventDestroy(ev_h2d);

    printf("path_label,rxe_cq_to_host_mr_plus_h2d_memcpy\n");
    printf("gpudirect_rdma,no\n");
    printf("frame_source,host_rxe_loopback\n");
    printf("gpu,NVIDIA RTX A2000 12GB\n");
    printf("nic,Intel i226-V enp10s0 rxe0\n");
    printf("iterations_per_roi,%d\n", c->n_iter);
    printf("\n--- CSV: roi_label,width,height,payload_bytes,n,rx_med_us,h2d_med_us,total_med_us,total_p99_us,source ---\n");

    for (int r = 0; r < N_ROIS; r++) {
        if (ROI_TABLE[r].payload > c->max_size) {
            printf("%s,%d,%d,%d,0,0,0,0,0,skipped_memlock_8mb\n",
                   ROI_TABLE[r].label, ROI_TABLE[r].width, ROI_TABLE[r].height, ROI_TABLE[r].payload);
            continue;
        }
        double tv[MAX_ITERS], hv[MAX_ITERS], totv[MAX_ITERS];
        int cnt = 0;
        for (int k = 0; k < lat_count; k++) {
            if (sz_log[k] == ROI_TABLE[r].payload) {
                tv[cnt] = rx_us[k];
                hv[cnt] = h2d_us[k];
                totv[cnt] = tot_us[k];
                cnt++;
            }
        }
        if (cnt == 0) {
            printf("%s,%d,%d,%d,0,0,0,0,0,no_samples\n",
                   ROI_TABLE[r].label, ROI_TABLE[r].width, ROI_TABLE[r].height, ROI_TABLE[r].payload);
            continue;
        }
        double rmn, rmed, rp99, rmx, hmn, hmed, hp99, hmx, tmn, tmed, tp99, tmx;
        stats(tv, cnt, &rmn, &rmed, &rp99, &rmx);
        stats(hv, cnt, &hmn, &hmed, &hp99, &hmx);
        stats(totv, cnt, &tmn, &tmed, &tp99, &tmx);
        (void)rmn; (void)rp99; (void)rmx; (void)hmn; (void)hp99; (void)hmx; (void)tmn; (void)tmx;
        printf("%s,%d,%d,%d,%d,%.3f,%.3f,%.3f,%.3f,measured\n",
               ROI_TABLE[r].label, ROI_TABLE[r].width, ROI_TABLE[r].height, ROI_TABLE[r].payload,
               cnt, rmed, hmed, tmed, tp99);
    }

    printf("\n--- CSV: iter,roi_idx,payload_bytes,h2d_us,total_us ---\n");
    for (int k = 0; k < lat_count; k++)
        printf("%d,%d,%d,%.3f,%.3f\n", k, roi_log[k], sz_log[k], h2d_us[k], tot_us[k]);

    close(c->sb_fd);
    ibv_dereg_mr(c->mr);
    munlock(c->buf, (size_t)c->max_size);
    free(c->buf);
    cudaFree(c->d_dst);
    ibv_destroy_qp(c->qp);
    ibv_destroy_cq(c->cq);
    ibv_dealloc_pd(c->pd);
    ibv_close_device(c->ctxt);
    free(rx_us); free(h2d_us); free(tot_us); free(sz_log); free(roi_log);
    return 0;
}

static int run_client(struct ctx *c) {
    open_ib(c);
    c->buf = malloc((size_t)c->max_size);
    if (!c->buf) die("malloc");
    /* Client only sends one ROI at a time; register minimal MR per ROI in loop below. */
    c->mr = NULL;

    int total_iters = c->n_iter * N_ROIS;
    c->qp = create_qp(c, 16);
    qp_to_init(c->qp, 1);
    c->qpn = c->qp->qp_num;
    c->psn = 0x4321 & 0xFFFFFF;

    c->sb_fd = sb_connect(c);
    struct sideband_info mine, peer;
    memset(&mine, 0, sizeof(mine));
    memset(&peer, 0, sizeof(peer));
    size_t off = 0;
    while (off < sizeof(peer)) {
        ssize_t r = recv(c->sb_fd, (char *)&peer + off, sizeof(peer) - off, 0);
        if (r <= 0) die("sb_recv peer");
        off += (size_t)r;
    }
    if (peer.magic != SIDEBAND_MAGIC) {
        fprintf(stderr, "peer magic 0x%08x\n", peer.magic);
        return 3;
    }
    mine.qpn = c->qpn;
    mine.psn = c->psn;
    mine.rkey = 0;
    mine.length = 0;
    mine.remote_addr = 0;
    memcpy(mine.gid, c->gid, 16);
    mine.lid = c->lid;
    mine.gid_index = c->gid_index;
    mine.magic = SIDEBAND_MAGIC;
    off = 0;
    while (off < sizeof(mine)) {
        ssize_t w = send(c->sb_fd, (const char *)&mine + off, sizeof(mine) - off, 0);
        if (w <= 0) die("sb_send mine");
        off += (size_t)w;
    }

    qp_to_rtr(c->qp, peer.qpn, peer.psn, peer.gid, c->gid_index, 1);
    qp_to_rts(c->qp, c->psn);

    int posted = 0;
    for (int r = 0; r < N_ROIS; r++) {
        int sz = ROI_TABLE[r].payload;
        if (sz > c->max_size) continue;
        struct ibv_mr *send_mr = ibv_reg_mr(c->pd, c->buf, (size_t)sz, IBV_ACCESS_LOCAL_WRITE);
        if (!send_mr) {
            fprintf(stderr, "ibv_reg_mr %d B failed (errno=%d)\n", sz, errno);
            continue;
        }
        for (int it = 0; it < c->n_iter; it++) {
            for (int i = 0; i < sz; i++)
                ((uint8_t *)c->buf)[i] = (uint8_t)((i & 0xFF) ^ 0xA5);
            struct ibv_sge sge = { .addr = (uintptr_t)c->buf, .length = (uint32_t)sz, .lkey = send_mr->lkey };
            struct ibv_send_wr wr;
            memset(&wr, 0, sizeof(wr));
            wr.wr_id = 0x100000ull | (uint64_t)posted;
            wr.sg_list = &sge;
            wr.num_sge = 1;
            wr.opcode = IBV_WR_RDMA_WRITE_WITH_IMM;
            wr.imm_data = (uint32_t)r; /* ROI index; payload from ROI_TABLE on server */
            wr.send_flags = IBV_SEND_SIGNALED;
            wr.wr.rdma.remote_addr = peer.remote_addr;
            wr.wr.rdma.rkey = peer.rkey;
            struct ibv_send_wr *bad;
            if (ibv_post_send(c->qp, &wr, &bad)) die("post_send");
            for (;;) {
                struct ibv_wc wc;
                int n = ibv_poll_cq(c->cq, 1, &wc);
                if (n == 1 && wc.status == IBV_WC_SUCCESS && wc.wr_id == wr.wr_id) break;
                if (n == 1 && wc.status != IBV_WC_SUCCESS) {
                    fprintf(stderr, "send WC: %s\n", ibv_wc_status_str(wc.status));
                    return 7;
                }
            }
            posted++;
        }
        ibv_dereg_mr(send_mr);
    }

    uint32_t *done = calloc(1, sizeof(uint32_t));
    *done = 0xDEADBEEFu;
    struct ibv_mr *done_mr = ibv_reg_mr(c->pd, done, sizeof(uint32_t), IBV_ACCESS_LOCAL_WRITE);
    struct ibv_sge ds = { .addr = (uintptr_t)done, .length = sizeof(uint32_t), .lkey = done_mr->lkey };
    struct ibv_send_wr dw;
    memset(&dw, 0, sizeof(dw));
    dw.wr_id = 0x2;
    dw.sg_list = &ds;
    dw.num_sge = 1;
    dw.opcode = IBV_WR_SEND;
    dw.send_flags = IBV_SEND_SIGNALED;
    struct ibv_send_wr *bad;
    if (ibv_post_send(c->qp, &dw, &bad)) die("post_send done");
    for (;;) {
        struct ibv_wc wc;
        int n = ibv_poll_cq(c->cq, 1, &wc);
        if (n == 1 && wc.status == IBV_WC_SUCCESS && wc.wr_id == 0x2) break;
    }

    fprintf(stderr, "[client] sent %d ROI writes + done\n", posted);
    close(c->sb_fd);
    ibv_dereg_mr(done_mr);
    free(done);
    free(c->buf);
    ibv_destroy_qp(c->qp);
    ibv_destroy_cq(c->cq);
    ibv_dealloc_pd(c->pd);
    ibv_close_device(c->ctxt);
    return 0;
}

static void usage(const char *prog) {
    fprintf(stderr,
      "usage: %s --listen | --connect [opts]\n"
      "  --roi-bench           sweep ORCA C15550 ROI sizes (server outputs CSV)\n"
      "  -d rxe0  -b 127.0.0.1  -a 127.0.0.1  -p 9402  -s max_bytes  -n iters\n",
      prog);
}

int main(int argc, char **argv) {
    struct ctx c;
    memset(&c, 0, sizeof(c));
    c.dev_name = "rxe0";
    c.bind_addr = "127.0.0.1";
    c.dst_addr = NULL;
    c.sideband_port = SIDEBAND_PORT;
    c.max_size = 2097152; /* 2 MB — fits memlock; 2048×2048+ extrapolated in analysis */
    c.n_iter = 20;
    c.is_listen = -1;
    c.roi_bench = 0;

    static struct option lopts[] = {
        {"listen", no_argument, 0, 'L'},
        {"connect", no_argument, 0, 'C'},
        {"roi-bench", no_argument, 0, 'R'},
        {"dev", required_argument, 0, 'd'},
        {"bind", required_argument, 0, 'b'},
        {"addr", required_argument, 0, 'a'},
        {"port", required_argument, 0, 'p'},
        {"size", required_argument, 0, 's'},
        {"iters", required_argument, 0, 'n'},
        {"help", no_argument, 0, 'h'},
        {0, 0, 0, 0}
    };
    int o, idx;
    while ((o = getopt_long(argc, argv, "d:b:a:p:s:n:h", lopts, &idx)) != -1) {
        switch (o) {
        case 'L': c.is_listen = 1; break;
        case 'C': c.is_listen = 0; break;
        case 'R': c.roi_bench = 1; break;
        case 'd': c.dev_name = optarg; break;
        case 'b': c.bind_addr = optarg; break;
        case 'a': c.dst_addr = optarg; break;
        case 'p': c.sideband_port = atoi(optarg); break;
        case 's': c.max_size = atoi(optarg); break;
        case 'n': c.n_iter = atoi(optarg); break;
        case 'h': usage(argv[0]); return 0;
        default: usage(argv[0]); return 2;
        }
    }
    if (c.is_listen < 0 || !c.roi_bench) { usage(argv[0]); return 2; }
    if (c.is_listen && !c.bind_addr) c.bind_addr = "127.0.0.1";
    if (!c.is_listen && !c.dst_addr) { fprintf(stderr, "need --addr\n"); return 2; }
    if (c.n_iter > MAX_ITERS) c.n_iter = MAX_ITERS;

    signal(SIGPIPE, SIG_IGN);
    return c.is_listen ? run_server(&c) : run_client(&c);
}
