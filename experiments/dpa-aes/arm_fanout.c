/* The Arm cores' side of the comparison with mmo_bench's "gather ... send": the same
 * fan-out packet, built and sent by Arm threads alone, with no engine and no DPA. Each
 * thread is pinned to a core, seals its own 16 B header + a shared 1,200 B payload with
 * OpenSSL (ARMv8 AES and PMULL), applies header protection with one more AES block, and
 * sends the 1,274 B UDP/IPv4 frame on its own raw Ethernet queue pair. Header, IV, key
 * rotation and frame are mmo_bench's, and so is the transmit rule that counts and drops
 * the frames, so none leaves the card. Every configuration first builds one ring of
 * packets and checks them against a fresh OpenSSL context per packet.
 *
 * Usage: arm_fanout [ibdev [copies [stride]]]   (mlx5_0, 16, 1280); needs CAP_NET_RAW.
 * Raw queue pairs go on IB port 1 of ibdev. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <infiniband/mlx5dv.h>
#include <infiniband/verbs.h>
#include <openssl/evp.h>

#include "mmo_wire.h"

#define DIE(...) (fprintf(stderr, __VA_ARGS__), fputc('\n', stderr), exit(1))

enum {
	MAX_THREADS = 16,
	MAX_KEYS = 16384,
	MAX_BURST = 32,
	RING = 256, /* frames a thread has room for; one is reused when its send has completed */
	ROOM = 2048,
	FRAME = FRAME_HDR + BENCH_PLAIN + TAG,
};

struct worker {
	unsigned t;
	struct ibv_qp *qp;
	struct ibv_cq *cq;
	struct ibv_mr *mr;
	uint8_t *frames;
	EVP_CIPHER_CTX **gcm, **ecb; /* per key, made on first use and kept */
	unsigned nctx;
	uint64_t seq; /* packets built so far */
	/* one run's results */
	uint64_t sent;
	double elapsed, crypto, send; /* ns: in all, sealing and header protection, posting and waiting */
};

static struct ibv_context *ctx;
static uint8_t keys[MAX_KEYS][16], *shared;
static uint64_t copies = 16, stride = 1280;
static struct mlx5dv_devx_obj *counter;
static uint8_t counter_id[4];
static uint64_t dropped, dropped_bytes;
static struct worker workers[MAX_THREADS];
/* one run */
static unsigned nkeys, burst;
static uint64_t limit; /* packets per thread, or until stop */
static volatile int stop;
static pthread_barrier_t gate;

/* Ethernet | IPv4 | UDP of every frame, as in mmo_bench: to a MAC nobody has. */
static const uint8_t frame[FRAME_HDR - AAD] = {
	0x02, 0x4d, 0x4f, 0x51, 0x00, 0x01, 0x02, 0x4d, 0x4f, 0x51, 0x00, 0x02, 0x08, 0x00,
	0x45, 0, (20 + 8 + AAD + BENCH_PLAIN + TAG) >> 8, (20 + 8 + AAD + BENCH_PLAIN + TAG) & 0xff,
	0, 0, 0x40, 0, 64, 17, 0, 0, 10, 200, 0, 51, 10, 200, 0, 2, /* checksums: the NIC */
	0x11, 0x5b, 0x11, 0x5b, (8 + AAD + BENCH_PLAIN + TAG) >> 8, (8 + AAD + BENCH_PLAIN + TAG) & 0xff, 0, 0};

static double now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1e9 + ts.tv_nsec;
}

/* Packet number seq of thread t as mmo_bench's gather layout has it: the header, which
 * is the AAD, and the IV. */
static void ident(unsigned t, uint64_t seq, uint8_t hdr[AAD], uint8_t iv[12])
{
	const uint8_t salt[4] = {t, 0x51, 0x49, 0x43};
	memcpy(hdr, &seq, 8), memset(hdr + 8, 0, 4), memcpy(hdr + 12, salt, 4);
	memcpy(iv, salt, 4), memcpy(iv + 4, &seq, 8);
}

