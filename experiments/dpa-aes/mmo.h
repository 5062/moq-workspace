/* Arm-side setup that mmo_probe and mmo_bench share: a FlexIO process, queue pairs
 * with the crypto bit whose rings live in its memory, and AES-GCM key objects. */
#include <endian.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <infiniband/mlx5dv.h>
#include <infiniband/verbs.h>
#include <libflexio/flexio_ver.h>
#define FLEXIO_VER_USED FLEXIO_VER(26, 4, 0)
#include <libflexio/flexio.h>
#include <openssl/evp.h>

#include "mlx5_ifc_subset.h"
#include "mmo_wire.h"

#define DIE(...)                              \
	do {                                  \
		fprintf(stderr, __VA_ARGS__); \
		fputc('\n', stderr);          \
		exit(1);                      \
	} while (0)
#define OK(x)                               \
	do {                                \
		if (x)                      \
			DIE("%s failed", #x); \
	} while (0)

/* Field access for the one-u8-per-bit layouts in mlx5_ifc_subset.h. */
#define IFC(t) struct mlx5_ifc_##t##_bits
#define BITS(t, f) offsetof(IFC(t), f), sizeof(((IFC(t) *)0)->f)
#define BYTES(t) (sizeof(IFC(t)) / 8)
#define AT(t, p, f) ((uint8_t *)(p) + offsetof(IFC(t), f) / 8)
#define SET(t, p, f, v) put_bits(p, BITS(t, f), v)
#define GET(t, p, f) get_bits(p, BITS(t, f))

static void put_bits(void *p, size_t off, size_t n, uint64_t v)
{
	for (size_t i = 0; i < n; i++) {
		size_t bit = off + n - 1 - i;
		uint8_t *byte = (uint8_t *)p + bit / 8, mask = 0x80 >> bit % 8;
		*byte = (v >> i & 1) ? *byte | mask : *byte & ~mask;
	}
}

static uint64_t get_bits(const void *p, size_t off, size_t n)
{
	uint64_t v = 0;
	for (size_t i = off; i < off + n; i++)
		v = v << 1 | (((const uint8_t *)p)[i / 8] >> (7 - i % 8) & 1);
	return v;
}

enum {
	CMD_CREATE_QP = 0x500,
	CMD_RST2INIT = 0x502,
	CMD_INIT2RTR = 0x503,
	CMD_RTR2RTS = 0x504,
	CMD_CREATE_GENERAL_OBJ = 0xa00,
	OBJ_DEK = 0xc,
};

struct queue {
	flexio_uintptr_t ring, cq_ring, cq_dbr;
	uint32_t cqn, qpn;
	struct mlx5dv_devx_umem *umem; /* the ring, then its doorbell record, if they are in Arm memory */
	struct mlx5dv_devx_uar *uar;   /* and the doorbell page that goes with them */
};

extern flexio_func_t mmo_post;

static struct ibv_context *ctx;
static struct flexio_process *proc;
static struct ibv_pd *pd;
static uint32_t pdn, uar_id;

static void cmd_die(const char *what, const void *out)
{
	DIE("%s: status 0x%lx, syndrome 0x%lx", what, (unsigned long)GET(create_qp_out, out, status),
	    (unsigned long)GET(create_qp_out, out, syndrome));
}

static flexio_uintptr_t dev_copy(const void *src, size_t n)
{
	flexio_uintptr_t d;
	OK(flexio_copy_from_host(proc, (void *)(uintptr_t)src, n, &d));
	return d;
}

static void dev_read(flexio_uintptr_t d, void *dst, size_t n)
{
	struct flexio_mem from = {.mem_type = FLEXIO_MEMTYPE_DPA, .daddr = d};
	struct flexio_mem to = {.mem_type = FLEXIO_MEMTYPE_HOST, .haddr = (uintptr_t)dst};
	OK(flexio_memcpy(proc, &from, &to, n));
}

/* DPA memory for one queue pair and a completion queue nothing is notified about. */
static void queue_mem(struct queue *q)
{
	static uint8_t cqes[64 << LOG_DEPTH], zero[64 << LOG_DEPTH];
	struct flexio_cq_attr attr = {.log_cq_depth = LOG_DEPTH,
				      .element_type = FLEXIO_CQ_ELEMENT_TYPE_NON_DPA_CQ,
				      .uar_id = uar_id};
	struct flexio_cq *cq;
	for (int i = 0; i < 1 << LOG_DEPTH; i++)
		cqes[64 * i + 63] = 0xf1; /* invalid opcode, owned by hardware */
	q->cq_ring = attr.cq_ring_qmem.daddr = dev_copy(cqes, sizeof(cqes));
	q->cq_dbr = attr.cq_dbr_daddr = dev_copy(zero, 64);
	OK(flexio_cq_create(proc, NULL, &attr, &cq));
	q->cqn = flexio_cq_get_cq_num(cq);
	q->ring = dev_copy(zero, sizeof(zero));
}

/* The create command FlexIO sends for its own DPA queue pairs (captured from
 * flexio_qp_create on DOCA 3.4), plus the mmo bit. The state changes are DPDK's
 * mlx5_devx_cmd_modify_qp_state. */
static void mmo_qp(struct queue *q)
{
	uint8_t in[BYTES(create_qp_in)] = {0}, out[BYTES(create_qp_out)] = {0};
	uint8_t *qpc = AT(create_qp_in, in, qpc);
	struct flexio_heap_mem_info heap;
	OK(flexio_process_mem_info_get(proc, &heap));
	SET(create_qp_in, in, opcode, CMD_CREATE_QP);
	SET(create_qp_in, in, qpc_ext, 1);
	SET(qpc_extension, AT(create_qp_in, in, qpc_extension_and_pas_list), mmo, 1);
	SET(qpc, qpc, pd, pdn); /* service type 0 is RC */
	SET(qpc, qpc, uar_page, q->umem ? q->uar->page_id : uar_id);
	if (q->umem) {
		SET(qpc, qpc, dbr_umem_id, q->umem->umem_id);
		SET(qpc, qpc, dbr_addr, 64 << LOG_DEPTH);
	} else
		qpc[0x10] = 0x80; /* reserved in DPDK's layout; FlexIO sets it: no doorbell record */
	SET(qpc, qpc, cqn_snd, q->cqn);
	SET(qpc, qpc, cqn_rcv, q->cqn);
	SET(qpc, qpc, log_sq_size, LOG_DEPTH);
	SET(qpc, qpc, rq_type, 3); /* no receive queue */
	SET(qpc, qpc, dbr_umem_valid, 1);
	SET(create_qp_in, in, wq_umem_offset, q->umem ? 0 : q->ring - heap.base_addr);
	SET(create_qp_in, in, wq_umem_id, q->umem ? q->umem->umem_id : flexio_process_get_dumem_id(proc));
	SET(create_qp_in, in, wq_umem_valid, 1);
	struct mlx5dv_devx_obj *qp = mlx5dv_devx_obj_create(ctx, in, sizeof(in), out, sizeof(out));
	if (qp == NULL)
		cmd_die("create queue pair with mmo", out);
	q->qpn = GET(create_qp_out, out, qpn);

	for (int op = CMD_RST2INIT; op <= CMD_RTR2RTS; op++) {
		uint8_t min[BYTES(rst2init_qp_in)] = {0}, mout[16] = {0};
		qpc = AT(rst2init_qp_in, min, qpc);
		SET(rst2init_qp_in, min, opcode, op);
		SET(rst2init_qp_in, min, qpn, q->qpn);
		if (op == CMD_RST2INIT) {
			SET(qpc, qpc, primary_address_path.vhca_port_num, 1);
			SET(qpc, qpc, rre, 1);
			SET(qpc, qpc, rwe, 1);
			SET(qpc, qpc, pm_state, 3);
		} else if (op == CMD_INIT2RTR) {
			SET(qpc, qpc, primary_address_path.fl, 1);
			SET(qpc, qpc, primary_address_path.vhca_port_num, 1);
			SET(qpc, qpc, mtu, 1);
			SET(qpc, qpc, log_msg_max, 30);
			SET(qpc, qpc, remote_qpn, q->qpn);
		} else {
			SET(qpc, qpc, primary_address_path.ack_timeout, 16);
			SET(qpc, qpc, retry_count, 7);
			SET(qpc, qpc, rnr_retry, 7);
		}
		if (mlx5dv_devx_obj_modify(qp, min, sizeof(min), mout, sizeof(mout)))
			cmd_die("modify queue pair", mout);
	}
}

static uint32_t dek_create(const uint8_t key[16])
{
	uint8_t in[BYTES(create_dek_in)] = {0}, out[BYTES(general_obj_out_cmd_hdr)] = {0};
	uint8_t *dek = AT(create_dek_in, in, dek);
	SET(general_obj_in_cmd_hdr, in, opcode, CMD_CREATE_GENERAL_OBJ);
	SET(general_obj_in_cmd_hdr, in, obj_type, OBJ_DEK);
	SET(dek, dek, key_purpose, 5); /* GCM; key_size 0 is 128 bits */
	SET(dek, dek, pd, pdn);
	memcpy(AT(dek, dek, key) + 16, key, 16); /* a 128-bit GCM key goes in the second 16 bytes */
	if (mlx5dv_devx_obj_create(ctx, in, sizeof(in), out, sizeof(out)) == NULL)
		cmd_die("create key object", out);
	return GET(general_obj_out_cmd_hdr, out, obj_id);
}

/* AES-128-GCM over aad_plain = AAD | plaintext; out gets ciphertext | tag. */
static void gcm_seal(const uint8_t key[16], const uint8_t iv[12], const uint8_t *aad_plain, int plain,
		     uint8_t *out)
{
	int len;
	EVP_CIPHER_CTX *evp = EVP_CIPHER_CTX_new();
	if (!evp || !EVP_EncryptInit_ex(evp, EVP_aes_128_gcm(), NULL, key, iv) ||
	    !EVP_EncryptUpdate(evp, NULL, &len, aad_plain, AAD) ||
	    !EVP_EncryptUpdate(evp, out, &len, aad_plain + AAD, plain) ||
	    !EVP_EncryptFinal_ex(evp, out + len, &len) ||
	    !EVP_CIPHER_CTX_ctrl(evp, EVP_CTRL_GCM_GET_TAG, TAG, out + plain))
		DIE("OpenSSL AES-128-GCM failed");
	EVP_CIPHER_CTX_free(evp);
}

static void mmo_open(const char *ibdev)
{
	uint8_t check[8] = {0};
	SET(create_qp_in, check, opcode, CMD_CREATE_QP);
	if (check[0] != 0x05 || check[1] != 0x00 || GET(create_qp_in, check, opcode) != CMD_CREATE_QP)
		DIE("bit-field helpers are wrong");

	struct ibv_device **devs = ibv_get_device_list(NULL);
	for (int i = 0; devs && devs[i] && !ctx; i++)
		if (strcmp(ibv_get_device_name(devs[i]), ibdev) == 0)
			ctx = ibv_open_device(devs[i]);
	if (ctx == NULL)
		DIE("cannot open %s", ibdev);
	struct flexio_app_select_attr sel = {.app_name = "mmo_app", .hw_model_id = FLEXIO_HW_MODEL_DEF, .ibv_ctx = ctx};
	struct flexio_app *app;
	OK(flexio_version_set(FLEXIO_VER_USED));
	OK(flexio_app_get(&sel, &app));
	OK(flexio_process_create(ctx, app, NULL, &proc));
	struct mlx5dv_pd dvpd;
	struct mlx5dv_obj obj = {.pd = {.in = pd = flexio_process_get_pd(proc), .out = &dvpd}};
	OK(mlx5dv_init_obj(&obj, MLX5DV_OBJ_PD));
	pdn = dvpd.pdn;
	uar_id = flexio_uar_get_id(flexio_process_get_uar(proc));
	printf("%s: DPA process with pd 0x%x, doorbell page 0x%x\n", ibdev, pdn, uar_id);
}
