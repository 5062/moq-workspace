/* Seal rate of the BlueField-3 AES-GCM engine when DPA threads drive it. Each DPA
 * thread owns a queue pair with the crypto bit (see mmo_probe.c), writes every
 * 64-byte request itself and polls its own completion queue; the Arm cores only set
 * up and read the counters back. Packets are 16 B AAD | 1,200 B payload | 16 B tag
 * in Arm memory, which is the only memory the engine accepts. The
 * engine overwrites each request's side record, so the thread also writes that (IV
 * and sizes, 32 bytes) into Arm memory for every request, through a FlexIO window.
 * Every configuration first seals one ring of packets and checks them against OpenSSL.
 *
 * Usage: mmo_bench [ibdev [layout [copies [stride [MODE]]]]], MODE being send, armed, arm,
 * recv netdev ib_port, or quic ... as below.
 * The layout says where each
 * request's input is, which decides who has to copy the payload for every subscriber:
 *   in-place  in the request's own buffer, which the output overwrites
 *   shared    one AAD | payload buffer that every request reads; with copies > 1,
 *             that many identical buffers, stride bytes apart and read in rotation
 *             (also for gather). Stride 1280 packs them like the packets of one object.
 *   gather    the request's own 16 B AAD, which the thread writes, then one shared
 *             payload: fan-out with a different header per copy. One indirect memory
 *             key per ring slot joins the two.
 *   apart     in the request's own buffer, with the output beside it
 * With "send" as the last argument (gather only) a thread also finishes each packet:
 * header protection with a table AES block on the DPA, then a UDP/IPv4 frame on its
 * own send queue, headers from DPA memory and ciphertext | tag from the engine's
 * output. A transmit rule drops and counts those frames, so none leaves the card;
 * installing it needs CAP_NET_RAW (run under ~/moq-caps/setpriv as gcm-sweep.sh does).
 * "recv netdev ib_port" sends one ring of 64 frames to a netdev of this card instead,
 * through an eswitch rule to its representor's port on ibdev (see rdma link), and does
 * there what a peer would: checks the checksums, removes header protection, opens the
 * packet. That also needs CAP_SYS_RAWIO.
 * "armed" instead of "send" sends the same frames as packets the Arm side has made ready:
 * AAD, IV and the whole frame header, header protection included, which it can do without
 * the ciphertext (struct row in mmo_wire.h says how). A DPA thread only posts the seal and
 * the send. Up to FEEDERS Arm threads make them ready as the rings empty; arm_ns/pkt is their
 * time in that, and Mpkts/s is theirs too where they are the slower side.
 * "arm" is the same without the DPA: the core that makes a packet ready also posts its seal
 * and its send, the same requests, from rings in Arm memory. ready_ns and post_ns are a
 * core's time for each, and cores_busy that time by the rate: what the work needs of the Arm.
 * "quic[=threads] netdev ib_port from hp cid to [hp cid to]..." (with gather 64) sends the same ring as
 * packets of real QUIC connections instead, given the address their peers know the stack by,
 * a.b.c.d:port, which the frames then come from (with the netdev's MAC if it is the netdev's
 * address, so that the peers' answers reach a socket there), and each one's header-protection key of the
 * sending direction and its peer's 11 B connection ID, in hex, and the peer's IPv4 address
 * and UDP port, a.b.c.d:port: the netdev's own address, or a neighbour's on its network,
 * which the frames reach by the card's uplink. Once set up it prints "ready" and
 * stays up until stdin ends. Each line there, "conn stream phase key iv bytes pn,pn,..." with
 * the connection's index, its stream ID for the object, its key phase, the AES-128-GCM key
 * and IV of that phase, the object's length (the first so many bytes of the shared data, up
 * to 64 frames of 1183) and the packet numbers its stack reserved, one for each frame, sends
 * the object to that connection: the line goes into a ring in Arm memory that a DPA thread
 * watches, with no call into the DPA, an entry a packet and the next copy behind it without
 * a pause. There are as many rings, a thread each, as "threads" says (1 if it is left out;
 * "armN" for N Arm cores in the threads' place), and a connection always takes the same one,
 * so its packets leave in the order given.
 * It prints "out conn" once a connection's packets have left, which is when its
 * stack may send again: it looks when it has written a line, and at a line with any
 * other word, which returns when all of them are out. The
 * packets carry that stream from offset 0 to its end, one STREAM frame each and the last
 * as short as the object leaves it, to the connection's address. The peer is whoever holds that port: see quic-open/.
 * Columns: Mseals/s and ns_to_finish (a request's time from post to completion) use
 * the host clock. by_cycles is the rate summed from each thread's own cycle count; it
 * reads 2-7% high, so the DPA counter misses some of the time a thread spends here.
 * dpa_cyc/seal is thread time per request without the idle polling, by that counter.
 * Compare with gcm-sweep.sh (the same engine driven by an Arm core, and OpenSSL). */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <pthread.h>
#include <sched.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>

#include "aes_block.h"
#include "mmo.h"

/* Threads fill hart 1 of each core, then hart 2, and so on (EU 0 is not available),
 * skipping the execution units the card refuses. */
enum { MAX_THREADS = 168, MAX_KEYS = 16384, CORES = 16, EUS_PER_CORE = 16, PILOT = 20000, FEEDERS = 8,
       ARM_RINGS = 32 };

extern flexio_func_t mmo_bench, mmo_start, mmo_spin;

static uint8_t keys[MAX_KEYS][16], *slots, *shared;
static int dst_lacks_aad;
static flexio_uintptr_t dev_hdrs;
static uint64_t spi[MAX_THREADS]; /* frames posted so far on each send queue */
static struct mlx5dv_devx_obj *counter;
static uint32_t counter_id;
static uint64_t dropped, dropped_bytes; /* what the transmit rule had counted at the last look */
/* Ethernet | IPv4 | UDP of every frame. To a MAC nobody has, unless recv replaces it. */
static uint8_t frame[FRAME_HDR - AAD] = {
	0x02, 0x4d, 0x4f, 0x51, 0x00, 0x01, 0x02, 0x4d, 0x4f, 0x51, 0x00, 0x02, 0x08, 0x00,
	0x45, 0, (20 + 8 + AAD + BENCH_PLAIN + TAG) >> 8, (20 + 8 + AAD + BENCH_PLAIN + TAG) & 0xff,
	0, 0, 0x40, 0, 64, 17, 0, 0, 10, 200, 0, 51, 10, 200, 0, 2, /* checksums: the NIC */
	0x11, 0x5b, 0x11, 0x5b, (8 + AAD + BENCH_PLAIN + TAG) >> 8, (8 + AAD + BENCH_PLAIN + TAG) & 0xff, 0, 0};
static struct bench_params params;
/* quic: the connections' header-protection keys and connection IDs, from the command line */
enum { QUIC_CONNS = 1024 };
static int quic; /* how many of them; 0 in every other mode */
static unsigned quic_rings = 1; /* threads that send for them, a ring each */
/* quic: the copies whose last packet has not been seen to leave, on each ring, oldest first:
 * whose it is, and the request number after its last. */
static struct {
	uint64_t end;
	unsigned conn;
} pending[MAX_THREADS][DEPTH + 1];
static unsigned pending_at[MAX_THREADS], pending_n[MAX_THREADS];
static int armed; /* the Arm side makes the packets ready: quic, or the benchmark's armed and arm modes */
static int by_arm; /* and Arm cores post their seals and sends, not DPA threads */
/* armed: what one connection's packets have in common */
static struct sub {
	uint8x16_t seal[11], hp[11]; /* round keys */
	uint8_t key[16], iv[12], hdr[AAD - 4], wire[FRAME_HDR - AAD];
	uint32_t key_id;
} subs[MAX_KEYS];
/* armed: what each slot's packet was made from, for the check; its connection's key may have moved on */
static struct {
	uint8_t key[16], iv[12];
	uint64_t pn;
	unsigned sub, at;
} made[MAX_THREADS][DEPTH];
static uint32_t *joins[MAX_THREADS]; /* armed: each thread's indirect keys, big-endian: one a slot, or with quic DEPTH */
static uint64_t fed[MAX_THREADS]; /* packets handed to each ring so far, as request numbers */
static uint8_t quic_hp[QUIC_CONNS][16], quic_cid[QUIC_CONNS][AAD - 5];
static uint64_t quic_to[QUIC_CONNS]; /* where each one's packets go: MAC, then UDP port */
static uint32_t quic_ip[QUIC_CONNS];
static uint32_t te[256];
static uint8_t sbox[256];
static struct bench_thread th[MAX_THREADS];
static flexio_uintptr_t dev_params, dev_th, dev_ids;
static uint64_t pi[MAX_THREADS]; /* requests posted so far on each queue pair */
static double ghz;

static double now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1e9 + ts.tv_nsec;
}

/* The header-protection key that goes with seal key i. */
static void hp_key(int i, uint8_t key[16])
{
	for (int j = 0; j < 16; j++)
		key[j] = i < quic ? quic_hp[i][j] : keys[i][15 - j];
}

/* Header protection as RFC 9001 5.4, by OpenSSL: mask = AES-ECB(hp key, first 16 ciphertext
 * bytes); 5 bits of header byte 0 and the 4 packet-number bytes are masked. */
static void unmask(int i, const uint8_t *sample, uint8_t *hdr)
{
	uint8_t hp[16], mask[32];
	int len;
	hp_key(i, hp);
	EVP_CIPHER_CTX *evp = EVP_CIPHER_CTX_new();
	if (!evp || !EVP_EncryptInit_ex(evp, EVP_aes_128_ecb(), NULL, hp, NULL) ||
	    !EVP_EncryptUpdate(evp, mask, &len, sample, 16))
		DIE("OpenSSL AES-128-ECB failed");
	EVP_CIPHER_CTX_free(evp);
	hdr[0] ^= mask[0] & 0x1f;
	for (int j = 0; j < 4; j++)
		hdr[AAD - 4 + j] ^= mask[1 + j];
}