static const uint8_t *key_of(unsigned t, uint64_t seq)
{
	return keys[(t * 7919 + seq) % nkeys];
}

static const uint8_t *payload(uint64_t seq)
{
	return shared + (seq & (copies - 1)) * stride + AAD;
}

static void hp_key(const uint8_t *key, uint8_t hp[16])
{
	for (int j = 0; j < 16; j++)
		hp[j] = key[15 - j];
}

/* Header protection as RFC 9001 5.4: 5 bits of byte 0 and the 4 packet-number bytes. */
static void protect(uint8_t *hdr, const uint8_t *mask)
{
	hdr[0] ^= mask[0] & 0x1f;
	for (int j = 0; j < 4; j++)
		hdr[AAD - 4 + j] ^= mask[1 + j];
}

/* What the packet must be, header | ciphertext | tag, from contexts made for it alone. */
static void reference(unsigned t, uint64_t seq, uint8_t *out)
{
	uint8_t iv[12], hp[16], mask[32];
	int l;
	EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
	ident(t, seq, out, iv);
	hp_key(key_of(t, seq), hp);
	if (!c || !EVP_EncryptInit_ex(c, EVP_aes_128_gcm(), NULL, key_of(t, seq), iv) ||
	    !EVP_EncryptUpdate(c, NULL, &l, out, AAD) ||
	    !EVP_EncryptUpdate(c, out + AAD, &l, payload(seq), BENCH_PLAIN) ||
	    !EVP_EncryptFinal_ex(c, out + AAD + l, &l) ||
	    !EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_GET_TAG, TAG, out + AAD + BENCH_PLAIN) || !EVP_CIPHER_CTX_reset(c) ||
	    !EVP_EncryptInit_ex(c, EVP_aes_128_ecb(), NULL, hp, NULL) || !EVP_EncryptUpdate(c, mask, &l, out + AAD, 16))
		DIE("OpenSSL failed");
	EVP_CIPHER_CTX_free(c);
	protect(out, mask);
}

/* Completions: each is the last send of a burst and carries the burst's size. */
static uint64_t reap(struct worker *w)
{
	struct ibv_wc wc[16];
	uint64_t done = 0;
	int n = ibv_poll_cq(w->cq, 16, wc);
	if (n < 0)
		DIE("ibv_poll_cq failed");
	for (int i = 0; i < n; i++) {
		if (wc[i].status != IBV_WC_SUCCESS)
			DIE("thread %u: send failed: %s", w->t, ibv_wc_status_str(wc[i].status));
		done += wc[i].wr_id;
	}
	return done;
}

