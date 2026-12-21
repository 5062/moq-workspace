/* Fan-out sealing on the BlueField-3 AES-GCM engine: each object is sealed once per
 * copy, PACKETS packets per copy, each copy under its own connection key. Measures
 * session (key) create/free cost, engine seals/s, and Arm CPU per seal with idle
 * polling excluded, for in-place (payload copied into each copy's buffer) and
 * out-of-place (engine reads one shared plaintext) layouts. A sample of outputs is
 * checked against OpenSSL. Layout 4 opens (decrypts and verifies) in place instead,
 * as the receive path would: header | ciphertext | tag in one buffer, a sealed packet
 * copied into each slot first, so its CPU cost includes the same 1,216 B copy.
 *
 * Out-of-place from a shared plaintext does not work on DOCA DPDK 26.03.0-doca4 with
 * firmware 32.49: with source headroom the driver stages each op's AAD in front of
 * the shared payload, so more in-flight copies than shared buffers get wrong tags;
 * without headroom (the gather path) no op ever completes, and the run stalls.
 *
 * Usage: gcm_fanout <EAL args> -- [ops per run [ops in flight [layouts: bits 1 in-place, 2 out-of-place, 4 open
 *        [AAD in op: 0|1 [open: corrupt every Nth tag, 0 never]]]]]
 * e.g.   gcm_fanout -l 11 --in-memory -a 0000:03:00.0,class=crypto,algo=1 -- 4000000 4096 1 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <openssl/evp.h>
#include <rte_crypto.h>
#include <rte_cryptodev.h>
#include <rte_cycles.h>
#include <rte_eal.h>
#include <rte_mbuf.h>
#include <rte_memcpy.h>

#define PACKETS 15 /* a 16 KiB object at about 1,200 B of STREAM data per packet */
#define PAYLOAD 1200
#define AAD 21 /* short header: flags, 16-byte connection ID, 4-byte packet number */
#define TAG 16
#define IV_LEN 12
#define IV_OFFSET (sizeof(struct rte_crypto_op) + sizeof(struct rte_crypto_sym_op))
#define SLOT_OFFSET (IV_OFFSET + 16) /* back-pointer to the slot, after the IV */
#define AAD_OFFSET (IV_OFFSET + 32) /* optional copy of the header, as crypto-perf places AAD */
#define SLOTS 4096 /* ops in flight */
#define BURST 32
#define MAX_KEYS 16384
#define CHECKS 64
#define OPEN_KEYS 1024 /* pre-sealed packets for opens: OPEN_KEYS * PACKETS * 1,216 B */

enum mode { SEAL, SEAL_OOP, OPEN };
static const char *mode_name[] = {"in-place", "out-of-place", "open"};

#define DIE(...)                                      \
	do {                                          \
		fprintf(stderr, __VA_ARGS__);         \
		fputc('\n', stderr);                  \
		exit(1);                              \
	} while (0)

static uint8_t dev;
static uint32_t inflight = SLOTS;
static int aad_in_op; /* AAD from the op private area instead of the header in the buffer */
static uint8_t keys[MAX_KEYS][16], ivs[MAX_KEYS][IV_LEN];
static void *sessions[MAX_KEYS], *open_sessions[OPEN_KEYS];
static uint8_t (*sealed)[PACKETS][PAYLOAD + TAG]; /* opens use pn = packet */
static uint64_t bad_every;
static struct rte_mbuf *shared[PACKETS]; /* plaintext only, for out-of-place */
static uint8_t plaintext[PACKETS][PAYLOAD];

struct slot {
	struct rte_crypto_op *op;
	struct rte_mbuf *m; /* per-copy buffer: header (in headroom) | payload | tag */
	uint32_t key, packet, pn;
	int bad; /* tag corrupted: the open must fail */
};
static struct slot slots[SLOTS];

static double now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1e9 + ts.tv_nsec;
}

static void header(uint8_t *h, uint32_t key, uint32_t pn)
{
	h[0] = 0x43; /* short header, 4-byte packet number */
	for (int i = 0; i < 16; i++)
		h[1 + i] = (uint8_t)(key >> (8 * (i % 4))) ^ (uint8_t)i;
	h[17] = pn >> 24, h[18] = pn >> 16, h[19] = pn >> 8, h[20] = pn;
}

