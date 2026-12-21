/* Seal rate of the BlueField-3 AES-GCM engine when DPA threads drive it. Each DPA
 * thread owns a queue pair with the crypto bit (see mmo_probe.c), writes every
 * 64-byte request itself and polls its own completion queue; the Arm cores only set
 * up and read the counters back. Packets are 16 B AAD | 1,200 B payload | 16 B tag
 * in Arm memory, which is the only memory the engine accepts. The
 * engine overwrites each request's side record, so the thread also writes that (IV
 * and sizes, 32 bytes) into Arm memory for every request, through a FlexIO window.
 * Every configuration first seals one ring of packets and checks them against OpenSSL.
 *
 * Usage: mmo_bench [ibdev [layout [copies [stride [send | recv netdev ib_port | quic ...]]]]]   (mlx5_0, in-place, 1, 4096).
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
 * to 64 frames of 1192) and the packet numbers its stack reserved, one for each frame, sends
 * the object to that connection: the line goes into a ring in Arm memory that a DPA thread
 * watches, with no call into the DPA, an entry a packet and the next copy behind it without
 * a pause. There are as many rings, a thread each, as "threads" says (1 if it is left out),
 * and a connection always takes the same one, so its packets leave in the order given. It prints "out conn" once a connection's packets have left, which is when its
 * stack may send again: it looks when it has written a line, and at a line with any
 * other word, which returns when all of them are out. The
 * packets carry that stream from offset 0 to its end, one STREAM frame each and the last
 * as short as the object leaves it, to the connection's address. The peer is whoever holds that port: see quic-open/.
 * Columns: Mseals/s and ns_to_finish (a request's time from post to completion) use
 * the host clock. by_cycles is the rate summed from each thread's own cycle count; it
 * reads 2-7% high, so the DPA counter misses some of the time a thread spends here.
 * dpa_cyc/seal is thread time per request without the idle polling, by that counter.
 * Compare with gcm-sweep.sh (the same engine driven by an Arm core, and OpenSSL). */
#include <arpa/inet.h>
#include <errno.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>

#include "aes_block.h"
#include "mmo.h"

/* Threads fill hart 1 of each core, then hart 2, and so on (EU 0 is not available),
 * skipping the execution units the card refuses. */
enum { MAX_THREADS = 168, MAX_KEYS = 16384, CORES = 16, EUS_PER_CORE = 16, PILOT = 20000 };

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
/* quic: the key each slot's request was sealed under; its connection's may have moved on */
static uint8_t sealed_under[MAX_THREADS][DEPTH][16];
static uint64_t fed[MAX_THREADS]; /* packets handed to each ring so far, as request numbers */
static uint8_t quic_hp[QUIC_CONNS][16], quic_cid[QUIC_CONNS][AAD - 5];
static uint64_t quic_to[QUIC_CONNS]; /* where each one's packets go, as quic_desc has it */
static uint32_t quic_ip[QUIC_CONNS];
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

/* Waits for those threads and reads their counters back: each must have completed total.
 * Returns host wall time in ns since t0, which the 1 ms polling rounds up. */