static void *work(void *arg)
{
	struct worker *w = arg;
	struct ibv_send_wr wr[MAX_BURST], *bad;
	struct ibv_sge sg[MAX_BURST];
	cpu_set_t set;
	CPU_ZERO(&set);
	CPU_SET(w->t, &set);
	if (pthread_setaffinity_np(pthread_self(), sizeof(set), &set))
		DIE("cannot pin a thread to core %u", w->t);
	for (; w->nctx < nkeys; w->nctx++) {
		uint8_t hp[16];
		EVP_CIPHER_CTX *g = w->gcm[w->nctx] = EVP_CIPHER_CTX_new(), *e = w->ecb[w->nctx] = EVP_CIPHER_CTX_new();
		hp_key(keys[w->nctx], hp);
		if (!g || !e || !EVP_EncryptInit_ex(g, EVP_aes_128_gcm(), NULL, keys[w->nctx], NULL) ||
		    !EVP_EncryptInit_ex(e, EVP_aes_128_ecb(), NULL, hp, NULL))
			DIE("OpenSSL failed");
	}
	uint64_t posted = 0, completed = 0, key = (w->t * 7919 + w->seq) % nkeys;
	double crypto = 0, send = 0;
	pthread_barrier_wait(&gate);
	double t0 = now_ns(), a = t0, b;
	while (posted < limit && !stop) {
		unsigned n = limit - posted < burst ? limit - posted : burst;
		while (posted + n - completed > RING) /* the frames these would overwrite are still going out */
			completed += reap(w);
		b = now_ns(), send += b - a;
		for (unsigned i = 0; i < n; i++, key = key + 1 == nkeys ? 0 : key + 1) {
			uint64_t seq = w->seq + posted + i;
			uint8_t *f = w->frames + seq % RING * ROOM, *h = f + FRAME_HDR - AAD, iv[12], mask[32];
			EVP_CIPHER_CTX *g = w->gcm[key];
			int l;
			ident(w->t, seq, h, iv);
			if (!EVP_EncryptInit_ex(g, NULL, NULL, NULL, iv) || !EVP_EncryptUpdate(g, NULL, &l, h, AAD) ||
			    !EVP_EncryptUpdate(g, h + AAD, &l, payload(seq), BENCH_PLAIN) ||
			    !EVP_EncryptFinal_ex(g, h + AAD + l, &l) ||
			    !EVP_CIPHER_CTX_ctrl(g, EVP_CTRL_GCM_GET_TAG, TAG, h + AAD + BENCH_PLAIN) ||
			    !EVP_EncryptUpdate(w->ecb[key], mask, &l, h + AAD, 16))
				DIE("OpenSSL failed");
			protect(h, mask);
			sg[i] = (struct ibv_sge){(uintptr_t)f, FRAME, w->mr->lkey};
			wr[i] = (struct ibv_send_wr){.wr_id = n,
						     .next = i + 1 < n ? &wr[i + 1] : NULL,
						     .sg_list = &sg[i],
						     .num_sge = 1,
						     .opcode = IBV_WR_SEND,
						     /* the NIC fills the IPv4 and UDP checksums; one completion a burst */
						     .send_flags = IBV_SEND_IP_CSUM | (i + 1 == n ? IBV_SEND_SIGNALED : 0)};
		}
		a = now_ns(), crypto += a - b;
		if (ibv_post_send(w->qp, wr, &bad))
			DIE("thread %u: ibv_post_send failed (%s)", w->t, strerror(errno));
		posted += n;
		completed += reap(w);
	}
	while (completed < posted)
		completed += reap(w);
	b = now_ns();
	w->elapsed = b - t0, w->crypto = crypto, w->send = send + b - a, w->sent = posted, w->seq += posted;
	return NULL;
}

/* Frames the transmit rule has dropped since the last call. QUERY_FLOW_COUNTER, laid out
 * as in mlx5_ifc_subset.h: the ID at byte 28; packets and octets at bytes 16 and 24. */
static uint64_t count_dropped(void)
{
	uint8_t in[32] = {0x09, 0x3b}, out[32] = {0};
	memcpy(in + 28, counter_id, 4);
	if (mlx5dv_devx_obj_query(counter, in, sizeof(in), out, sizeof(out)))
		DIE("cannot read the flow counter (%s)", strerror(errno));
	uint64_t packets = be64toh(*(uint64_t *)(out + 16)) - dropped;
	dropped += packets, dropped_bytes = be64toh(*(uint64_t *)(out + 24));
	return packets;
}

/* Every frame this device sends to dmac is counted and dropped before it reaches a port. */
static void drop_rule(const uint8_t dmac[6])
{
	struct {
		size_t match_sz;
		uint64_t match_buf[8]; /* outer headers; the destination MAC is bytes 8-13 */
	} mask = {.match_sz = 64}, value = {.match_sz = 64};
	uint8_t in[16] = {0x09, 0x39}, out[16] = {0}; /* ALLOC_FLOW_COUNTER; the ID comes back at byte 8 */
	counter = mlx5dv_devx_obj_create(ctx, in, sizeof(in), out, sizeof(out));
	if (counter == NULL)
		DIE("cannot create a flow counter (%s)", strerror(errno));
	memcpy(counter_id, out + 8, 4);
	memset((uint8_t *)mask.match_buf + 8, 0xff, 6);
	memcpy((uint8_t *)value.match_buf + 8, dmac, 6);
	struct mlx5dv_flow_matcher_attr mattr = {.type = IBV_FLOW_ATTR_NORMAL,
						 .match_criteria_enable = 1, /* outer headers */
						 .match_mask = (void *)&mask,
						 .comp_mask = MLX5DV_FLOW_MATCHER_MASK_FT_TYPE,
						 .ft_type = MLX5DV_FLOW_TABLE_TYPE_NIC_TX};
	struct mlx5dv_flow_action_attr actions[] = {{.type = MLX5DV_FLOW_ACTION_COUNTERS_DEVX, .obj = counter},
						    {.type = MLX5DV_FLOW_ACTION_DROP}};
	struct mlx5dv_flow_matcher *matcher = mlx5dv_create_flow_matcher(ctx, &mattr);
	if (matcher == NULL || mlx5dv_create_flow(matcher, (void *)&value, 2, actions) == NULL)
		DIE("cannot install the transmit drop rule (%s); nothing was sent", strerror(errno));
}