/* QUIC nonce: the connection's IV XOR the packet number. */
static void nonce(uint8_t *out, uint32_t key, uint32_t pn)
{
	memcpy(out, ivs[key], IV_LEN);
	out[8] ^= pn >> 24, out[9] ^= pn >> 16, out[10] ^= pn >> 8, out[11] ^= pn;
}

static void seal_ref(uint32_t key, uint32_t packet, uint32_t pn, uint8_t out[PAYLOAD + TAG])
{
	uint8_t iv[IV_LEN], h[AAD];
	int len;
	EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
	nonce(iv, key, pn);
	header(h, key, pn);
	if (!ctx || !EVP_EncryptInit_ex(ctx, EVP_aes_128_gcm(), NULL, keys[key], iv) ||
	    !EVP_EncryptUpdate(ctx, NULL, &len, h, AAD) ||
	    !EVP_EncryptUpdate(ctx, out, &len, plaintext[packet], PAYLOAD) ||
	    !EVP_EncryptFinal_ex(ctx, out + len, &len) ||
	    !EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, TAG, out + PAYLOAD))
		DIE("OpenSSL reference failed");
	EVP_CIPHER_CTX_free(ctx);
}

static void check(const struct slot *s, enum mode mode)
{
	uint8_t want[PAYLOAD + TAG], h[AAD];
	const uint8_t *got = rte_pktmbuf_mtod(s->m, uint8_t *);
	header(h, s->key, s->pn);
	if (mode == OPEN) {
		if (memcmp(got, plaintext[s->packet], PAYLOAD) != 0)
			DIE("key %u packet %u: opened payload differs from the plaintext", s->key, s->packet);
		if (memcmp(got - AAD, h, AAD) != 0)
			DIE("key %u pn %u: header bytes changed", s->key, s->pn);
		return;
	}
	seal_ref(s->key, s->packet, s->pn, want);
	if (memcmp(got, want, PAYLOAD + TAG) != 0) {
		const uint8_t *src = rte_pktmbuf_mtod(shared[s->packet], uint8_t *);
		for (int off = -64; off <= 64; off++)
			if (memcmp(got + off, want, 16) == 0)
				fprintf(stderr, "ciphertext found at destination offset %d\n", off);
		if (memcmp(src, want, 16) == 0)
			fprintf(stderr, "ciphertext was written into the shared source\n");
		fprintf(stderr, "plaintext %s in the destination; tag %s\n",
			memcmp(got, plaintext[s->packet], 16) ? "absent" : "unchanged",
			memcmp(got + PAYLOAD, want + PAYLOAD, TAG) ? "wrong" : "right");
		DIE("key %u packet %u pn %u: engine output differs from OpenSSL", s->key, s->packet, s->pn);
	}
	if (memcmp(got - AAD, h, AAD) != 0)
		DIE("key %u pn %u: header bytes changed", s->key, s->pn);
}

/* Fills slot s with the next seal: copy-major, so each copy's packets go out
 * together under its key, as one fan-out descriptor would post them. */
static void prepare(struct slot *s, uint32_t key, uint32_t packet, uint32_t pn, enum mode mode, int bad)
{
	struct rte_crypto_op *op = s->op;
	struct rte_crypto_sym_op *sym = op->sym;
	uint8_t *base = rte_pktmbuf_mtod(s->m, uint8_t *);
	s->key = key, s->packet = packet, s->pn = pn;
	header(base - AAD, key, pn);
	nonce(rte_crypto_op_ctod_offset(op, uint8_t *, IV_OFFSET), key, pn);
	op->status = RTE_CRYPTO_OP_STATUS_NOT_PROCESSED;
	rte_crypto_op_attach_sym_session(op, mode == OPEN ? open_sessions[key] : sessions[key]);
	s->bad = bad;
	if (mode == OPEN) {
		rte_memcpy(base, sealed[key][packet], PAYLOAD + TAG);
		base[PAYLOAD] ^= bad;
		sym->m_src = s->m;
		sym->m_dst = NULL;
	} else if (mode == SEAL_OOP) {
		sym->m_src = shared[packet];
		sym->m_dst = s->m;
	} else {
		rte_memcpy(base, plaintext[packet], PAYLOAD);
		sym->m_src = s->m;
		sym->m_dst = NULL;
	}
	sym->aead.data.offset = 0;
	sym->aead.data.length = PAYLOAD;
	if (aad_in_op) {
		sym->aead.aad.data = rte_crypto_op_ctod_offset(op, uint8_t *, AAD_OFFSET);
		sym->aead.aad.phys_addr = rte_crypto_op_ctophys_offset(op, AAD_OFFSET);
		memcpy(sym->aead.aad.data, base - AAD, AAD);
	} else {
		sym->aead.aad.data = base - AAD;
		sym->aead.aad.phys_addr = rte_pktmbuf_iova(s->m) - AAD;
	}
	sym->aead.digest.data = base + PAYLOAD;
	sym->aead.digest.phys_addr = rte_pktmbuf_iova_offset(s->m, PAYLOAD);
}