static double finish(unsigned n, uint64_t total, double t0)
{
	double wall;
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
		if (quic)
			total = fed[t] - pi[t];
		if (th[t].errors || th[t].completed != total)
			DIE("thread %u of %u: %lu of %lu requests completed, %lu refused; first refusal a %s, number "
			    "%lu, vendor syndrome 0x%02x, syndrome 0x%02x, side-record syndrome 0x%08x",
			    t, n, (unsigned long)th[t].completed, (unsigned long)total, (unsigned long)th[t].errors,
			    th[t].error_send ? "send" : "seal", (unsigned long)th[t].error_seq, cqe[6], cqe[7],
			    be32toh(*(uint32_t *)(slots + (t * DEPTH + th[t].error_seq % DEPTH) * SLOT)));
		pi[t] += total;
		spi[t] += params.send ? total : 0;
	}
	if (counter) { /* every frame must have hit the drop rule, or it went somewhere else */
		uint64_t bytes, frames = 0;
		for (int tries = 0; tries < 20 && frames < n * total; tries++, usleep(50000))
			frames += count_dropped(&bytes);
		if (frames != n * total)
			DIE("%lu frames sent but the drop rule counted %lu", (unsigned long)(n * total),
			    (unsigned long)frames);
	}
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
	if (quic) { /* RFC 9001 5.3: the packet number, big-endian, ends the header and is XORed into the IV */
		const struct quic_desc *d = (const void *)(slots + (t * DEPTH + seq % DEPTH) * SLOT + DESC);
		memcpy(aad_plain + AAD, shared + d->at * params.stride + AAD, BENCH_PLAIN); /* the frame it asked for */
		memcpy(aad_plain + AAD, &d->frame, 8);
		memcpy(iv, &d->iv4, 4);
		memcpy(iv + 4, &d->iv8, 8);
		memcpy(aad_plain, d->hdr, AAD);
		for (int i = 0; i < 8; i++)
			iv[11 - i] ^= d->pn >> 8 * i;
		for (int i = 0; i < 4; i++)
			aad_plain[AAD - 1 - i] = d->pn >> 8 * i;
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
 * of them, or up to end[t]. A quic request says in its slot whose it is and how long. */
static void check(unsigned n, uint64_t nkeys, const uint64_t first[], const uint64_t end[])
{
	uint8_t iv[12], aad_plain[AAD + BENCH_PLAIN], want[BENCH_PLAIN + TAG];
	for (unsigned t = 0; t < n; t++)
		for (uint64_t seq = first[t]; seq < (end ? end[t] : first[t] + DEPTH); seq++) {
			const uint8_t *out = slots + (t * DEPTH + seq % DEPTH) * SLOT +
					     (params.layout == IN_PLACE ? OPAQUE : DST);
			const struct quic_desc *d = (const void *)(slots + (t * DEPTH + seq % DEPTH) * SLOT + DESC);
			const unsigned key = quic ? d->hp : (t * 7919 + seq - first[t]) % nkeys;
			const int plain = quic ? quic_plain(d->frame) : BENCH_PLAIN;
			packet(t, seq, iv, aad_plain);
			gcm_seal(quic ? sealed_under[t][seq % DEPTH] : keys[key], iv, aad_plain, plain, want);
			if (memcmp(out + AAD, want, plain + TAG))
				DIE("thread %u of %u, request %lu: output differs from OpenSSL", t, n,
				    (unsigned long)seq);
			dst_lacks_aad |= memcmp(out, aad_plain, AAD) != 0;
			if (!params.send)
				continue;
			uint8_t hdr[HDR];
			unmask(key, out + AAD, aad_plain); /* XOR: this masks */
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
		if (argv[5][4])
			quic_rings = strtoul(argv[5] + 5, NULL, 0);
	}
	if (quic > QUIC_CONNS || quic_rings == 0 || quic_rings > MAX_THREADS)
		DIE("at most %d connections, and 1 to %d threads", QUIC_CONNS, MAX_THREADS);
	const char *recv_if = quic || (argc == 8 && !strcmp(argv[5], "recv")) ? argv[6] : NULL;
	int udp = -1, raw = -1;
	params.send = recv_if || (argc == 6 && !strcmp(argv[5], "send"));
	if (argc > 5 && (!params.send || params.layout != GATHER))
		DIE("after the stride: send, recv netdev ib_port, or quic[=threads] netdev ib_port from hp cid to [hp cid "
		    "to]...; all need the gather layout");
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
		for (uint32_t len = BENCH_PLAIN - 8, i = 0; i < len; i++)
			shared[c * params.stride + AAD + 8 + i] = (c * len + i) % 251;
	params.shared = (uintptr_t)shared;
	OK(flexio_window_create(proc, pd, &window));
	params.window_id = flexio_window_get_id(window), params.window_mkey = mr->lkey;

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
		static uint32_t te[256];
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
		aes_tables(te, tables + sizeof(te));
		memcpy(tables, te, sizeof(te));
		for (int i = 0; i < MAX_KEYS; i++) {
			uint8_t hp[16];
			hp_key(i, hp);
			aes128_expand(tables + sizeof(te), hp, rks + AES_RK_WORDS * i);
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
						       quic ? 8 : 0));
		th[t] = (struct bench_thread){.params = dev_params, .ring = q.ring, .cq_ring = q.cq_ring,
					      .cq_dbr = q.cq_dbr, .qpn = q.qpn,
					      .slots = (uintptr_t)slots + (uint64_t)t * DEPTH * SLOT,
					      .lkey = htobe32(mr->lkey),
					      .salt = (uint64_t)(0x43495100 | t) << 32,
					      .gather = dev_copy(gather, DEPTH * frames * sizeof(*gather))};
		th[t].quic = quic && t < quic_rings;
		if (params.send) {
			struct flexio_wq_attr attr = {.log_wq_depth = LOG_DEPTH, .uar_id = uar_id, .pd = pd};
			struct flexio_sq *sq;
			queue_mem(&q);
			attr.wq_ring_qmem.daddr = q.ring;
			OK(flexio_sq_create(proc, NULL, q.cqn, &attr, &sq));
			th[t].sq_ring = q.ring, th[t].sq_cq_ring = q.cq_ring, th[t].sq_cq_dbr = q.cq_dbr;
			th[t].sqn = flexio_sq_get_wq_num(sq);
			th[t].hdrs = dev_hdrs + (uint64_t)t * DEPTH * HDR;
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
				feed[r][0] = *head[r] = fed[r] = pi[r], feed[r][1] = 0;
			}
			t0 = start(quic_rings, 8, 1, 0);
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
				/* short header with a 4 B packet number, in this key phase */
				const uint32_t data = BENCH_PLAIN - 8; /* a full frame's */
				const unsigned packets = (bytes + data - 1) / data;
				uint8_t key[16], iv[12], hdr[AAD] = {0x43 | (phase & 1) << 2};
				if (got != 6 || conn >= (unsigned)quic || stream > 63 || packets == 0 || packets > DEPTH)
					DIE("a line on stdin is connection, stream (up to 63), key phase, key, IV, the object's "
					    "length (1 to %u bytes), then a packet number for each %u bytes of it with commas between",
					    DEPTH * data, data);
				const unsigned r = conn % quic_rings; /* always the same, so its packets keep their order */
				unhex(key_hex, key, 16), unhex(iv_hex, iv, 12);
				memcpy(hdr + 1, quic_cid[conn], sizeof(quic_cid[conn]));
				if (memcmp(keys[conn], key, 16)) { /* the old key's object stays until exit */
					memcpy(keys[conn], key, 16);
					key_ids[conn] = htobe32(dek_create(key) & 0xffffff);
				}
				for (unsigned c = 0; c < packets; c++) {
					const uint32_t off = c * data, len = c == packets - 1 ? bytes - off : data;
					struct quic_desc *d =
						(struct quic_desc *)(slots + ((size_t)r * DEPTH + (fed[r] + c) % DEPTH) * SLOT + DESC);
					uint8_t *f = (uint8_t *)&d->frame;
					double waited = now_ns();
					while (fed[r] + c - *head[r] >= DEPTH) /* the slot's last packet is not out yet */
						if (now_ns() - waited > 5e9)
							DIE("ring %u has not moved for 5 s", r);
					if (scanf(" %" SCNu64 "%*1[,\n]", &d->pn) != 1)
						DIE("a line on stdin ends in a packet number for each %u bytes, with commas between", data);
					memcpy(sealed_under[r][(fed[r] + c) % DEPTH], key, 16); /* for the check, not the thread */
					waited = now_ns(); /* from here on is all a relay would do per packet */
					memcpy(d->hdr, hdr, AAD);
					memcpy(&d->iv4, iv, 4), memcpy(&d->iv8, iv + 4, 8);
					d->key = key_ids[conn], d->hp = conn, d->at = c;
					d->ip = quic_ip[conn], d->to = quic_to[conn];
					f[0] = 0x0e | (c == packets - 1); /* STREAM with offset and length; FIN on the last */
					f[1] = stream;
					f[2] = 0x80 | off >> 24, f[3] = off >> 16, f[4] = off >> 8, f[5] = off;
					f[6] = 0x40 | len >> 8, f[7] = len & 0xff;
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
			for (unsigned r = 0; r < quic_rings; r++)
				feed[r][1] = 1;
			finish(quic_rings, 0, t0);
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