static struct row *row_of(unsigned t, uint64_t seq)
{
	return (struct row *)(slots + (size_t)t * DEPTH * SLOT + ROWS) + seq % DEPTH;
}

static void sub_key(struct sub *s, const uint8_t key[16], const uint8_t iv[12], uint32_t key_id)
{
	uint32_t rk[AES_RK_WORDS];
	aes128_expand(sbox, key, rk);
	aese_keys(rk, s->seal);
	memcpy(s->key, key, 16), memcpy(s->iv, iv, 12);
	s->key_id = key_id;
}

static void sub_init(struct sub *s, int i, const uint8_t cid[AAD - 5])
{
	uint8_t hp[16];
	uint32_t rk[AES_RK_WORDS];
	hp_key(i, hp);
	aes128_expand(sbox, hp, rk);
	aese_keys(rk, s->hp);
	s->hdr[0] = 0x43; /* short header with a 4 B packet number */
	memcpy(s->hdr + 1, cid, AAD - 5);
	memcpy(s->wire, frame, sizeof(s->wire));
}

/* armed: makes thread t's request number seq ready: packet pn of connection s, with the plain
 * bytes at stream offset off that src joins to the slot (STREAM_HDR of them are the frame header
 * written here). The caller then moves the tail. No byte of the data is read. */
static void arm(unsigned t, uint64_t seq, const struct sub *s, uint64_t pn, uint64_t stream, uint64_t off, int fin,
		uint32_t plain, uint32_t src)
{
	uint8_t *slot = slots + ((size_t)t * DEPTH + seq % DEPTH) * SLOT, *hdr = slot + OPAQUE, *f = hdr + AAD;
	uint8_t *w = slot + WIRE, mask[16];
	const uint32_t pn4 = htobe32(pn), sizes[2] = {htobe32(TAG), htobe32(AAD)};
	const uint64_t id8 = htobe64(stream | 3ull << 62), off8 = htobe64(off | 3ull << 62);
	const uint16_t udp = htobe16(8 + AAD + plain + TAG), ip = htobe16(20 + 8 + AAD + plain + TAG);
	uint64_t iv8;

	memcpy(hdr, s->hdr, AAD - 4), memcpy(hdr + AAD - 4, &pn4, 4);
	f[0] = 0x0c | fin; /* STREAM with an offset and no length: it ends with the packet */
	memcpy(f + 1, &id8, 8), memcpy(f + 9, &off8, 8);
	/* RFC 9001 5.3: the nonce is the IV with the packet number XORed into its end */
	memcpy(&iv8, s->iv + 4, 8);
	iv8 ^= htobe64(pn);
	memset(slot, 0, 12), memcpy(slot + 12, s->iv, 4), memcpy(slot + 16, &iv8, 8), memcpy(slot + 24, sizes, 8);
	/* RFC 9001 5.4: the mask is AES(hp, the first 16 ciphertext bytes), and those are the
	 * plaintext XOR GCM's first counter block for data, AES(key, nonce | 2) */
	memcpy(mask, slot + 12, 12), memcpy(mask + 12, "\0\0\0\2", 4);
	aes128_aese(s->seal, mask);
	for (int i = 0; i < 16; i++)
		mask[i] ^= f[i];
	aes128_aese(s->hp, mask);
	memcpy(w, s->wire, FRAME_HDR - AAD), memcpy(w + 16, &ip, 2), memcpy(w + 38, &udp, 2);
	w += FRAME_HDR - AAD;
	memcpy(w, hdr, AAD);
	w[0] ^= mask[0] & 0x1f;
	for (int i = 0; i < 4; i++)
		w[AAD - 4 + i] ^= mask[1 + i];
	*row_of(t, seq) = (struct row){.key = s->key_id, .src = src, .plain = plain};
}

/* armed: keeps what the check needs of a packet arm() made. */
static void note(unsigned t, uint64_t seq, const struct sub *s, uint64_t pn, unsigned at)
{
	memcpy(made[t][seq % DEPTH].key, s->key, 16), memcpy(made[t][seq % DEPTH].iv, s->iv, 12);
	made[t][seq % DEPTH].pn = pn, made[t][seq % DEPTH].sub = s - subs, made[t][seq % DEPTH].at = at;
}

/* arm: one ring's queues, in Arm memory. Request number seq is entry seq of both. */
struct arm_cq {
	const volatile uint8_t *cqes;
	volatile uint32_t *dbr;
	uint32_t n, ci;
};
static struct arm_ring {
	struct gga_wqe *seals;
	struct send_wqe *sends;
	volatile uint32_t *seal_dbr, *send_dbr;
	volatile uint64_t *seal_bell, *send_bell;
	struct arm_cq seal_cq, send_cq;
	uint32_t qpn, sqn, nsends;
	uint64_t fed, posted, sealed, done;
	pthread_t follower;
} __attribute__((aligned(64))) arm_rings[ARM_RINGS];
static uint32_t slots_lkey; /* big-endian */

static void arm_cq_open(struct arm_cq *q, struct ibv_cq **cq, uint32_t *cqn)
{
	struct mlx5dv_cq dv = {0};
	*cq = ibv_create_cq(ctx, DEPTH, NULL, NULL, 0);
	struct mlx5dv_obj obj = {.cq = {.in = *cq, .out = &dv}};
	if (*cq == NULL || mlx5dv_init_obj(&obj, MLX5DV_OBJ_CQ) || dv.cqe_size != 64)
		DIE("cannot make a completion queue of 64 B entries (%s)", strerror(errno));
	*q = (struct arm_cq){.cqes = dv.buf, .dbr = (void *)dv.dbrec, .n = dv.cqe_cnt};
	*cqn = dv.cqn;
}

static void arm_ring_open(struct arm_ring *s)
{
	struct queue q = {0};
	struct ibv_cq *cq;
	void *mem;
	arm_cq_open(&s->seal_cq, &cq, &q.cqn);
	OK(posix_memalign(&mem, 4096, 8192));
	memset(mem, 0, 8192);
	q.umem = mlx5dv_devx_umem_reg(ctx, mem, 8192, IBV_ACCESS_LOCAL_WRITE);
	q.uar = mlx5dv_devx_alloc_uar(ctx, MLX5DV_UAR_ALLOC_TYPE_NC);
	if (!q.umem || !q.uar)
		DIE("cannot make a ring in Arm memory (%s)", strerror(errno));
	mmo_qp(&q);
	s->seals = mem, s->qpn = q.qpn, s->seal_bell = q.uar->reg_addr;
	s->seal_dbr = (uint32_t *)((uint8_t *)mem + sizeof(struct gga_wqe) * DEPTH) + 1; /* the send half */

	uint32_t cqn;
	arm_cq_open(&s->send_cq, &cq, &cqn);
	struct ibv_td_init_attr ta = {0};
	struct ibv_parent_domain_init_attr pa = {.pd = pd, .td = ibv_alloc_td(ctx, &ta)}; /* a doorbell of its own */
	struct ibv_pd *own = pa.td ? ibv_alloc_parent_domain(ctx, &pa) : NULL;
	struct ibv_qp_init_attr qa = {.send_cq = cq,
				      .recv_cq = cq,
				      .cap = {.max_send_wr = DEPTH, .max_send_sge = 2},
				      .qp_type = IBV_QPT_RAW_PACKET};
	struct ibv_qp_attr init = {.qp_state = IBV_QPS_INIT, .port_num = 1}, rtr = {.qp_state = IBV_QPS_RTR},
			   rts = {.qp_state = IBV_QPS_RTS};
	struct ibv_qp *qp = own ? ibv_create_qp(own, &qa) : NULL;
	struct mlx5dv_qp dv = {0};
	struct mlx5dv_obj obj = {.qp = {.in = qp, .out = &dv}};
	if (!qp || ibv_modify_qp(qp, &init, IBV_QP_STATE | IBV_QP_PORT) || ibv_modify_qp(qp, &rtr, IBV_QP_STATE) ||
	    ibv_modify_qp(qp, &rts, IBV_QP_STATE) || mlx5dv_init_obj(&obj, MLX5DV_OBJ_QP) || dv.sq.stride != 64)
		DIE("cannot make a raw send queue (%s); it needs CAP_NET_RAW", strerror(errno));
	s->sends = dv.sq.buf, s->nsends = dv.sq.wqe_cnt, s->sqn = qp->qp_num;
	s->send_dbr = (uint32_t *)dv.dbrec + 1, s->send_bell = dv.bf.reg;
}

/* As reap() in mmo_dev.c: the number after the last complete request, given next, the last answer. */
static uint64_t arm_reap(struct arm_cq *q, uint64_t next, const char *what)
{
	uint32_t ci = q->ci;
	for (;; ci++) {
		const volatile uint8_t *cqe = q->cqes + 64 * (ci & (q->n - 1));
		const uint8_t own = cqe[63];
		if ((own & 1) != !!(ci & q->n) || own >> 4 == 0xf)
			break;
		asm volatile("dmb oshld" ::: "memory");
		if (own >> 4)
			DIE("a %s was refused: vendor syndrome 0x%02x, syndrome 0x%02x", what, cqe[54], cqe[55]);
		next += (uint16_t)((cqe[60] << 8 | cqe[61]) + 1 - next);
	}
	if (ci != q->ci)
		*q->dbr = htobe32((q->ci = ci) & 0xffffff);
	return next;
}