/* Seals `total` packets fanned out over nkeys copies. Returns busy ns (wall time
 * minus polls that moved nothing) and wall ns. */
static void run(uint32_t nkeys, uint64_t total, enum mode mode, double *busy, double *wall)
{
	struct slot *free_list[SLOTS], *batch[BURST];
	struct rte_crypto_op *ops[BURST];
	uint32_t nfree = inflight, key = 0, packet = 0, pn = 0, checked = 0;
	uint64_t posted = 0, done = 0, failed = 0, bad = 0;
	double idle = 0;
	for (uint32_t i = 0; i < inflight; i++)
		free_list[i] = &slots[i];

	double t0 = now_ns(), progress = t0;
	while (done < total) {
		double p0 = now_ns();
		if (p0 - progress > 2e9)
			DIE("%s, %u keys: stalled with %" PRIu64 " posted, %" PRIu64 " done, %" PRIu64 " failed",
			    mode_name[mode], nkeys, posted, done, failed);
		unsigned n = 0;
		while (n < BURST && nfree > 0 && posted + n < total) {
			struct slot *s = free_list[--nfree];
			int b = mode == OPEN && bad_every && (posted + n) % bad_every == bad_every - 1;
			prepare(s, key, packet, mode == OPEN ? packet : pn + packet, mode, b);
			*rte_crypto_op_ctod_offset(s->op, struct slot **, SLOT_OFFSET) = s;
			batch[n] = s;
			ops[n++] = s->op;
			if (++packet == PACKETS) {
				packet = 0;
				if (++key == nkeys)
					key = 0, pn += PACKETS;
			}
		}
		unsigned sent = n ? rte_cryptodev_enqueue_burst(dev, 0, ops, n) : 0;
		posted += sent;
		/* give back what the queue refused; they are redone with the same fields */
		for (unsigned i = n; i > sent; i--) {
			free_list[nfree++] = batch[i - 1];
			if (packet-- == 0) {
				packet = PACKETS - 1;
				if (key-- == 0)
					key = nkeys - 1, pn -= PACKETS;
			}
		}
		unsigned got = rte_cryptodev_dequeue_burst(dev, 0, ops, BURST);
		for (unsigned i = 0; i < got; i++) {
			struct slot *s = *rte_crypto_op_ctod_offset(ops[i], struct slot **, SLOT_OFFSET);
			if (s->bad) {
				bad++;
				if (ops[i]->status == RTE_CRYPTO_OP_STATUS_SUCCESS)
					DIE("open with a corrupted tag succeeded");
				failed++;
			} else if (ops[i]->status != RTE_CRYPTO_OP_STATUS_SUCCESS) {
				DIE("op failed with status %d", ops[i]->status);
			} else if (checked < CHECKS && (done + i) % 97 == 0) {
				check(s, mode), checked++;
			}
			free_list[nfree++] = s;
		}
		done += got;
		if (sent == 0 && got == 0)
			idle += now_ns() - p0;
		else
			progress = p0;
	}
	*wall = now_ns() - t0;
	*busy = *wall - idle;
	if (checked == 0)
		DIE("no outputs checked");
	if (bad)
		printf("  %" PRIu64 " corrupted tags, all reported as failed\n", bad);
}