/* Runs n threads: each sends per packets, or with per 0 as many as it can in ms. Dies
 * unless the drop rule counted every frame. Returns packets per second. */
static double launch(unsigned n, unsigned b, unsigned k, uint64_t per, int ms)
{
	pthread_t tid[MAX_THREADS];
	double r = 0;
	uint64_t sent = 0, frames = 0;
	nkeys = k, burst = b, limit = per ? per : UINT64_MAX, stop = 0;
	pthread_barrier_init(&gate, NULL, n + 1);
	for (unsigned t = 0; t < n; t++)
		if (pthread_create(&tid[t], NULL, work, &workers[t]))
			DIE("pthread_create failed");
	pthread_barrier_wait(&gate);
	if (!per)
		usleep(ms * 1000), stop = 1;
	for (unsigned t = 0; t < n; t++) {
		pthread_join(tid[t], NULL);
		sent += workers[t].sent, r += workers[t].sent / workers[t].elapsed * 1e9;
	}
	pthread_barrier_destroy(&gate);
	for (int tries = 0; tries < 20 && frames < sent; tries++, usleep(50000))
		frames += count_dropped();
	if (frames != sent)
		DIE("%lu frames sent but the drop rule counted %lu; stopping", (unsigned long)sent, (unsigned long)frames);
	return r;
}

static void run(unsigned n, unsigned b, unsigned k)
{
	uint8_t want[AAD + BENCH_PLAIN + TAG];
	uint64_t first[MAX_THREADS];
	double crypto = 0, send = 0;
	for (unsigned t = 0; t < n; t++)
		first[t] = workers[t].seq;
	launch(n, b, k, RING, 0); /* one ring each, left in place to be checked */
	for (unsigned t = 0; t < n; t++)
		for (uint64_t seq = first[t]; seq < first[t] + RING; seq++) {
			reference(t, seq, want);
			if (memcmp(workers[t].frames + seq % RING * ROOM + FRAME_HDR - AAD, want, sizeof(want)))
				DIE("thread %u of %u, packet %lu: differs from a fresh OpenSSL context", t, n,
				    (unsigned long)seq);
		}
	double r = launch(n, b, k, 0, 1000);
	for (unsigned t = 0; t < n; t++)
		crypto += workers[t].crypto / workers[t].sent / n, send += workers[t].send / workers[t].sent / n;
	printf("%7u %6u %6u %9.2f %7.1f %11.0f %10.0f %8.0f\n", n, b, k, r / 1e6, r * BENCH_PLAIN * 8 / 1e9, n / r * 1e9,
	       crypto, send);
}