static inline void ring_bell(volatile uint32_t *dbr, volatile uint64_t *bell, uint64_t next, const void *wqe)
{
	asm volatile("dmb oshst" ::: "memory");
	*dbr = htobe32(next & 0xffff);
	asm volatile("dmb oshst" ::: "memory");
	*bell = *(const uint64_t *)wqe;
	asm volatile("dsb st" ::: "memory"); /* the send queue's page is write-combining */
}

/* arm: one turn of what the DPA thread does for an armed ring, with the same requests: sends
 * what the engine has sealed and posts the seals of the packets made ready up to number tail.
 * Returns whether there was anything to do. */
static int arm_fire(unsigned t, struct arm_ring *s, uint64_t tail, uint64_t in_flight)
{
	const uint64_t before = s->posted + s->sealed + s->done, base = (uintptr_t)slots + (uint64_t)t * DEPTH * SLOT;
	const uint32_t complete = htobe32(2 << 2);
	uint64_t seq = s->sealed;
	s->sealed = arm_reap(&s->seal_cq, seq, "seal");
	if (seq != s->sealed) {
		struct send_wqe *w = NULL;
		for (; seq != s->sealed; seq++) {
			const uint64_t slot = base + seq % DEPTH * SLOT;
			w = &s->sends[seq & (s->nsends - 1)];
			*w = (struct send_wqe){
				.opcode = htobe32((uint32_t)(seq & 0xffff) << 8 | 0x0a),
				.sq_ds = htobe32(s->sqn << 8 | 4),
				.cs_flags = htobe32(0xc0000000), /* the NIC fills the IPv4 and UDP checksums */
				.seg = {{htobe32(FRAME_HDR), slots_lkey, htobe64(slot + WIRE)},
					{htobe32(row_of(t, seq)->plain + TAG), slots_lkey, htobe64(slot + DST + AAD)}}};
		}
		w->flags = complete;
		ring_bell(s->send_dbr, s->send_bell, seq, w);
	}
	s->done = arm_reap(&s->send_cq, s->done, "send");
	if (tail > s->done + in_flight)
		tail = s->done + in_flight;
	if (s->posted < tail) {
		struct gga_wqe *w = NULL;
		for (seq = s->posted; seq != tail; seq++) {
			const uint64_t slot = base + seq % DEPTH * SLOT;
			const struct row *r = row_of(t, seq);
			w = &s->seals[seq % DEPTH];
			*w = (struct gga_wqe){.opcode = htobe32(0x2f | 0x6 << 24 | (uint32_t)(seq & 0xffff) << 8),
					      .sq_ds = htobe32(s->qpn << 8 | 4),
					      .ctrl1 = htobe32(3 << 24), /* AES-GCM, encrypt */
					      .ctrl2 = r->key,
					      .opaque_lkey = slots_lkey,
					      .opaque_addr = htobe64(slot),
					      .src = {htobe32(AAD + r->plain), r->src, 0},
					      .dst = {htobe32(AAD + r->plain + TAG), slots_lkey, htobe64(slot + DST)}};
		}
		w->flags = complete;
		ring_bell(s->seal_dbr, s->seal_bell, s->posted = tail, w);
	}
	return s->posted + s->sealed + s->done != before;
}

static void pin(unsigned core)
{
	cpu_set_t set;
	CPU_ZERO(&set);
	CPU_SET(core, &set);
	OK(pthread_setaffinity_np(pthread_self(), sizeof(set), &set));
}

static inline uint64_t ticks(void)
{
	uint64_t v;
	asm volatile("isb; mrs %0, cntvct_el0" : "=r"(v));
	return v;
}

/* arm: in the place of a DPA thread, for the ring that arg is the number of, until told to stop. */
static void *arm_follow(void *arg)
{
	const unsigned t = (uintptr_t)arg;
	struct arm_ring *s = &arm_rings[t];
	volatile uint64_t *slot0 = (void *)(slots + (size_t)t * DEPTH * SLOT);
	pin(sysconf(_SC_NPROCESSORS_ONLN) - 1 - t);
	for (uint64_t halt = 0, tail = s->done; !halt || s->done != tail;) {
		halt = __atomic_load_n(&slot0[FEED / 8 + 1], __ATOMIC_ACQUIRE); /* before the tail */
		tail = __atomic_load_n(&slot0[FEED / 8], __ATOMIC_ACQUIRE);
		if (arm_fire(t, s, tail, 32))
			__atomic_store_n(&slot0[HEAD / 8], s->done, __ATOMIC_RELEASE);
	}
	return NULL;
}

/* recv, quic: the frames of the first n threads' send queues, and nothing else, leave by a port of the
 * eswitch, as FlexIO's packet_processor sample steers its own (root table, then one more):
 * those to dmac, a netdev of this card, by its representor's IB port, the rest by the uplink.
 * They are told by their queue and not by a MAC of their own, so that they can bear the
 * netdev's: a switch that meets a new source MAC may take the first frames by a slower path
 * than the rest, as the far machine's own BlueField did.
 * shortcut: a subscriber on another function of the card (the host's) is not reached; give
 * the sender the netdev's own function, where the card's bridge forwards, when one must be. */
static void forward_rule(unsigned n, const uint8_t dmac[6], uint32_t ib_port)
{
	struct {
		size_t match_sz;
		/* outer headers, destination MAC bytes 8-13; then misc, source queue bytes 65-67 */
		uint64_t match_buf[16];
	} from = {.match_sz = 128}, pair, ours = {.match_sz = 128}, near;
	uint8_t *mask = (uint8_t *)from.match_buf, *value = (uint8_t *)ours.match_buf;
	mask[65] = mask[66] = mask[67] = 0xff;
	pair = from;
	memset((uint8_t *)pair.match_buf + 8, 0xff, 6);
	struct mlx5dv_dr_domain *dom = mlx5dv_dr_domain_create(ctx, MLX5DV_DR_DOMAIN_TYPE_FDB);
	if (dom == NULL)
		DIE("cannot open the eswitch (%s); nothing was sent", strerror(errno));
	struct mlx5dv_dr_table *root = mlx5dv_dr_table_create(dom, 0), *next = mlx5dv_dr_table_create(dom, 1);
	/* criteria: 1 is the outer headers, 2 misc */
	struct mlx5dv_dr_matcher *m0 = root ? mlx5dv_dr_matcher_create(root, 0, 2, (void *)&from) : NULL;
	struct mlx5dv_dr_matcher *m1 = next ? mlx5dv_dr_matcher_create(next, 0, 3, (void *)&pair) : NULL;
	struct mlx5dv_dr_matcher *m2 = next ? mlx5dv_dr_matcher_create(next, 1, 2, (void *)&from) : NULL;
	struct mlx5dv_dr_action *to_next = next ? mlx5dv_dr_action_create_dest_table(next) : NULL;
	struct mlx5dv_dr_action *to_port = mlx5dv_dr_action_create_dest_ib_port(dom, ib_port);
	struct mlx5dv_dr_action *to_wire = mlx5dv_dr_action_create_dest_vport(dom, 0xffff); /* the uplink */
	if (!m0 || !m1 || !m2 || !to_next || !to_port || !to_wire)
		DIE("cannot set up the forwarding rules (%s); nothing was sent", strerror(errno));
	for (unsigned t = 0; t < n; t++) {
		const uint32_t sqn = th[t].sqn;
		value[65] = sqn >> 16, value[66] = sqn >> 8, value[67] = sqn;
		near = ours;
		memcpy((uint8_t *)near.match_buf + 8, dmac, 6);
		if (!mlx5dv_dr_rule_create(m1, (void *)&near, 1, &to_port) ||
		    !mlx5dv_dr_rule_create(m2, (void *)&ours, 1, &to_wire) ||
		    !mlx5dv_dr_rule_create(m0, (void *)&ours, 1, &to_next))
			DIE("cannot install the forwarding rules (%s); nothing was sent", strerror(errno));
	}
}

/* Ones-complement sum of len bytes on top of sum; 0xffff over data that holds its checksum. */
static uint32_t csum(const uint8_t *p, int len, uint32_t sum)
{
	for (int i = 0; i < len; i++)
		sum += i & 1 ? p[i] : p[i] << 8;
	while (sum >> 16)
		sum = (sum & 0xffff) + (sum >> 16);
	return sum;
}

/* recv: thread 0's DEPTH packets from number first on, as the netdev got them (IPv4 header
 * onwards). For each, what a peer does: checksums, header protection off, then open with
 * key 0 and the IV the header gives. */
static void receive(int raw, uint64_t first)
{
	const int udp_len = 8 + AAD + BENCH_PLAIN + TAG;
	uint8_t p[2048], iv[12], plain[BENCH_PLAIN + 16], seen[DEPTH] = {0};
	for (int got = 0, n; got < DEPTH; got++) {
		ssize_t len;
		do { /* skip what is not ours: other addresses or ports */
			len = recv(raw, p, sizeof(p), 0);
			if (len < 0)
				DIE("%d of %d frames arrived (%s)", got, DEPTH, strerror(errno));
		} while (len != 20 + udp_len || memcmp(p + 12, frame + 26, 12));
		uint8_t *hdr = p + 28, *ct = hdr + AAD;
		uint64_t seq;
		if (csum(p, 20, 0) != 0xffff)
			DIE("frame %d: wrong IPv4 checksum", got);
		if ((p[26] | p[27]) == 0 || csum(p + 20, udp_len, csum(p + 12, 8, 17 + udp_len)) != 0xffff)
			DIE("frame %d: UDP checksum %02x%02x is missing or wrong", got, p[26], p[27]);
		unmask(0, ct, hdr);
		memcpy(iv, hdr + 12, 4), memcpy(iv + 4, hdr, 8), memcpy(&seq, hdr, 8);
		EVP_CIPHER_CTX *evp = EVP_CIPHER_CTX_new();
		if (!evp || !EVP_DecryptInit_ex(evp, EVP_aes_128_gcm(), NULL, keys[0], iv) ||
		    !EVP_DecryptUpdate(evp, NULL, &n, hdr, AAD) || !EVP_DecryptUpdate(evp, plain, &n, ct, BENCH_PLAIN) ||
		    !EVP_CIPHER_CTX_ctrl(evp, EVP_CTRL_GCM_SET_TAG, TAG, ct + BENCH_PLAIN) ||
		    EVP_DecryptFinal_ex(evp, plain + n, &n) <= 0)
			DIE("frame %d: does not open; unprotected packet number %lu", got, (unsigned long)seq);
		EVP_CIPHER_CTX_free(evp);
		if (memcmp(plain, shared + AAD, BENCH_PLAIN) || seq - first >= DEPTH || seen[seq - first]++)
			DIE("frame %d: wrong payload or packet number %lu", got, (unsigned long)seq);
	}
}

