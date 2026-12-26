// quic-open's engine mode through DPDK's crypto interface (engine.h): one device, a queue
// pair per thread, groups posted with one enqueue. Built by build.rs where DOCA and DPDK are.
//
// The seals are laid out as the mlx5 driver wants them to skip its gather step: header,
// payload and tag next to each other, in place. A session fixes the header's length, so a
// key is a session for each length its connection's packet numbers give (KEY_HEADERS).
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <rte_crypto.h>
#include <rte_cryptodev.h>
#include <rte_dev.h>
#include <rte_eal.h>
#include <rte_errno.h>
#include <rte_mbuf.h>

#include "engine.h"

#define DEV 0
#define PAGE 4096
#define IV_OFFSET (sizeof(struct rte_crypto_op) + sizeof(struct rte_crypto_sym_op))
#define SLOT_OFFSET (IV_OFFSET + 16)
#define PRIVATE 32
#define BURST 64
#define KEY_HEADERS 2 // 1- and 2-byte packet numbers: fewer than 32,768 unacknowledged
#define MIN_HEADER 13 // flags, an 11-byte connection ID (CID_LEN), a 1-byte packet number

struct key {
	void *sessions[KEY_HEADERS];
};

struct context {
	uint16_t qp;
	uint32_t depth, nfree;
	struct rte_crypto_op **ops; // one for each seal in flight, with its mbuf attached
	uint32_t *free;
	uint64_t *users;
};

static struct rte_mempool *sessions;
static struct rte_mbuf_ext_shared_info not_shared; // the mlx5 driver reads an external mbuf's
static pthread_mutex_t session_lock = PTHREAD_MUTEX_INITIALIZER;

static int fail(const char *what)
{
	fprintf(stderr, "quic-open dpdk: %s: %s\n", what, rte_strerror(rte_errno));
	return -1;
}

static int load(uint32_t contexts, uint32_t depth, uint32_t keys)
{
	// EAL pins the calling thread to its lcore, and the building threads would inherit that
	cpu_set_t before;
	sched_getaffinity(0, sizeof before, &before);
	const char *device = getenv("QUIC_OPEN_DPDK_DEVICE");
	char *argv[] = {"quic-open", "-l", "0", "--in-memory", "--iova-mode=va", "-a",
			(char *)(device ? device : "0000:03:00.0,class=crypto,algo=1"), NULL};
	int started = rte_eal_init(7, argv);
	sched_setaffinity(0, sizeof before, &before);
	if (started < 0)
		return fail("EAL");
	if (rte_cryptodev_count() == 0)
		return fail("no crypto device");
	struct rte_cryptodev_config config = {.socket_id = SOCKET_ID_ANY, .nb_queue_pairs = contexts};
	if (rte_cryptodev_configure(DEV, &config) != 0)
		return fail("configure");
	// Twice the keys: a connection that updates its keys gets the new before the old is freed
	sessions = rte_cryptodev_sym_session_pool_create("sessions", 2 * keys * KEY_HEADERS,
							 rte_cryptodev_sym_get_private_session_size(DEV), 0, 0,
							 SOCKET_ID_ANY);
	if (!sessions)
		return fail("session pool");
	// More than one dequeue can take: when a dequeue empties a queue that was full, the mlx5
	// driver (DPDK 26.03, mlx5_crypto_gcm_fill_op) counts the ops but returns no pointers
	struct rte_cryptodev_qp_conf qp = {.nb_descriptors = RTE_MAX(depth, 2u * BURST), .mp_session = sessions};
	for (uint32_t i = 0; i < contexts; i++)
		if (rte_cryptodev_queue_pair_setup(DEV, i, &qp, SOCKET_ID_ANY) != 0)
			return fail("queue pair");
	if (rte_cryptodev_start(DEV) != 0)
		return fail("start");
	return 0;
}

static void *open_context(uint32_t index, uint32_t depth)
{
	char name[32];
	struct context *c = calloc(1, sizeof *c);
	*c = (struct context){.qp = index, .depth = depth, .nfree = depth, .ops = calloc(depth, sizeof *c->ops),
			      .free = calloc(depth, sizeof *c->free), .users = calloc(depth, sizeof *c->users)};
	snprintf(name, sizeof name, "ops%u", index);
	struct rte_mempool *ops =
		rte_crypto_op_pool_create(name, RTE_CRYPTO_OP_TYPE_SYMMETRIC, depth, 0, PRIVATE, SOCKET_ID_ANY);
	snprintf(name, sizeof name, "mbufs%u", index);
	struct rte_mempool *mbufs = rte_pktmbuf_pool_create(name, depth, 0, 0, 0, SOCKET_ID_ANY);
	if (!ops || !mbufs)
		return fail("pools"), NULL;
	for (uint32_t i = 0; i < depth; i++) {
		struct rte_crypto_op *op = rte_crypto_op_alloc(ops, RTE_CRYPTO_OP_TYPE_SYMMETRIC);
		struct rte_mbuf *m = rte_pktmbuf_alloc(mbufs);
		if (!op || !m)
			return fail("an op and its mbuf"), NULL;
		m->ol_flags |= RTE_MBUF_F_EXTERNAL; // its data is wherever submit points it
		m->shinfo = &not_shared;
		op->sym->m_src = m;
		op->sym->m_dst = NULL;
		*rte_crypto_op_ctod_offset(op, uint32_t *, SLOT_OFFSET) = i;
		c->ops[i] = op;
		c->free[i] = i;
	}
	return c;
}