int main(int argc, char **argv)
{
	const char *name = argc > 1 ? argv[1] : "mlx5_0";
	uint64_t seed = 0x9e3779b97f4a7c15;
	struct ibv_device **list = ibv_get_device_list(NULL);
	struct mlx5dv_context_attr dv = {.flags = MLX5DV_CONTEXT_FLAGS_DEVX};

	setvbuf(stdout, NULL, _IOLBF, 0);
	copies = argc > 2 ? strtoul(argv[2], NULL, 0) : 16;
	stride = argc > 3 ? strtoul(argv[3], NULL, 0) : 1280;
	if (copies == 0 || copies > DEPTH || (copies & (copies - 1)) || stride < AAD + BENCH_PLAIN || stride > SLOT)
		DIE("copies is a power of two up to %d, stride %d to %d", DEPTH, AAD + BENCH_PLAIN, SLOT);
	for (int i = 0; list && list[i] && !ctx; i++)
		if (!strcmp(ibv_get_device_name(list[i]), name))
			ctx = mlx5dv_open_device(list[i], &dv);
	struct ibv_pd *pd = ctx ? ibv_alloc_pd(ctx) : NULL;
	if (pd == NULL)
		DIE("cannot open %s", name);
	for (int i = 0; i < MAX_KEYS; i++)
		for (int j = 0; j < 16; j++) {
			seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
			keys[i][j] = (uint8_t)(seed >> 56);
		}
	shared = malloc(DEPTH * SLOT);
	for (unsigned c = 0; c < copies; c++)
		for (int i = 0; i < AAD + BENCH_PLAIN; i++)
			shared[c * stride + i] = (uint8_t)(i * 11 + 5);
	drop_rule(frame);

	for (unsigned t = 0; t < MAX_THREADS; t++) {
		struct worker *w = &workers[t];
		w->t = t;
		w->gcm = malloc(MAX_KEYS * sizeof(*w->gcm)), w->ecb = malloc(MAX_KEYS * sizeof(*w->ecb));
		if (posix_memalign((void **)&w->frames, 4096, RING * ROOM))
			DIE("out of memory");
		for (int i = 0; i < RING; i++)
			memcpy(w->frames + i * ROOM, frame, sizeof(frame));
		w->mr = ibv_reg_mr(pd, w->frames, RING * ROOM, 0);
		w->cq = ibv_create_cq(ctx, RING, NULL, NULL, 0);
		struct ibv_qp_init_attr qa = {.send_cq = w->cq,
					      .recv_cq = w->cq,
					      .cap = {.max_send_wr = RING, .max_send_sge = 1},
					      .qp_type = IBV_QPT_RAW_PACKET};
		struct ibv_qp_attr init = {.qp_state = IBV_QPS_INIT, .port_num = 1}, rtr = {.qp_state = IBV_QPS_RTR},
				   rts = {.qp_state = IBV_QPS_RTS};
		w->qp = w->mr && w->cq ? ibv_create_qp(pd, &qa) : NULL;
		if (w->qp == NULL || ibv_modify_qp(w->qp, &init, IBV_QP_STATE | IBV_QP_PORT) ||
		    ibv_modify_qp(w->qp, &rtr, IBV_QP_STATE) || ibv_modify_qp(w->qp, &rts, IBV_QP_STATE))
			DIE("cannot make raw queue pair %u (%s); it needs CAP_NET_RAW", t, strerror(errno));
	}

	/* Eight frames first: launch dies unless the drop rule counted them all. */
	launch(1, 8, 1, 8, 0);
	printf("%ld Arm cores; %d B payload, %lu shared cop%s %lu B apart, sealed and header-protected by OpenSSL, sent\n",
	       sysconf(_SC_NPROCESSORS_ONLN), BENCH_PLAIN, (unsigned long)copies, copies == 1 ? "y" : "ies",
	       (unsigned long)stride);
	printf("%7s %6s %6s %9s %7s %11s %10s %8s\n", "threads", "burst", "keys", "Mpkts/s", "Gbit/s", "core_ns/pkt",
	       "crypto_ns", "send_ns");
	static const unsigned counts[] = {1, 2, 4, 8, 12, 16}, bursts[] = {1, 8, 32};
	for (unsigned b = 0; b < 3; b++)
		for (unsigned c = 0; c < 6; c++)
			run(counts[c], bursts[b], 1);
	for (unsigned k = 16; k <= MAX_KEYS; k *= 4)
		run(16, 32, k), run(1, 32, k);
	printf("the transmit rule dropped %lu frames, %.1f B each: all that were sent\n", (unsigned long)dropped,
	       (double)dropped_bytes / dropped);
	return 0;
}