/* Frames and bytes the transmit rule has dropped since the last call. */
static uint64_t count_dropped(uint64_t *bytes)
{
	uint8_t in[BYTES(query_flow_counter_in)] = {0}, out[BYTES(query_flow_counter_out) + BYTES(traffic_counter)];
	SET(query_flow_counter_in, in, opcode, 0x93b);
	SET(query_flow_counter_in, in, flow_counter_id, counter_id);
	if (mlx5dv_devx_obj_query(counter, in, sizeof(in), out, sizeof(out)))
		cmd_die("query flow counter", out);
	const uint8_t *c = out + BYTES(query_flow_counter_out);
	uint64_t packets = GET(traffic_counter, c, packets) - dropped, octets = GET(traffic_counter, c, octets);
	*bytes = octets - dropped_bytes;
	dropped += packets, dropped_bytes = octets;
	return packets;
}

/* Every frame this device sends to dmac is counted and dropped before it reaches a port. */
static void drop_rule(const uint8_t dmac[6])
{
	uint8_t in[BYTES(alloc_flow_counter_in)] = {0}, out[BYTES(alloc_flow_counter_out)] = {0};
	struct {
		size_t match_sz;
		uint64_t match_buf[8]; /* outer headers; the destination MAC is bytes 8-13 */
	} mask = {.match_sz = 64}, value = {.match_sz = 64};
	SET(alloc_flow_counter_in, in, opcode, 0x939);
	counter = mlx5dv_devx_obj_create(ctx, in, sizeof(in), out, sizeof(out));
	if (counter == NULL)
		cmd_die("create flow counter", out);
	counter_id = GET(alloc_flow_counter_out, out, flow_counter_id);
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

/* Starts total requests on each of the first n threads. Returns the time, for finish. */
static double start(unsigned n, uint64_t in_flight, uint64_t nkeys, uint64_t total)
{
	uint64_t ret;
	params.nkeys = nkeys, params.in_flight = in_flight, params.total = total;
	OK(flexio_host2dev_memcpy(proc, &params, sizeof(params), dev_params));
	for (unsigned t = 0; t < n; t++)
		th[t].pi = pi[t], th[t].spi = spi[t], th[t].key = t * 7919 % nkeys, th[t].done = 0;
	OK(flexio_host2dev_memcpy(proc, th, n * sizeof(*th), dev_th));
	double t0 = now_ns();
	OK(flexio_process_call(proc, &mmo_start, &ret, (uint64_t)dev_ids, (uint64_t)n));
	return t0;
}

/* Every one of the frames sent since the last call must have hit the drop rule, or it went somewhere else. */
static void all_dropped(uint64_t sent)
{
	uint64_t bytes, frames = 0;
	for (int tries = 0; counter && tries < 20 && frames < sent; tries++, usleep(50000))
		frames += count_dropped(&bytes);
	if (counter && frames != sent)
		DIE("%lu frames sent but the drop rule counted %lu", (unsigned long)sent, (unsigned long)frames);
}

/* Waits for those threads and reads their counters back: each must have completed total.
 * Returns host wall time in ns since t0, which the 1 ms polling rounds up. */
static double finish(unsigned n, uint64_t total, double t0)
{
	double wall;
	uint64_t sum = 0;
	for (int ms = 0;; ms++) {
		unsigned done = 0;
		usleep(1000);
		dev_read(dev_th, th, n * sizeof(*th));
		for (unsigned t = 0; t < n; t++)
			done += th[t].done;
		wall = now_ns() - t0;
		if (done == n)
			break;
		if (ms > 60000)
			DIE("%u of %u threads still running after a minute", n - done, n);
	}
	for (unsigned t = 0; t < n; t++) {
		const uint8_t *cqe = (const uint8_t *)&th[t].error_cqe;
		if (armed)
			total = fed[t] - pi[t];
		if (th[t].errors || th[t].completed != total)
			DIE("thread %u of %u: %lu of %lu requests completed, %lu refused; first refusal a %s, number "
			    "%lu, vendor syndrome 0x%02x, syndrome 0x%02x, side-record syndrome 0x%08x",
			    t, n, (unsigned long)th[t].completed, (unsigned long)total, (unsigned long)th[t].errors,
			    th[t].error_send ? "send" : "seal", (unsigned long)th[t].error_seq, cqe[6], cqe[7],
			    be32toh(*(uint32_t *)(slots + (t * DEPTH + th[t].error_seq % DEPTH) * SLOT)));
		pi[t] += total;
		spi[t] += params.send ? total : 0;
		sum += total;
	}
	all_dropped(sum);
	return wall;
}

static double launch(unsigned n, uint64_t in_flight, uint64_t nkeys, uint64_t total)
{
	return finish(n, total, start(n, in_flight, nkeys, total));
}

/* What request number seq of thread t seals: its side record's IV and AAD | payload. */
static void packet(unsigned t, uint64_t seq, uint8_t iv[12], uint8_t *aad_plain)
{
	iv[0] = t, iv[1] = 0x51, iv[2] = 0x49, iv[3] = 0x43;
	memcpy(iv + 4, &seq, 8);
	for (int i = 0; i < AAD + BENCH_PLAIN; i++)
		aad_plain[i] = (uint8_t)(i * 7 + 3 + seq + t);
	if (params.layout == SHARED || params.layout == GATHER) /* the copy its ring slot reads */
		memcpy(aad_plain, shared + seq % DEPTH % params.copies * params.stride, AAD + BENCH_PLAIN);
	if (params.layout == GATHER) { /* the AAD the thread writes */
		memcpy(aad_plain, &seq, 8);
		memcpy(aad_plain + 8, &th[t].salt, 8);
	}
	if (armed) { /* RFC 9001 5.3: the packet number, big-endian, ends the header and is XORed into the IV */
		const uint64_t pn = made[t][seq % DEPTH].pn;
		memcpy(aad_plain, slots + (t * DEPTH + seq % DEPTH) * SLOT + OPAQUE, AAD + STREAM_HDR);
		memcpy(aad_plain + AAD + STREAM_HDR, shared + made[t][seq % DEPTH].at * params.stride + AAD + STREAM_HDR,
		       BENCH_PLAIN - STREAM_HDR);
		memcpy(iv, made[t][seq % DEPTH].iv, 12);
		for (int i = 0; i < 8; i++)
			iv[11 - i] ^= pn >> 8 * i;
		for (int i = 0; i < 4; i++)
			aad_plain[AAD - 1 - i] = pn >> 8 * i;
	}
}

/* quic: an address on the command line into a frame's 4 B address and 2 B port. */
static void address(const char *s, void *ip, uint8_t *port)
{
	char text[16];
	unsigned p;
	if (sscanf(s, "%15[0-9.]:%u", text, &p) != 2 || p > 65535 || inet_pton(AF_INET, text, ip) != 1)
		DIE("%s is not an address, a.b.c.d:port", s);
	port[0] = p >> 8, port[1] = p;
}

static void unhex(const char *s, uint8_t *out, size_t n)
{
	if (strlen(s) != 2 * n)
		DIE("%s is not %zu hex bytes", s, n);
	for (size_t i = 0; i < n; i++)
		if (sscanf(s + 2 * i, "%2hhx", &out[i]) != 1)
			DIE("%s is not hex", s);
}

/* An indirect memory key whose address 0 is aad, AAD bytes, followed by a shared payload,
 * except for the payload's first own bytes: those follow the AAD where it is. */
static uint32_t gather_key(uint32_t lkey, const uint8_t *aad, const uint8_t *payload, int own)
{
	uint8_t in[BYTES(create_mkey_in) + 4 * BYTES(klm)] = {0}, out[BYTES(create_mkey_out)] = {0};
	uint8_t *mkc = AT(create_mkey_in, in, memory_key_mkey_entry), *klm = AT(create_mkey_in, in, klm_pas_mtt);
	SET(create_mkey_in, in, opcode, 0x200);
	SET(create_mkey_in, in, translations_octword_actual_size, 4); /* entries, in fours */
	SET(mkc, mkc, access_mode_1_0, 2);                            /* KLM */
	SET(mkc, mkc, lw, 1);
	SET(mkc, mkc, lr, 1);
	SET(mkc, mkc, qpn, 0xffffff);
	SET(mkc, mkc, pd, pdn);
	SET(mkc, mkc, translations_octword_size, 4);
	SET(mkc, mkc, len, AAD + BENCH_PLAIN);
	SET(klm, klm, byte_count, AAD + own);
	SET(klm, klm, mkey, lkey);
	SET(klm, klm, address, (uintptr_t)aad);
	klm += BYTES(klm);
	SET(klm, klm, byte_count, BENCH_PLAIN - own);
	SET(klm, klm, mkey, lkey);
	SET(klm, klm, address, (uintptr_t)payload + own);
	if (mlx5dv_devx_obj_create(ctx, in, sizeof(in), out, sizeof(out)) == NULL)
		cmd_die("create indirect memory key", out);
	return GET(create_mkey_out, out, mkey_index) << 8;
}

static void check(unsigned n, uint64_t nkeys, const uint64_t first[], const uint64_t end[]);

/* Seals each thread's next DEPTH requests from known plaintext and checks them. */
static void verify(unsigned n, uint64_t in_flight, uint64_t nkeys)
{
	uint8_t iv[12];
	uint64_t first[MAX_THREADS];
	for (unsigned t = 0; t < n; t++) {
		first[t] = pi[t];
		for (uint64_t seq = pi[t]; seq < pi[t] + DEPTH; seq++) {
			uint8_t *s = slots + (t * DEPTH + seq % DEPTH) * SLOT;
			memset(s, 0xee, 32); /* the thread has to write these; the rest stays zero */
			memset(s + 32, 0, SLOT - 32);
			if (params.layout == IN_PLACE || params.layout == APART)
				packet(t, seq, iv, s + OPAQUE);
			else if (params.layout == GATHER)
				memset(s + OPAQUE, 0xee, AAD); /* and this */
		}
	}
	launch(n, in_flight, nkeys, DEPTH);
	check(n, nkeys, first, NULL);
}

/* Compares the requests each thread completed from number first[t] on with OpenSSL: DEPTH
 * of them, or up to end[t]. For an armed one, made and its row say whose it is and how long. */
static void check(unsigned n, uint64_t nkeys, const uint64_t first[], const uint64_t end[])
{
	uint8_t iv[12], aad_plain[AAD + BENCH_PLAIN], want[BENCH_PLAIN + TAG];
	for (unsigned t = 0; t < n; t++)
		for (uint64_t seq = first[t]; seq < (end ? end[t] : first[t] + DEPTH); seq++) {
			const uint8_t *out = slots + (t * DEPTH + seq % DEPTH) * SLOT +
					     (params.layout == IN_PLACE ? OPAQUE : DST);
			const unsigned key = armed ? made[t][seq % DEPTH].sub : (t * 7919 + seq - first[t]) % nkeys;
			const int plain = armed ? (int)row_of(t, seq)->plain : BENCH_PLAIN;
			packet(t, seq, iv, aad_plain);
			gcm_seal(armed ? made[t][seq % DEPTH].key : keys[key], iv, aad_plain, plain, want);
			if (memcmp(out + AAD, want, plain + TAG))
				DIE("thread %u of %u, request %lu: output differs from OpenSSL", t, n,
				    (unsigned long)seq);
			dst_lacks_aad |= memcmp(out, aad_plain, AAD) != 0;
			if (!params.send)
				continue;
			uint8_t hdr[HDR];
			unmask(key, out + AAD, aad_plain); /* XOR: this masks */
			if (armed) /* protected before there was any ciphertext; what follows compares it with the real one's */
				memcpy(hdr + HDR - FRAME_HDR, slots + (t * DEPTH + seq % DEPTH) * SLOT + WIRE, FRAME_HDR);
			else
				dev_read(dev_hdrs + (t * DEPTH + seq % DEPTH) * HDR, hdr, HDR);
			if (memcmp(hdr + HDR - AAD, aad_plain, AAD))
				DIE("thread %u of %u, request %lu: protected header differs from OpenSSL", t, n,
				    (unsigned long)seq);
		}
}

/* Seals per second summed from each thread's own cycle count, as in aes_host.c. */
static double rate(unsigned n, uint64_t total)
{
	double r = 0;
	for (unsigned t = 0; t < n; t++)
		r += total * ghz * 1e9 / th[t].cycles;
	return r;
}

static double run(unsigned n, uint64_t in_flight, uint64_t nkeys)
{
	verify(n, in_flight, nkeys);
	launch(n, in_flight, nkeys, PILOT); /* sizes the measured run at about a second */
	uint64_t total = rate(n, PILOT) / n;
	if (total < PILOT)
		total = PILOT;
	double wall = launch(n, in_flight, nkeys, total);
	double r = n * total / wall * 1e9, busy = 0;
	for (unsigned t = 0; t < n; t++)
		busy += (double)th[t].busy / total / n;
	printf("%7u %9lu %6lu %9.2f %7.1f %9.2f %12.0f %12.0f %11.0f\n", n, (unsigned long)in_flight,
	       (unsigned long)nkeys, r / 1e6, r * BENCH_PLAIN * 8 / 1e9, rate(n, total) / 1e6,
	       wall / total * in_flight, busy, busy / ghz);
	return r;
}

/* armed, quic: empties the first n rings and has their threads watch them. */
static double watch(unsigned n, uint64_t in_flight)
{
	for (unsigned t = 0; t < n; t++) {
		volatile uint64_t *slot0 = (void *)(slots + (size_t)t * DEPTH * SLOT);
		slot0[FEED / 8] = slot0[HEAD / 8] = fed[t] = pi[t], slot0[FEED / 8 + 1] = 0;
	}
	for (unsigned t = 0; t < n && by_arm; t++)
		OK(pthread_create(&arm_rings[t].follower, NULL, arm_follow, (void *)(uintptr_t)t));
	return by_arm ? now_ns() : start(n, in_flight, 1, 0);
}

static void stop(unsigned n, double t0)
{
	for (unsigned t = 0; t < n; t++)
		((volatile uint64_t *)(slots + (size_t)t * DEPTH * SLOT + FEED))[1] = 1;
	for (unsigned t = 0; t < n && by_arm; t++)
		OK(pthread_join(arm_rings[t].follower, NULL));
	if (!by_arm)
		finish(n, 0, t0);
}

struct feeder {
	pthread_t id;
	unsigned first, step, n;
	uint64_t total, nkeys;
	int noted;
	double ns; /* spent making packets ready */
};

/* armed: keeps rings first, first + step, ... below n full until each has had total packets,
 * its keys in rotation, and waits until they are out. */
static void *feed_rings(void *arg)
{
	struct feeder *f = arg;
	for (unsigned out = 0; out < (f->n - f->first + f->step - 1) / f->step;) {
		out = 0;
		for (unsigned t = f->first; t < f->n; t += f->step) {
			volatile uint64_t *slot0 = (void *)(slots + (size_t)t * DEPTH * SLOT);
			const uint64_t end = pi[t] + f->total, head = slot0[HEAD / 8];
			uint64_t to = head + DEPTH < end ? head + DEPTH : end;
			out += head == end;
			if (to == fed[t] || (to < fed[t] + 8 && to != end))
				continue; /* not for a few at a time */
			const double t0 = now_ns();
			for (uint64_t seq = fed[t]; seq < to; seq++) {
				const struct sub *s = &subs[(t * 7919 + seq) % f->nkeys];
				const uint64_t pn = (uint64_t)t << 32 | (uint32_t)seq;
				arm(t, seq, s, pn, 3, seq * (BENCH_PLAIN - STREAM_HDR), 0, BENCH_PLAIN, joins[t][seq % DEPTH]);
				if (f->noted)
					note(t, seq, s, pn, seq % DEPTH % params.copies);
			}
			__sync_synchronize(); /* the thread must find the packets once it sees the tail */
			slot0[FEED / 8] = fed[t] = to;
			f->ns += now_ns() - t0;
		}
	}
	return NULL;
}

/* armed: sends total packets on each of n threads. Returns wall ns, and in *arm_ns the Arm's a packet. */
static double fire(unsigned n, uint64_t in_flight, uint64_t nkeys, uint64_t total, int noted, double *arm_ns)
{
	struct feeder f[FEEDERS];
	const unsigned nf = n < FEEDERS ? n : FEEDERS;
	const double t0 = watch(n, in_flight), from = now_ns();
	for (unsigned i = 0; i < nf; i++) {
		f[i] = (struct feeder){.first = i, .step = nf, .n = n, .total = total, .nkeys = nkeys, .noted = noted};
		OK(pthread_create(&f[i].id, NULL, feed_rings, &f[i]));
	}
	*arm_ns = 0;
	for (unsigned i = 0; i < nf; i++) {
		OK(pthread_join(f[i].id, NULL));
		*arm_ns += f[i].ns / (n * total);
	}
	const double wall = now_ns() - from;
	stop(n, t0);
	return wall;
}

static double run_armed(unsigned n, uint64_t in_flight, uint64_t nkeys)
{
	uint64_t first[MAX_THREADS];
	double arm_ns, busy = 0;
	memcpy(first, pi, sizeof(first));
	fire(n, in_flight, nkeys, DEPTH, 1, &arm_ns);
	check(n, nkeys, first, NULL);
	uint64_t total = PILOT / fire(n, in_flight, nkeys, PILOT, 0, &arm_ns) * 1e9; /* about a second */
	if (total < PILOT)
		total = PILOT;
	const double r = n * total / fire(n, in_flight, nkeys, total, 0, &arm_ns) * 1e9;
	for (unsigned t = 0; t < n; t++)
		busy += (double)th[t].busy / total / n;
	printf("%7u %9lu %6lu %9.2f %7.1f %12.0f %11.0f %10.0f\n", n, (unsigned long)in_flight, (unsigned long)nkeys,
	       r / 1e6, r * BENCH_PLAIN * 8 / 1e9, busy, busy / ghz, arm_ns);
	return r;
}

/* arm: one core's share of a run, rings first, first + step, ... below n: makes their packets
 * ready, as feed_rings, and posts them itself. */
struct shooter {
	pthread_t id;
	unsigned first, step, n;
	uint64_t total, nkeys, in_flight;
	int noted;
	uint64_t ready, busy; /* ticks making packets ready; and in all, but for turns with nothing to do */
} __attribute__((aligned(64)));

static void *shoot(void *arg)
{
	struct shooter *f = arg;
	uint64_t ready = 0, busy = 0, t0;
	pin(f->first);
	t0 = ticks();
	for (unsigned out = 0; out < (f->n - f->first + f->step - 1) / f->step;) {
		out = 0;
		for (unsigned t = f->first; t < f->n; t += f->step) {
			struct arm_ring *s = &arm_rings[t];
			const uint64_t end = pi[t] + f->total;
			const uint64_t to = s->done + f->in_flight < end ? s->done + f->in_flight : end;
			int did = 0;
			if (to != s->fed && (to - s->fed >= f->in_flight / 4 || to == end)) { /* not for a few at a time */
				for (uint64_t seq = s->fed; seq < to; seq++) {
					const struct sub *c = &subs[(t * 7919 + seq) % f->nkeys];
					const uint64_t pn = (uint64_t)t << 32 | (uint32_t)seq;
					arm(t, seq, c, pn, 3, seq * (BENCH_PLAIN - STREAM_HDR), 0, BENCH_PLAIN,
					    joins[t][seq % DEPTH]);
					if (f->noted)
						note(t, seq, c, pn, seq % DEPTH % params.copies);
				}
				s->fed = to, did = 1;
				ready += ticks() - t0;
			}
			did |= arm_fire(t, s, s->fed, f->in_flight);
			out += s->done == end;
			const uint64_t now = ticks();
			busy += did ? now - t0 : 0;
			t0 = now;
		}
	}
	f->ready = ready, f->busy = busy;
	return NULL;
}

/* arm: sends total packets on each of n rings from the given number of cores. Returns wall ns, and
 * the ns a packet took a core to make ready and in all. */
static double shoot_all(unsigned cores, unsigned n, uint64_t in_flight, uint64_t nkeys, uint64_t total, int noted,
			double *ready, double *busy)
{
	static struct shooter f[CORES];
	uint64_t hz;
	asm volatile("mrs %0, cntfrq_el0" : "=r"(hz));
	const double t0 = now_ns();
	for (unsigned i = 0; i < cores; i++) {
		f[i] = (struct shooter){.first = i, .step = cores, .n = n, .total = total, .nkeys = nkeys,
					.in_flight = in_flight, .noted = noted};
		OK(pthread_create(&f[i].id, NULL, shoot, &f[i]));
	}
	*ready = *busy = 0;
	for (unsigned i = 0; i < cores; i++) {
		OK(pthread_join(f[i].id, NULL));
		*ready += f[i].ready * 1e9 / hz / (n * total), *busy += f[i].busy * 1e9 / hz / (n * total);
	}
	const double wall = now_ns() - t0;
	for (unsigned t = 0; t < n; t++)
		pi[t] += total;
	all_dropped(n * total);
	return wall;
}

static void run_arm(unsigned cores, unsigned n, uint64_t in_flight, uint64_t nkeys)
{
	uint64_t first[MAX_THREADS];
	double ready, busy;
	memcpy(first, pi, sizeof(first));
	shoot_all(cores, n, in_flight, nkeys, DEPTH, 1, &ready, &busy);
	check(n, nkeys, first, NULL);
	uint64_t total = PILOT / shoot_all(cores, n, in_flight, nkeys, PILOT, 0, &ready, &busy) * 1e9; /* about a second */
	if (total < PILOT)
		total = PILOT;
	const double r = n * total / shoot_all(cores, n, in_flight, nkeys, total, 0, &ready, &busy) * 1e9;
	printf("%7u %7u %9lu %6lu %9.2f %7.1f %8.0f %8.0f %10.2f\n", cores, n, (unsigned long)in_flight,
	       (unsigned long)nkeys, r / 1e6, r * BENCH_PLAIN * 8 / 1e9, ready, busy - ready, r * busy / 1e9);
}

/* armed, arm: checks every packet of many short runs, where the others check one ring each. What a
 * race between the engine and the cores that write its input would spoil is rare. */
static void soak(void)
{
	enum { ROUNDS = 1000, RINGS = 8 };
	uint64_t first[MAX_THREADS];
	double a, b;
	for (int i = 0; i < ROUNDS; i++) {
		memcpy(first, pi, sizeof(first));
		if (by_arm)
			shoot_all(2, RINGS, 32, MAX_KEYS, DEPTH, 1, &a, &b);
		else
			fire(RINGS, 32, MAX_KEYS, DEPTH, 1, &a);
		check(RINGS, MAX_KEYS, first, NULL);
	}
	printf("%d more packets on %d rings, under %d keys, all check against OpenSSL\n", ROUNDS * RINGS * DEPTH, RINGS,
	       MAX_KEYS);
}

/* quic: says which connections' copies have left since the last look. */
static void report(void)
{
	for (unsigned r = 0; r < quic_rings; r++) {
		const uint64_t head = *(volatile uint64_t *)(slots + (size_t)r * DEPTH * SLOT + HEAD);
		for (; pending_n[r] && pending[r][pending_at[r] % (DEPTH + 1)].end <= head; pending_at[r]++, pending_n[r]--)
			printf("out %u\n", pending[r][pending_at[r] % (DEPTH + 1)].conn);
	}
}

int main(int argc, char **argv)
{
	uint64_t ret, seed = 0x9e3779b97f4a7c15;
	uint32_t ids[MAX_THREADS], *key_ids = malloc(MAX_KEYS * 4);
	struct flexio_window *window;

	setvbuf(stdout, NULL, _IOLBF, 0);
	const char *layout = argc > 2 ? argv[2] : "in-place";
	static const char *const layouts[] = {"in-place", "shared", "gather", "apart"};
	for (params.layout = 0; params.layout < 4 && strcmp(layout, layouts[params.layout]); params.layout++)
		;
	if (params.layout == 4)
		DIE("layout is in-place, shared, gather or apart");
	mmo_open(argc > 1 ? argv[1] : "mlx5_0");

	params.copies = argc > 3 ? strtoul(argv[3], NULL, 0) : 1;
	if (params.copies == 0 || params.copies > DEPTH || (params.copies & (params.copies - 1)))
		DIE("copies is a power of two up to %d", DEPTH);
	if (argc >= 12 && (argc - 9) % 3 == 0 && (!strcmp(argv[5], "quic") || !strncmp(argv[5], "quic=", 5))) {
		quic = (argc - 9) / 3; /* connections */
		if (argv[5][4]) {
			by_arm = !strncmp(argv[5] + 5, "arm", 3);
			quic_rings = strtoul(argv[5] + (by_arm ? 8 : 5), NULL, 0);
		}
	}
	if (quic > QUIC_CONNS || quic_rings == 0 || quic_rings > (by_arm ? ARM_RINGS / 4 : MAX_THREADS))
		DIE("at most %d connections, and 1 to %d threads", QUIC_CONNS, by_arm ? ARM_RINGS / 4 : MAX_THREADS);
	const char *recv_if = quic || (argc == 8 && !strcmp(argv[5], "recv")) ? argv[6] : NULL;
	int udp = -1, raw = -1;
	by_arm |= argc == 6 && !strcmp(argv[5], "arm");
	armed = quic || by_arm || (argc == 6 && !strcmp(argv[5], "armed"));
	params.send = recv_if || armed || (argc == 6 && !strcmp(argv[5], "send"));
	if (argc > 5 && (!params.send || params.layout != GATHER))
		DIE("after the stride: send, armed, arm, recv netdev ib_port, or quic[=threads] netdev ib_port from hp cid to "
		    "[hp cid to]...; all need the gather layout");
	if (quic && params.copies != DEPTH)
		DIE("quic takes %d copies: each packet's own frame", DEPTH);
	params.stride = argc > 4 ? strtoul(argv[4], NULL, 0) : SLOT;
	if (params.stride < AAD + BENCH_PLAIN || params.stride > SLOT)
		DIE("stride is %d to %d", AAD + BENCH_PLAIN, SLOT);
	const size_t bytes = (size_t)(MAX_THREADS * DEPTH + DEPTH) * SLOT; /* every slot, then the shared buffers */
	OK(posix_memalign((void **)&slots, 4096, bytes));
	struct ibv_mr *mr = ibv_reg_mr(pd, slots, bytes, IBV_ACCESS_LOCAL_WRITE);
	if (mr == NULL)
		DIE("ibv_reg_mr failed");
	shared = slots + bytes - DEPTH * SLOT;
	for (int c = 0; c < DEPTH; c++)
		for (int i = 0; i < AAD + BENCH_PLAIN; i++)
			shared[c * params.stride + i] = (uint8_t)(i * 11 + 5);
	for (int c = 0; c < DEPTH && quic; c++) /* an object: the data of one STREAM frame per packet */
		for (uint32_t len = BENCH_PLAIN - STREAM_HDR, i = 0; i < len; i++)
			shared[c * params.stride + AAD + STREAM_HDR + i] = (c * len + i) % 251;
	params.shared = (uintptr_t)shared;
	OK(flexio_window_create(proc, pd, &window));
	params.window_id = flexio_window_get_id(window), params.window_mkey = mr->lkey;
	slots_lkey = htobe32(mr->lkey);

	double t0 = now_ns();
	for (int i = 0; i < MAX_KEYS; i++) {
		for (int j = 0; j < 16; j++) {
			seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
			keys[i][j] = (uint8_t)(seed >> 56);
		}
		if (i < quic)
			unhex(argv[9 + 3 * i], quic_hp[i], 16), unhex(argv[10 + 3 * i], quic_cid[i], sizeof(quic_cid[i]));
		key_ids[i] = htobe32(dek_create(keys[i]) & 0xffffff);
	}
	printf("%d key objects created, %.1f us each\n", MAX_KEYS, (now_ns() - t0) / MAX_KEYS / 1e3);
	OK(flexio_buf_dev_alloc(proc, MAX_KEYS * 4, &params.keys));
	OK(flexio_host2dev_memcpy(proc, key_ids, MAX_KEYS * 4, params.keys));
	if (params.send) {
		static uint8_t hdrs[MAX_THREADS * DEPTH * HDR], tables[AES_TABLES_BYTES];
		uint32_t *rks = malloc(MAX_KEYS * AES_RK_WORDS * 4);
		struct flexio_mkey *mkey;
		if (recv_if) {
			/* Addressed to the netdev, and a bound port so the kernel sends no ICMP back. */
			struct ifreq ifr = {0};
			struct sockaddr_in in = {.sin_family = AF_INET, .sin_port = htons(0x115b)};
			struct sockaddr_ll ll = {.sll_family = AF_PACKET, .sll_protocol = htons(ETH_P_IP),
						 .sll_ifindex = if_nametoindex(recv_if)};
			struct timeval tv = {2, 0};
			int big = 1 << 22;
			udp = socket(AF_INET, SOCK_DGRAM, 0), raw = socket(AF_PACKET, SOCK_DGRAM, htons(ETH_P_IP));
			strncpy(ifr.ifr_name, recv_if, IFNAMSIZ - 1);
			if (udp < 0 || raw < 0 || ioctl(udp, SIOCGIFHWADDR, &ifr))
				DIE("cannot open the receiver on %s (%s)", recv_if, strerror(errno));
			memcpy(frame, ifr.ifr_hwaddr.sa_data, 6);
			OK(ioctl(udp, SIOCGIFADDR, &ifr));
			in.sin_addr = ((struct sockaddr_in *)&ifr.ifr_addr)->sin_addr;
			memcpy(frame + 30, &in.sin_addr, 4);
			setsockopt(udp, SOL_SOCKET, SO_RCVBUF, &big, sizeof(big));
			setsockopt(raw, SOL_SOCKET, SO_RCVBUF, &big, sizeof(big));
			OK(setsockopt(raw, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)));
			/* quic: the peer holds the port and does the receiving */
			if (!quic && (bind(udp, (void *)&in, sizeof(in)) || bind(raw, (void *)&ll, sizeof(ll))))
				DIE("cannot bind the receiver on %s (%s)", recv_if, strerror(errno));
			/* shortcut: a subscriber is the netdev or a neighbour of it, and its MAC is read
			 * here once; take the route's gateway, and ask again when the neighbour table
			 * changes, when subscribers are anywhere and connections last. */
			if (quic) {
				address(argv[8], frame + 26, frame + 34);
				if (!memcmp(frame + 26, &in.sin_addr, 4)) /* the netdev's address: then its MAC too */
					memcpy(frame + 6, frame, 6);
			}
			for (int i = 0; i < quic; i++) {
				struct arpreq arp = {0};
				uint8_t *to = (uint8_t *)&quic_to[i];
				memcpy(to, frame, 6);
				address(argv[11 + 3 * i], &quic_ip[i], to + 6);
				if (quic_ip[i] == in.sin_addr.s_addr)
					continue;
				arp.arp_pa.sa_family = AF_INET;
				((struct sockaddr_in *)&arp.arp_pa)->sin_addr.s_addr = quic_ip[i];
				strncpy(arp.arp_dev, recv_if, sizeof(arp.arp_dev) - 1);
				if (ioctl(udp, SIOCGARP, &arp) || !(arp.arp_flags & ATF_COM))
					DIE("%s has no entry in the neighbour table of %s: send it something first",
					    argv[11 + 3 * i], recv_if);
				memcpy(to, arp.arp_ha.sa_data, 6);
			}
		} else
			drop_rule(frame);
		aes_tables(te, sbox);
		memcpy(tables, te, sizeof(te)), memcpy(tables + sizeof(te), sbox, sizeof(sbox));
		for (int i = 0; i < (quic ? quic : MAX_KEYS) && armed; i++) {
			sub_init(&subs[i], i, quic ? quic_cid[i] : keys[i]);
			sub_key(&subs[i], keys[i], keys[MAX_KEYS - 1 - i], key_ids[i]);
			if (quic) { /* its own MAC, address and port */
				memcpy(subs[i].wire, &quic_to[i], 6), memcpy(subs[i].wire + 30, &quic_ip[i], 4);
				memcpy(subs[i].wire + 36, (uint8_t *)&quic_to[i] + 6, 2);
			}
		}
		for (int i = 0; i < MAX_KEYS; i++) {
			uint8_t hp[16];
			hp_key(i, hp);
			aes128_expand(sbox, hp, rks + AES_RK_WORDS * i);
		}
		params.aes = dev_copy(tables, sizeof(tables));
		OK(flexio_buf_dev_alloc(proc, MAX_KEYS * AES_RK_WORDS * 4, &params.hp_keys));
		OK(flexio_host2dev_memcpy(proc, rks, MAX_KEYS * AES_RK_WORDS * 4, params.hp_keys));
		for (int i = 0; i < MAX_THREADS * DEPTH; i++)
			memcpy(hdrs + i * HDR + HDR - FRAME_HDR, frame, sizeof(frame));
		dev_hdrs = dev_copy(hdrs, sizeof(hdrs));
		struct flexio_mkey_attr mattr = {
			.pd = pd, .daddr = dev_hdrs, .len = sizeof(hdrs), .access = IBV_ACCESS_LOCAL_WRITE};
		OK(flexio_device_mkey_create(proc, &mattr, &mkey));
		params.hdr_lkey = htobe32(flexio_mkey_get_id(mkey));
	}
	OK(flexio_buf_dev_alloc(proc, sizeof(params), &dev_params));
	OK(flexio_host2dev_memcpy(proc, &params, sizeof(params), dev_params)); /* total 0: a stray wake-up does nothing */
	OK(flexio_buf_dev_alloc(proc, sizeof(th), &dev_th));

	unsigned own_core = 0; /* threads that have a core to themselves */
	printf("execution units that refused a thread:");
	for (unsigned t = 0, place = 0; t < MAX_THREADS; place++) {
		struct flexio_event_handler_attr attr = {
			.host_stub_func = &mmo_bench,
			.affinity = {FLEXIO_AFFINITY_STRICT, place % CORES * EUS_PER_CORE + 1 + place / CORES}};
		struct flexio_event_handler *eh;
		struct queue q;
		if (place >= CORES * (EUS_PER_CORE - 1))
			DIE("\nonly %u threads fit", t);
		if (flexio_event_handler_create(proc, &attr, &eh)) {
			printf(" %u", attr.affinity.id);
			continue;
		}
		own_core += place < CORES;
		queue_mem(&q);
		mmo_qp(&q);
		/* A key a slot; a quic thread's slot has one for each of the object's frames, so that
		 * any packet of an object can be in any slot. One key that lists the slot's header
		 * bytes before every frame did that too, and the engine was slower the further down
		 * the list it read: at 12 threads a fifth slower from frame 50 than from frame 0. */
		const int frames = quic && t < quic_rings ? DEPTH : 1;
		static uint32_t gather[DEPTH * DEPTH];
		for (int i = 0; i < DEPTH * frames && params.layout == GATHER; i++)
			gather[i] = htobe32(gather_key(mr->lkey, slots + ((size_t)t * DEPTH + i / frames) * SLOT + OPAQUE,
						       shared + (quic ? (uint64_t)(i % frames) : i % params.copies) * params.stride + AAD,
						       armed ? STREAM_HDR : 0));
		joins[t] = malloc(DEPTH * frames * sizeof(*gather));
		memcpy(joins[t], gather, DEPTH * frames * sizeof(*gather));
		th[t] = (struct bench_thread){.params = dev_params, .ring = q.ring, .cq_ring = q.cq_ring,
					      .cq_dbr = q.cq_dbr, .qpn = q.qpn,
					      .slots = (uintptr_t)slots + (uint64_t)t * DEPTH * SLOT,
					      .lkey = htobe32(mr->lkey),
					      .salt = (uint64_t)(0x43495100 | t) << 32,
					      .gather = dev_copy(gather, DEPTH * frames * sizeof(*gather))};
		th[t].armed = armed;
		if (params.send) {
			struct flexio_wq_attr attr = {.log_wq_depth = LOG_DEPTH, .uar_id = uar_id, .pd = pd};
			struct flexio_sq *sq;
			queue_mem(&q);
			attr.wq_ring_qmem.daddr = q.ring;
			OK(flexio_sq_create(proc, NULL, q.cqn, &attr, &sq));
			th[t].sq_ring = q.ring, th[t].sq_cq_ring = q.cq_ring, th[t].sq_cq_dbr = q.cq_dbr;
			th[t].sqn = flexio_sq_get_wq_num(sq);
			th[t].hdrs = dev_hdrs + (uint64_t)t * DEPTH * HDR;
			if (by_arm && t < ARM_RINGS)
				arm_ring_open(&arm_rings[t]), th[t].sqn = arm_rings[t].sqn;
		}
		OK(flexio_host2dev_memcpy(proc, &th[t], sizeof(th[t]), dev_th + t * sizeof(th[t])));
		OK(flexio_event_handler_run(eh, dev_th + t * sizeof(th[t])));
		ids[t++] = flexio_event_handler_get_activation_id(eh);
	}
	printf("\n");
	dev_ids = dev_copy(ids, sizeof(ids));
	if (recv_if) /* only these threads send there */
		forward_rule(quic_rings, frame, strtoul(argv[7], NULL, 0));

	/* DPA clock: cycles burnt in one call against host wall time, net of an empty call. */
	double overhead = 1e300, wall;
	for (int i = 0; i < 20; i++) {
		t0 = now_ns();
		OK(flexio_process_call(proc, &mmo_spin, &ret, (uint64_t)0));
		if (now_ns() - t0 < overhead)
			overhead = now_ns() - t0;
	}
	t0 = now_ns();
	OK(flexio_process_call(proc, &mmo_spin, &ret, (uint64_t)300000000));
	wall = now_ns() - t0 - overhead;
	ghz = ret / wall;
	params.budget = quic ? UINT64_MAX : (uint64_t)(ghz * 30e9);
	printf("DPA clock %.3f GHz; %u threads, the first %u on a core each; %d B payload, %s, %lu shared cop%s %lu B apart%s\n",
	       ghz, MAX_THREADS, own_core, BENCH_PLAIN, layout, (unsigned long)params.copies,
	       params.copies == 1 ? "y" : "ies", (unsigned long)params.stride,
	       params.send ? ", header protection and send" : "");
	printf("%7s %9s %6s %9s %7s %9s %12s %12s %11s\n", "threads", "in_flight", "keys", "Mseals/s", "Gbit/s",
	       "by_cycles", "ns_to_finish", "dpa_cyc/seal", "dpa_ns/seal");

	/* Thread and in-flight scaling with one key, then key count at the fastest point. */
	if (recv_if) {
		uint64_t first = pi[0];
		int datagrams = 0;
		if (quic) {
			/* shortcut: an object is at most DEPTH packets, the frames the shared buffer holds
			 * and a slot has keys for; that is DEPTH keys a slot, so reach a larger object's
			 * frames another way (keys made as objects come, or data copied by the slot).
			 * shortcut: connections are fixed at start; copy a new one's round keys into
			 * DPA memory with a command when subscribers join a running relay.
			 * shortcut: one thread on the Arm side feeds every ring, and waits on the ring of
			 * the line it is at; feed from a thread a ring when that wait holds others up. */
			volatile uint64_t *feed[MAX_THREADS], *head[MAX_THREADS];
			uint64_t fresh = 0; /* packets since the last word that was not a line */
			unsigned conn, stream, phase, bytes, copies = 0;
			char key_hex[33], iv_hex[25];
			double first_at = 0, fill = 0;
			int got;
			for (unsigned r = 0; r < quic_rings; r++) {
				feed[r] = (void *)(slots + (size_t)r * DEPTH * SLOT + FEED);
				head[r] = (void *)(slots + (size_t)r * DEPTH * SLOT + HEAD);
			}
			t0 = watch(quic_rings, 8);
			puts("ready");
			while ((got = scanf("%u %u %u %32s %24s %u", &conn, &stream, &phase, key_hex, iv_hex, &bytes)) != EOF) {
				if (got == 0) { /* any other word: see the copies so far out, then say so */
					double waited = now_ns();
					uint64_t last[MAX_THREADS];
					if (scanf("%*s") != 0)
						break;
					for (unsigned r = 0; r < quic_rings; r++) {
						while (*head[r] != fed[r])
							if (now_ns() - waited > 5e9)
								DIE("ring %u: %lu packets not out after 5 s", r,
								    (unsigned long)(fed[r] - *head[r]));
						last[r] = fed[r] - pi[r] < DEPTH ? pi[r] : fed[r] - DEPTH; /* still in its slots */
					}
					report();
					waited = now_ns() - first_at;
					check(quic_rings, 1, last, fed);
					printf("sent %lu packets in %u copies on %u ring%s, out %.0f us after it had the first; what "
					       "each ring holds checks against OpenSSL; writing an entry took the Arm side %.0f ns\n",
					       (unsigned long)fresh, copies, quic_rings, quic_rings == 1 ? "" : "s", waited / 1e3,
					       fill / fresh);
					fresh = 0, copies = 0, fill = 0;
					continue;
				}
				const uint32_t data = BENCH_PLAIN - STREAM_HDR; /* a full frame's */
				const unsigned packets = (bytes + data - 1) / data;
				struct sub *s = &subs[conn];
				uint8_t key[16], iv[12];
				if (got != 6 || conn >= (unsigned)quic || packets == 0 || packets > DEPTH)
					DIE("a line on stdin is connection, stream, key phase, key, IV, the object's "
					    "length (1 to %u bytes), then a packet number for each %u bytes of it with commas between",
					    DEPTH * data, data);
				const unsigned r = conn % quic_rings; /* always the same, so its packets keep their order */
				unhex(key_hex, key, 16), unhex(iv_hex, iv, 12);
				s->hdr[0] = 0x43 | (phase & 1) << 2;
				if (memcmp(keys[conn], key, 16)) { /* the old key's object stays until exit */
					memcpy(keys[conn], key, 16);
					key_ids[conn] = htobe32(dek_create(key) & 0xffffff);
				}
				sub_key(s, key, iv, key_ids[conn]);
				for (unsigned c = 0; c < packets; c++) {
					const uint32_t off = c * data, len = c == packets - 1 ? bytes - off : data;
					uint64_t pn;
					double waited = now_ns();
					while (fed[r] + c - *head[r] >= DEPTH) /* the slot's last packet is not out yet */
						if (now_ns() - waited > 5e9)
							DIE("ring %u has not moved for 5 s", r);
					if (scanf(" %" SCNu64 "%*1[,\n]", &pn) != 1)
						DIE("a line on stdin ends in a packet number for each %u bytes, with commas between", data);
					note(r, fed[r] + c, s, pn, c); /* for the check, not the thread */
					waited = now_ns(); /* from here on is all a relay would do per packet */
					arm(r, fed[r] + c, s, pn, stream, off, c == packets - 1, STREAM_HDR + len,
					    joins[r][(fed[r] + c) % DEPTH * DEPTH + c]);
					__sync_synchronize(); /* the thread must find the packet once it sees the tail */
					if (fresh == 0 && c == 0)
						first_at = now_ns();
					feed[r][0] = fed[r] + c + 1;
					fill += now_ns() - waited; /* with the two clock reads, so an upper bound */
				}
				report(); /* so that at most DEPTH copies of a ring wait to be told */
				fed[r] += packets, fresh += packets, copies++;
				const unsigned at = (pending_at[r] + pending_n[r]++) % (DEPTH + 1);
				pending[r][at].end = fed[r], pending[r][at].conn = conn;
			}
			stop(quic_rings, t0);
			usleep(100000); /* the forwarding rule goes when this exits */
			return 0;
		}
		verify(1, 8, 1);
		receive(raw, first);
		usleep(100000);
		while (recv(udp, &ret, sizeof(ret), MSG_DONTWAIT) >= 0)
			datagrams++;
		printf("%d frames arrived on %s with right IPv4 and UDP checksums, and each opens with OpenSSL once\n"
		       "header protection is off; the kernel gave %d of them to a UDP socket\n",
		       DEPTH, recv_if, datagrams);
		return datagrams != DEPTH;
	}
	if (by_arm) {
		static const unsigned cores[] = {1, 2, 3, 4, 8};
		printf("\n%7s %7s %9s %6s %9s %7s %8s %8s %10s\n", "cores", "rings", "in_flight", "keys", "Mpkts/s", "Gbit/s",
		       "ready_ns", "post_ns", "cores_busy");
		for (unsigned d = 8; d <= DEPTH; d *= 2)
			run_arm(1, 1, d, 1);
		for (unsigned per = 1; per <= 4; per *= 2)
			for (unsigned c = 0; c < 5; c++)
				run_arm(cores[c], cores[c] * per, 32, 1);
		for (uint64_t k = 16; k <= MAX_KEYS; k *= 4)
			run_arm(2, 8, 32, k);
		soak();
		printf("the transmit rule dropped %lu frames, %.1f B each: all that were sent\n", (unsigned long)dropped,
		       (double)dropped_bytes / dropped);
		return 0;
	}
	if (armed) {
		static const unsigned rings[] = {1, 2, 4, 8, 12, 24, 48};
		printf("\n%7s %9s %6s %9s %7s %12s %11s %10s\n", "threads", "in_flight", "keys", "Mpkts/s", "Gbit/s",
		       "dpa_cyc/pkt", "dpa_ns/pkt", "arm_ns/pkt");
		for (uint64_t cqe = 0; cqe < 2; cqe++) {
			params.one_cqe = cqe;
			printf("%s\n", cqe ? "one completion per batch posted together:" : "a completion per request:");
			for (unsigned d = 8; d <= 32; d *= 2)
				for (unsigned c = 0; c < 7; c++)
					run_armed(rings[c], d, 1);
		}
		for (uint64_t k = 16; k <= MAX_KEYS; k *= 4)
			run_armed(8, 32, k);
		soak();
		printf("the transmit rule dropped %lu frames, %.1f B each: all that were sent\n", (unsigned long)dropped,
		       (double)dropped_bytes / dropped);
		return 0;
	}
	static const uint64_t depths[] = {1, 2, 4, 8, 16, 32};
	static const unsigned counts[] = {1, 12, 24, 48, 96, MAX_THREADS}; /* 12 cores take threads */
	unsigned best_n = 1;
	uint64_t best_depth = 1, best_cqe = 0;
	double best = 0;
	for (uint64_t one_cqe = 0; one_cqe < 2; one_cqe++) {
		params.one_cqe = one_cqe;
		printf("%s\n", one_cqe ? "one completion per batch posted together:" : "a completion per request:");
		for (unsigned d = 0; d < 6; d++)
			for (unsigned c = 0; c < 6; c++) {
				double r = run(counts[c], depths[d], 1);
				if (r > best)
					best = r, best_n = counts[c], best_depth = depths[d], best_cqe = one_cqe;
			}
	}
	params.one_cqe = best_cqe;
	printf("%s, by key count:\n", best_cqe ? "one completion per batch" : "a completion per request");
	for (uint64_t k = 16; k <= MAX_KEYS; k *= 4)
		run(best_n, best_depth, k);
	printf("every checked output %s with its AAD\n", dst_lacks_aad ? "does NOT start" : "starts");
	if (params.send)
		printf("the transmit rule dropped %lu frames, %.1f B each: all that were sent\n", (unsigned long)dropped,
		       (double)dropped_bytes / dropped);
	return 0; /* closing the device context frees every object created above */
}
