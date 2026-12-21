/* Does the BlueField-3 AES-GCM engine accept a seal request from a queue pair the
 * DPA owns? A DPA thread posts one AES-128-GCM seal per queue pair. Each queue
 * pair's send ring, completion queue and doorbell page belong to a FlexIO process:
 *   gate 1: a queue pair FlexIO creates. It has no crypto bit, so a refusal is
 *           expected; the completion says how the firmware refuses.
 *   gate 2: a queue pair created by a raw DevX command with qpc_extension.mmo set,
 *           once with its buffers in Arm memory and once with them in DPA memory.
 * Key object and work request follow DPDK 26.03 mlx5_crypto_gcm.c; the buffer is
 * AAD | plaintext | tag room, sealed in place. Output is checked against OpenSSL.
 * Usage: mmo_probe [ibdev [parts]]   (mlx5_0, osd). parts names what the last run
 * keeps in DPA memory: o side record, s source, d destination.
 * Build with build.sh on the card. */
#include "mmo.h"

enum { PLAIN = 64 };

extern flexio_func_t mmo_post;

static void flexio_qp(struct queue *q)
{
	struct flexio_qp_attr attr = {
		.transport_type = FLEXIO_QPC_ST_RC,
		.uar_id = uar_id,
		.pd = pd,
		.qp_access_mask = IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_READ,
		.log_sq_depth = LOG_DEPTH,
		.sq_cqn = q->cqn,
		.rq_cqn = q->cqn,
		.rq_type = FLEXIO_QP_QPC_RQ_TYPE_ZERO_SIZE_RQ,
		.qp_wq_buff_qmem.daddr = q->ring,
	};
	struct flexio_qp_attr_opt_param_mask mask = {0};
	struct flexio_qp *qp;
	OK(flexio_qp_create(proc, NULL, &attr, &qp));
	q->qpn = flexio_qp_get_qp_num(qp);
	/* Loop back to itself, as DPDK connects its crypto queue pairs. */
	attr.remote_qp_num = q->qpn, attr.fl = 1, attr.vhca_port_num = 1;
	attr.path_mtu = FLEXIO_QP_QPC_MTU_BYTES_1K, attr.retry_count = 7;
	for (int s = FLEXIO_QP_STATE_INIT; s <= FLEXIO_QP_STATE_RTS; s++) {
		attr.next_state = s;
		OK(flexio_qp_modify(qp, &attr, &mask));
	}
}

/* Seals on q. A part (o side record, s source, d destination) is in DPA memory if
 * its letter is in dpa_parts, and in registered Arm memory otherwise. */
