// raw DEV [td] : ten frames through ibv_post_send on a raw queue; prints the WQE it made
#include <infiniband/mlx5dv.h>
#include <infiniband/verbs.h>
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int c, char **v) {
    struct ibv_device **d = ibv_get_device_list(0); struct ibv_context *x = 0;
    for (; *d; d++) if (!strcmp(ibv_get_device_name(*d), v[1])) { struct mlx5dv_context_attr a = {.flags = c > 2 ? MLX5DV_CONTEXT_FLAGS_DEVX : 0}; x = mlx5dv_open_device(*d, &a); }
    struct mlx5dv_context dc = {.comp_mask = 0}; mlx5dv_query_device(x, &dc); printf("dv flags %lx\n", (long)dc.flags);
    struct ibv_pd *pd = ibv_alloc_pd(x), *own = pd;
    if (c > 2) { struct ibv_td_init_attr t = {0}; struct ibv_parent_domain_init_attr p = {.pd = pd, .td = ibv_alloc_td(x, &t)}; own = ibv_alloc_parent_domain(x, &p); }
    struct ibv_cq *cq = ibv_create_cq(x, 64, 0, 0, 0);
    struct ibv_qp_init_attr qa = {.send_cq = cq, .recv_cq = cq, .cap = {.max_send_wr = 64, .max_send_sge = 2}, .qp_type = IBV_QPT_RAW_PACKET};
    struct ibv_qp *qp = ibv_create_qp(own, &qa); if (!qp) return perror("qp"), 1;
    struct ibv_qp_attr i = {.qp_state = IBV_QPS_INIT, .port_num = 1}, r = {.qp_state = IBV_QPS_RTR}, s = {.qp_state = IBV_QPS_RTS};
    if (ibv_modify_qp(qp, &i, IBV_QP_STATE | IBV_QP_PORT) || ibv_modify_qp(qp, &r, IBV_QP_STATE) || ibv_modify_qp(qp, &s, IBV_QP_STATE)) return perror("modify"), 1;
    uint8_t *f = aligned_alloc(4096, 4096); memset(f, 0, 4096);
    memcpy(f, "\x60\x5e\x65\xd0\xd4\xde\x02\xf7\x92\xc2\x20\xed\x08\x00\x45\x00\x04\x00\x00\x00\x40\x00\x40\x11\x00\x00\x0a\xc8\x00\x03\x0a\xc8\x00\x02\x30\x09\x30\x09\x03\xec", 40);
    struct ibv_mr *mr = ibv_reg_mr(pd, f, 4096, 1);
    struct ibv_sge g = {(uintptr_t)f, 1038, mr->lkey};
    struct ibv_send_wr w = {.sg_list = &g, .num_sge = 1, .opcode = IBV_WR_SEND, .send_flags = IBV_SEND_SIGNALED | IBV_SEND_IP_CSUM}, *b;
    for (int k = 0; k < 10; k++) if (ibv_post_send(qp, &w, &b)) return perror("post"), 1;
    struct ibv_wc wc; int n = 0; for (long k = 0; k < 100000000 && n < 10; k++) if (ibv_poll_cq(cq, 1, &wc) > 0) { n++; if (wc.status) printf("status %s\n", ibv_wc_status_str(wc.status)); }
    struct mlx5dv_qp q = {0}; struct mlx5dv_obj o = {.qp = {.in = qp, .out = &q}}; mlx5dv_init_obj(&o, MLX5DV_OBJ_QP);
    printf("qpn %x done %d wqe:", qp->qp_num, n); for (int k = 0; k < 16; k++) printf(" %08x", ntohl(((uint32_t *)q.sq.buf)[k])); puts("");
}