int main(int argc, char **argv)
{
	int eal = rte_eal_init(argc, argv);
	if (eal < 0)
		DIE("EAL init failed");
	argc -= eal, argv += eal;
	uint64_t total = argc > 1 ? strtoull(argv[1], NULL, 0) : 4000000;
	if (argc > 2)
		inflight = strtoul(argv[2], NULL, 0);
	int layouts = argc > 3 ? atoi(argv[3]) : 3; /* bits: 1 in-place, 2 out-of-place, 4 open */
	aad_in_op = argc > 4 && atoi(argv[4]);
	bad_every = argc > 5 ? strtoull(argv[5], NULL, 0) : 0;
	if (inflight < 1 || inflight > SLOTS)
		DIE("in-flight ops must be 1..%d", SLOTS);
	setvbuf(stdout, NULL, _IOLBF, 0);

	if (rte_cryptodev_count() < 1)
		DIE("no cryptodev");
	struct rte_cryptodev_info info;
	rte_cryptodev_info_get(dev, &info);
	const struct rte_cryptodev_symmetric_capability *cap = rte_cryptodev_sym_capability_get(
		dev, &(struct rte_cryptodev_sym_capability_idx){.type = RTE_CRYPTO_SYM_XFORM_AEAD,
								.algo.aead = RTE_CRYPTO_AEAD_AES_GCM});
	if (cap == NULL || rte_cryptodev_sym_capability_check_aead(cap, 16, TAG, AAD, IV_LEN) != 0)
		DIE("%s: no AES-128-GCM with %d-byte AAD", info.driver_name, AAD);
	printf("device %s, max sessions %u (0 = no limit), headroom %u tailroom %u\n", info.driver_name,
	       info.sym.max_nb_sessions, info.min_mbuf_headroom_req, info.min_mbuf_tailroom_req);
	printf("features:");
	for (uint64_t f = 1; f; f <<= 1)
		if (info.feature_flags & f)
			printf(" %s", rte_cryptodev_get_feature_name(f));
	printf("\n");
	if ((layouts & 2) && !(info.feature_flags & RTE_CRYPTODEV_FF_OOP_LB_IN_LB_OUT))
		printf("note: the device does not advertise out-of-place operation\n");

	struct rte_cryptodev_config conf = {.socket_id = rte_socket_id(), .nb_queue_pairs = 1};
	if (rte_cryptodev_configure(dev, &conf) < 0)
		DIE("configure failed");
	struct rte_mempool *sess_pool = rte_cryptodev_sym_session_pool_create(
		"sess", MAX_KEYS + OPEN_KEYS, rte_cryptodev_sym_get_private_session_size(dev), 0, 0, rte_socket_id());
	struct rte_cryptodev_qp_conf qp = {.nb_descriptors = SLOTS, .mp_session = sess_pool};
	if (sess_pool == NULL || rte_cryptodev_queue_pair_setup(dev, 0, &qp, rte_socket_id()) < 0)
		DIE("queue pair setup failed");
	if (rte_cryptodev_start(dev) < 0)
		DIE("start failed");

	struct rte_mempool *op_pool = rte_crypto_op_pool_create("ops", RTE_CRYPTO_OP_TYPE_SYMMETRIC, SLOTS, 0,
								32 + 32, rte_socket_id());
	struct rte_mempool *mbuf_pool = rte_pktmbuf_pool_create("mbufs", SLOTS + PACKETS + 64, 0, 0,
								RTE_PKTMBUF_HEADROOM + 2048, rte_socket_id());
	if (op_pool == NULL || mbuf_pool == NULL)
		DIE("pool creation failed");
	for (int i = 0; i < SLOTS; i++) {
		slots[i].op = rte_crypto_op_alloc(op_pool, RTE_CRYPTO_OP_TYPE_SYMMETRIC);
		slots[i].m = rte_pktmbuf_alloc(mbuf_pool);
		if (!slots[i].op || !slots[i].m || !rte_pktmbuf_append(slots[i].m, PAYLOAD + TAG))
			DIE("slot allocation failed");
	}
	for (int p = 0; p < PACKETS; p++) {
		for (int i = 0; i < PAYLOAD; i++)
			plaintext[p][i] = (uint8_t)(p * 31 + i);
		shared[p] = rte_pktmbuf_alloc(mbuf_pool);
		/* No headroom forces the driver's gather path, which stalls (see the top);
		 * with headroom, copies in flight on one shared source corrupt each other's
		 * tags instead. */
		if (shared[p])
			shared[p]->data_off = 0;
		uint8_t *d = shared[p] ? (uint8_t *)rte_pktmbuf_append(shared[p], PAYLOAD) : NULL;
		if (d == NULL)
			DIE("shared buffer allocation failed");
		memcpy(d, plaintext[p], PAYLOAD);
	}

	/* One session per connection key, as the relay would create at handshake. */
	uint64_t seed = 0x9e3779b97f4a7c15;
	struct rte_crypto_sym_xform x = {
		.type = RTE_CRYPTO_SYM_XFORM_AEAD,
		.aead = {.op = RTE_CRYPTO_AEAD_OP_ENCRYPT,
			 .algo = RTE_CRYPTO_AEAD_AES_GCM,
			 .key = {.length = 16},
			 .iv = {.offset = IV_OFFSET, .length = IV_LEN},
			 .digest_length = TAG,
			 .aad_length = AAD},
	};
	double create_max = 0, t0 = now_ns();
	for (int k = 0; k < MAX_KEYS; k++) {
		for (int i = 0; i < 16 + IV_LEN; i++) {
			seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
			if (i < 16)
				keys[k][i] = (uint8_t)(seed >> 56);
			else
				ivs[k][i - 16] = (uint8_t)(seed >> 56);
		}
		x.aead.key.data = keys[k];
		double c0 = now_ns();
		sessions[k] = rte_cryptodev_sym_session_create(dev, &x, sess_pool);
		if (sessions[k] == NULL)
			DIE("session %d: create failed", k);
		if (now_ns() - c0 > create_max)
			create_max = now_ns() - c0;
	}
	double create = (now_ns() - t0) / MAX_KEYS;
	/* Rekey cost: free and recreate a few sessions mid-life. */
	t0 = now_ns();
	for (int k = 0; k < 256; k++) {
		rte_cryptodev_sym_session_free(dev, sessions[k]);
		x.aead.key.data = keys[k];
		if ((sessions[k] = rte_cryptodev_sym_session_create(dev, &x, sess_pool)) == NULL)
			DIE("session %d: recreate failed", k);
	}
	/* Opens: a decrypt session per key and one sealed copy of each packet. */
	x.aead.op = RTE_CRYPTO_AEAD_OP_DECRYPT;
	if ((sealed = malloc(sizeof(*sealed) * OPEN_KEYS)) == NULL)
		DIE("out of memory");
	for (int k = 0; k < OPEN_KEYS && (layouts & 4); k++) {
		x.aead.key.data = keys[k];
		if ((open_sessions[k] = rte_cryptodev_sym_session_create(dev, &x, sess_pool)) == NULL)
			DIE("decrypt session %d: create failed", k);
		for (int p = 0; p < PACKETS; p++)
			seal_ref(k, p, p, sealed[k][p]);
	}
	printf("sessions: %d created, %.1f us each (max %.1f us); free+create %.1f us\n\n", MAX_KEYS, create / 1e3,
	       create_max / 1e3, (now_ns() - t0) / 256 / 1e3);

	printf("%-19s %6s %10s %10s %14s %8s\n", "layout", "keys", "Mops/s", "Gbps", "busy ns/op", "busy %");
	static const uint32_t counts[] = {1, 16, 64, 256, 1024, 4096, 16384};
	for (enum mode mode = SEAL; mode <= OPEN; mode++)
		for (unsigned c = 0; c < sizeof(counts) / sizeof(counts[0]) && (layouts >> mode & 1); c++) {
			if (mode == OPEN && counts[c] > OPEN_KEYS)
				break;
			double busy, wall;
			run(counts[c], total, mode, &busy, &wall);
			printf("%-12s%-7s %6u %10.2f %10.1f %14.1f %8.0f\n", mode_name[mode],
			       aad_in_op ? ",aadop" : "", counts[c],
			       total / wall * 1e3, total * PAYLOAD * 8 / wall, busy / total, 100 * busy / wall);
		}
	return 0;
}