static void seal(const char *gate, const struct queue *q, uint32_t dek, const uint8_t iv[12],
		 const uint8_t *aad_plain, const uint8_t *want, const char *dpa_parts)
{
	uint8_t buf[OPAQUE + AAD + PLAIN + TAG] = {0}, in_dpa[sizeof(buf)], cqe[64], *arm;
	struct flexio_mkey *mkey;
	struct {
		uint32_t lkey;
		uint64_t addr;
		const uint8_t *read;
	} part[3];
	memcpy(buf + 12, iv, 12);
	buf[27] = TAG, buf[31] = AAD; /* big-endian sizes at bytes 24 and 28 */
	memcpy(buf + OPAQUE, aad_plain, AAD + PLAIN);
	OK(posix_memalign((void **)&arm, 4096, 4096));
	memcpy(arm, buf, sizeof(buf));
	struct ibv_mr *mr = ibv_reg_mr(pd, arm, 4096, IBV_ACCESS_LOCAL_WRITE);
	if (mr == NULL)
		DIE("ibv_reg_mr failed");
	flexio_uintptr_t dpa = dev_copy(buf, sizeof(buf));
	struct flexio_mkey_attr mattr = {
		.pd = pd, .daddr = dpa, .len = sizeof(buf), .access = IBV_ACCESS_LOCAL_WRITE};
	OK(flexio_device_mkey_create(proc, &mattr, &mkey));
	for (int i = 0; i < 3; i++) {
		int d = strchr(dpa_parts, "osd"[i]) != NULL;
		part[i].lkey = htobe32(d ? flexio_mkey_get_id(mkey) : mr->lkey);
		part[i].addr = d ? dpa : (uintptr_t)arm;
		part[i].read = d ? in_dpa : arm;
	}
	struct gga_wqe wqe = {
		.opcode = htobe32(0x2f | 0x6 << 24), /* MMO, crypto; request index 0 */
		.sq_ds = htobe32(q->qpn << 8 | 4),
		.flags = htobe32(2 << 2), /* always complete */
		.ctrl1 = htobe32(3 << 24), /* AES-GCM, encrypt */
		.ctrl2 = htobe32(dek & 0xffffff),
		.opaque_lkey = part[0].lkey,
		.opaque_addr = htobe64(part[0].addr),
		.src = {htobe32(AAD + PLAIN), part[1].lkey, htobe64(part[1].addr + OPAQUE)},
		.dst = {htobe32(AAD + PLAIN + TAG), part[2].lkey, htobe64(part[2].addr + OPAQUE)},
	};
	uint64_t ret;
	OK(flexio_process_call(proc, &mmo_post, &ret, (uint64_t)q->qpn, (uint64_t)q->ring,
			       (uint64_t)dev_copy(&wqe, sizeof(wqe))));
	usleep(200000);
	dev_read(q->cq_ring, cqe, sizeof(cqe));
	dev_read(dpa, in_dpa, sizeof(in_dpa));
	uint32_t side = be32toh(*(const uint32_t *)part[0].read);
	/* CQE bytes: 52 hardware syndrome, 54 vendor syndrome, 55 syndrome, 63 opcode | owner. */
	if (cqe[63] & 1)
		printf("%s: no completion after 200 ms\n", gate);
	else if (cqe[63] >> 4 != 0)
		printf("%s: refused. CQE opcode 0x%x, syndrome 0x%02x, vendor 0x%02x, hardware 0x%02x; "
		       "side-record syndrome 0x%08x\n",
		       gate, cqe[63] >> 4, cqe[55], cqe[54], cqe[52], side);
	else if (memcmp(part[2].read + OPAQUE + AAD, want, PLAIN + TAG) == 0)
		printf("%s: sealed. Ciphertext and tag match OpenSSL\n", gate);
	else
		printf("%s: completed, but the output differs from OpenSSL (side-record syndrome 0x%08x)\n",
		       gate, side);
}

int main(int argc, char **argv)
{
	const char *parts = argc > 2 ? argv[2] : "osd";
	uint8_t key[16], iv[12], aad_plain[AAD + PLAIN], want[PLAIN + TAG];
	char last[96];

	/* The same key, IV, AAD and plaintext pattern as gcm_vectors.py. */
	for (int i = 0; i < 16; i++)
		key[i] = i, aad_plain[i] = 0x80 + i;
	for (int i = 0; i < 12; i++)
		iv[i] = 0x40 + i;
	for (int i = 0; i < PLAIN; i++)
		aad_plain[AAD + i] = (uint8_t)(i * 7 + 3);
	gcm_seal(key, iv, aad_plain, PLAIN, want);
	mmo_open(argc > 1 ? argv[1] : "mlx5_0");

	/* A refused request leaves its queue pair in the error state, so each run gets its own. */
	uint32_t dek = dek_create(key);
	struct queue q;
	queue_mem(&q);
	flexio_qp(&q);
	seal("gate 1, FlexIO queue pair, buffers in Arm memory", &q, dek, iv, aad_plain, want, "");
	queue_mem(&q);
	mmo_qp(&q);
	seal("gate 2, queue pair with mmo, buffers in Arm memory", &q, dek, iv, aad_plain, want, "");
	queue_mem(&q);
	mmo_qp(&q);
	snprintf(last, sizeof(last), "gate 2, queue pair with mmo, DPA memory for '%s'", parts);
	seal(last, &q, dek, iv, aad_plain, want, parts);
	return 0; /* closing the device context frees every object created above */
}