static void *key(void *context, const uint8_t *raw)
{
	(void)context;
	struct key *key = calloc(1, sizeof *key);
	struct rte_crypto_sym_xform aead = {
		.type = RTE_CRYPTO_SYM_XFORM_AEAD,
		.aead = {.op = RTE_CRYPTO_AEAD_OP_ENCRYPT, .algo = RTE_CRYPTO_AEAD_AES_GCM,
			 .key = {.data = raw, .length = 16}, .iv = {.offset = IV_OFFSET, .length = NONCE},
			 .digest_length = TAG},
	};
	pthread_mutex_lock(&session_lock);
	for (int i = 0; i < KEY_HEADERS && key; i++) {
		aead.aead.aad_length = MIN_HEADER + i;
		if (!(key->sessions[i] = rte_cryptodev_sym_session_create(DEV, &aead, sessions))) {
			fail("session");
			key = NULL;
		}
	}
	pthread_mutex_unlock(&session_lock);
	return key;
}

static void key_free(void *context, void *freed)
{
	(void)context;
	struct key *key = freed;
	pthread_mutex_lock(&session_lock);
	for (int i = 0; i < KEY_HEADERS; i++)
		rte_cryptodev_sym_session_free(DEV, key->sessions[i]);
	pthread_mutex_unlock(&session_lock);
	free(key);
}

static uint8_t *buffer(void *context, size_t len)
{
	(void)context;
	struct rte_cryptodev_info info;
	rte_cryptodev_info_get(DEV, &info);
	len = RTE_ALIGN_CEIL(len, PAGE);
	uint8_t *start = aligned_alloc(PAGE, len);
	if (!start || rte_extmem_register(start, len, NULL, 0, PAGE) != 0 ||
	    rte_dev_dma_map(info.device, start, (uintptr_t)start, len) != 0)
		return fail("register the buffer"), NULL;
	return start;
}

static int submit(void *context, const struct seal *seals, uint32_t n)
{
	struct context *c = context;
	struct rte_crypto_op *ops[BURST];
	while (n > 0) {
		uint32_t burst = RTE_MIN(n, (uint32_t)BURST);
		if (c->nfree < burst)
			return -1;
		for (uint32_t i = 0; i < burst; i++) {
			const struct seal *s = &seals[i];
			uint32_t slot = c->free[--c->nfree];
			struct rte_crypto_op *op = ops[i] = c->ops[slot];
			struct rte_mbuf *m = op->sym->m_src;
			if (s->header_len < MIN_HEADER || s->header_len >= MIN_HEADER + KEY_HEADERS)
				return -1;
			c->users[slot] = s->user;
			op->status = RTE_CRYPTO_OP_STATUS_NOT_PROCESSED;
			rte_crypto_op_attach_sym_session(op, ((struct key *)s->key)->sessions[s->header_len - MIN_HEADER]);
			memcpy(rte_crypto_op_ctod_offset(op, uint8_t *, IV_OFFSET), s->nonce, NONCE);
			m->buf_addr = s->start;
			rte_mbuf_iova_set(m, (uintptr_t)s->start);
			m->data_off = 0;
			m->buf_len = m->data_len = m->pkt_len = s->header_len + s->payload_len + TAG;
			op->sym->aead.data.offset = s->header_len;
			op->sym->aead.data.length = s->payload_len;
			op->sym->aead.aad.data = s->start;
			op->sym->aead.aad.phys_addr = (uintptr_t)s->start;
			op->sym->aead.digest.data = s->start + s->header_len + s->payload_len;
			op->sym->aead.digest.phys_addr = (uintptr_t)op->sym->aead.digest.data;
		}
		if (rte_cryptodev_enqueue_burst(DEV, c->qp, ops, burst) != burst)
			return -1; // the queue holds `depth`, so it always has room
		seals += burst;
		n -= burst;
	}
	return 0;
}

static uint32_t poll(void *context, uint64_t *done, uint32_t *failed)
{
	struct context *c = context;
	struct rte_crypto_op *ops[BURST];
	uint32_t n = 0, got;
	while ((got = rte_cryptodev_dequeue_burst(DEV, c->qp, ops, BURST)) > 0)
		for (uint32_t i = 0; i < got; i++) {
			uint32_t slot = *rte_crypto_op_ctod_offset(ops[i], uint32_t *, SLOT_OFFSET);
			*failed += ops[i]->status != RTE_CRYPTO_OP_STATUS_SUCCESS;
			done[n++] = c->users[slot];
			c->free[c->nfree++] = slot;
		}
	return n;
}

const struct engine_ops engine_dpdk = {load, open_context, key, key_free, buffer, submit, poll};
