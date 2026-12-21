/* DPA side of mmo_probe and mmo_bench: post AES-GCM seal requests on queue pairs
 * the DPA process owns, and send the sealed packets. */
#include <libflexio-dev/flexio_dev_ver.h>
#define FLEXIO_DEV_VER_USED FLEXIO_DEV_VER(26, 4, 0)
#include <libflexio-dev/flexio_dev.h>
#include <libflexio-dev/flexio_dev_endianity.h>
#include <libflexio-dev/flexio_dev_queue_access.h>
#include <dpaintrin.h>

#include "aes_block.h"
#include "mmo_wire.h"

uint64_t mmo_post(uint64_t qpn, uint64_t ring, uint64_t staged);
uint64_t mmo_start(uint64_t ids, uint64_t n);
uint64_t mmo_spin(uint64_t cycles);
flexio_dev_event_handler_t mmo_bench;

/* mmo_probe: put one request the host staged on a send ring and ring the doorbell.
 * FlexIO creates DPA queue pairs without a doorbell record, so the doorbell is all. */
__dpa_rpc__ uint64_t mmo_post(uint64_t qpn, uint64_t ring, uint64_t staged)
{
	for (int i = 0; i < 8; i++) /* one 64-byte request, at ring index 0 */
		((uint64_t *)ring)[i] = ((const uint64_t *)staged)[i];
	__dpa_thread_fence(__DPA_MEMORY, __DPA_W, __DPA_W);
	flexio_dev_qp_sq_ring_db(1, (uint32_t)qpn);
	return 0;
}

/* One 64-byte send request: control, Ethernet and two data segments, big-endian. */
struct send_wqe {
	uint32_t opcode, sq_ds, flags, rsvd0;
	uint32_t rsvd1, cs_flags, rsvd2, inline_hdr;
	struct {
		uint32_t bcount, lkey;
		uint64_t addr;
	} seg[2];
};

/* Takes the completions from index *ci of the queue on and tells the hardware. Returns how
 * many requests are complete, given that next were before: a completion names its request
 * (16 bits of its number) and covers every one before it, so a batch needs only one. A
 * refused request shows as a non-zero opcode; the first one is kept for the host. */
static inline uint64_t reap(struct bench_thread *t, const uint8_t *cq, uint64_t dbr, uint64_t *ci, uint64_t next,
			    int send)
{
	uint64_t i = *ci;
	for (;; i++) {
		const uint8_t *cqe = cq + 64 * (i & (DEPTH - 1));
		if ((cqe[63] & 1) != (i >> LOG_DEPTH & 1))
			break; /* not written on this lap yet */
		next += (uint16_t)((cqe[60] << 8 | cqe[61]) + 1 - next);
		if (cqe[63] >> 4 != 0 && t->errors++ == 0)
			t->error_seq = next - 1, t->error_cqe = *(const uint64_t *)(cqe + 48), t->error_send = send;
	}
	if (i != *ci)
		*(uint32_t *)dbr = cpu_to_be32((*ci = i) & 0xffffff);
	return next;
}

/* quic: what the Arm side left in request number seq's slot. */
static inline const volatile struct quic_desc *desc(flexio_uintptr_t side, uint64_t seq)
{
	return (const volatile struct quic_desc *)(side + (seq & (DEPTH - 1)) * SLOT + DESC);
}

/* The 16-byte packet header, which is the AAD, of request number seq. */
static inline void header(uint64_t quic, uint64_t salt, flexio_uintptr_t side, uint64_t seq, uint64_t h[2])
{
	const volatile struct quic_desc *d = desc(side, seq);
	h[0] = quic ? d->hdr[0] : seq;
	h[1] = quic ? d->hdr[1] | (uint64_t)cpu_to_be32((uint32_t)d->pn) << 32 : salt;
}

/* mmo_bench: one pinned thread per queue pair. Each activation seals p->total
 * packets, at most p->in_flight outstanding, and polls for completions. A quic
 * thread instead seals what the Arm side hands over, for as long as it is let.
 * The engine overwrites a request's side record, so the thread writes all of it
 * (IV, tag and AAD sizes) for every request, through a window onto Arm memory.
 * With p->send a sealed packet then gets header protection and is sent: the frame
 * header from DPA memory, ciphertext and tag straight from the engine's output. */
__dpa_global__ void mmo_bench(uint64_t arg)
{
	struct bench_thread *t = (struct bench_thread *)arg;
	const struct bench_params *p = (const struct bench_params *)t->params;
	struct gga_wqe *ring = (struct gga_wqe *)t->ring;
	struct send_wqe *sq = (struct send_wqe *)t->sq_ring;
	const uint32_t *keys = (const uint32_t *)p->keys, *gather = (const uint32_t *)t->gather;
	const uint32_t *te = (const uint32_t *)p->aes, *hp_keys = (const uint32_t *)p->hp_keys;
	const uint64_t quic = t->quic, salt = t->salt; /* locals: the loop's stores could alias *t */
	const uint64_t sizes = cpu_to_be32(TAG) | (uint64_t)cpu_to_be32(AAD) << 32; /* record bytes 24-31 */
	volatile uint64_t *rec = 0;
	flexio_uintptr_t side;

	/* BlueField-3 DPA memory is not coherent: without this a thread can run on the
	 * previous activation's cached parameters after the Arm side rewrote them. */
	__dpa_thread_fence(__DPA_MEMORY, __DPA_R, __DPA_R);
	const uint64_t out = p->layout == IN_PLACE ? OPAQUE : DST; /* a slot's AAD | ciphertext | tag */
	uint64_t posted = 0, sealed = 0, sent = 0, done = 0, busy = 0, pi = t->pi, key = t->key, hp_key = t->key;
	uint64_t cqi = t->cqi, sq_cqi = t->sq_cqi;
	const uint32_t complete = cpu_to_be32(2 << 2), ce = p->one_cqe ? 0 : complete; /* 0: only if refused */
	t->errors = 0;
	flexio_dev_window_config(FLEXIO_DEV_WINDOW_ENTITY_0, (uint16_t)p->window_id, (uint32_t)p->window_mkey);
	flexio_dev_window_ptr_acquire(FLEXIO_DEV_WINDOW_ENTITY_0, t->slots, &side);
	const volatile uint64_t *feed = (const volatile uint64_t *)(side + FEED);
	uint64_t c0 = __dpa_thread_cycles(), now = c0, total = p->total, stop = !quic, head = 0;
	while ((done < total || !stop) && now - c0 < p->budget) {
		uint64_t start = now, before = posted + sealed + done, first = posted;

		if (quic) {
			__dpa_thread_window_read_inv();
			stop = feed[1]; /* before the tail: its last move comes before the stop */
			total = feed[0] - t->pi;
		}

		__dpa_thread_fence(__DPA_MEMORY, __DPA_R, __DPA_R); /* see what the hardware wrote */
		sealed = reap(t, (const uint8_t *)t->cq_ring, t->cq_dbr, &cqi, t->pi + sealed, 0) - t->pi;
		if (!p->send)
			done = sealed;
		else if (sent < sealed) {
			struct send_wqe *w = 0;
			__dpa_thread_window_read_inv(); /* the ciphertext is new */
			for (; sent < sealed; sent++) {
				uint64_t seq = t->pi + sent, slot = seq & (DEPTH - 1), spi = t->spi + sent;
				uint64_t *h = (uint64_t *)(t->hdrs + slot * HDR + HDR - AAD);
				w = &sq[spi & (DEPTH - 1)];
				uint8_t mask[16];
				/* Header protection: the sample is the first 16 ciphertext bytes. */
				aes128_block(te, (const uint8_t *)(te + 256),
					     hp_keys + AES_RK_WORDS * (quic ? desc(side, seq)->hp : hp_key),
					     (const uint8_t *)(side + slot * SLOT + out + AAD), mask);
				if (++hp_key == p->nkeys)
					hp_key = 0;
				header(quic, salt, side, seq, h); /* the AAD this thread wrote for the seal */
				uint32_t plain = BENCH_PLAIN;
				if (quic) { /* to this copy's subscriber: h[-6] is where the 6 B before the frame start */
					const volatile struct quic_desc *d = desc(side, seq);
					uint64_t to = d->to;
					plain = quic_plain(d->frame);
					const uint64_t udp = 8 + AAD + plain + TAG, ip = 20 + udp; /* lengths, big-endian below */
					h[-6] = to << 48;                                        /* destination MAC, 2 B */
					h[-5] = (h[-5] & 0xffffffff00000000) | (uint32_t)(to >> 16); /* and 4 B; source MAC */
					h[-4] = (h[-4] & 0xffffffffffff) | (ip >> 8 | (ip & 0xff) << 8) << 48; /* IPv4 total length */
					h[-2] = (h[-2] & 0xffffffff) | (uint64_t)d->ip << 32;     /* source, destination address */
					h[-1] = (h[-1] & ~0xffffffff0000ull) | to >> 48 << 16 |   /* UDP: destination port, */
						(udp >> 8 | (udp & 0xff) << 8) << 32;             /* length */
				}
				h[0] ^= mask[0] & 0x1f;
				h[1] ^= (uint64_t)(mask[1] | mask[2] << 8 | mask[3] << 16 | (uint32_t)mask[4] << 24) << 32;
				w->opcode = cpu_to_be32((uint32_t)(spi & 0xffff) << 8 | 0x0a); /* send */
				w->sq_ds = cpu_to_be32((uint32_t)t->sqn << 8 | 4);
				w->flags = ce;
				w->rsvd0 = w->rsvd1 = w->rsvd2 = w->inline_hdr = 0;
				w->cs_flags = cpu_to_be32(0xc0000000); /* the NIC fills the IPv4 and UDP checksums */
				w->seg[0].bcount = cpu_to_be32(FRAME_HDR);
				w->seg[0].lkey = (uint32_t)p->hdr_lkey;
				w->seg[0].addr = cpu_to_be64(t->hdrs + slot * HDR + HDR - FRAME_HDR);
				w->seg[1].bcount = cpu_to_be32(plain + TAG);
				w->seg[1].lkey = (uint32_t)t->lkey;
				w->seg[1].addr = cpu_to_be64(t->slots + slot * SLOT + out + AAD);
			}
			w->flags = complete;
			__dpa_thread_fence(__DPA_MEMORY, __DPA_W, __DPA_W);
			flexio_dev_qp_sq_ring_db((uint16_t)(t->spi + sent), (uint32_t)t->sqn);
		}
		if (p->send)
			done = reap(t, (const uint8_t *)t->sq_cq_ring, t->sq_cq_dbr, &sq_cqi, t->spi + done, 1) - t->spi;
		if (quic && done != head) { /* the Arm side may reuse these slots */
			*(volatile uint64_t *)(side + HEAD) = t->pi + (head = done);
			__dpa_thread_window_writeback();
		}

		struct gga_wqe *w = 0;
		for (; posted < total && posted - done < p->in_flight; posted++, pi++) {
			uint64_t slot = pi & (DEPTH - 1), buf = t->slots + slot * SLOT;
			w = &ring[slot];
			rec = (uint64_t *)(side + slot * SLOT);
			const volatile struct quic_desc *d = desc(side, pi);
			rec[0] = 0, rec[1] = quic ? (uint64_t)d->iv4 << 32 : salt;
			/* last 8 IV bytes; QUIC's nonce is the IV with the packet number XORed into its end */
			rec[2] = quic ? d->iv8 ^ cpu_to_be64(d->pn) : pi;
			rec[3] = sizes;
			if (p->layout == GATHER) { /* this copy's 16-byte AAD: its packet header */
				uint64_t h[2];
				header(quic, salt, side, pi, h);
				rec[OPAQUE / 8] = h[0], rec[OPAQUE / 8 + 1] = h[1];
				if (quic)
					rec[OPAQUE / 8 + 2] = d->frame;
			}
			w->opcode = cpu_to_be32(0x2f | 0x6 << 24 | (uint32_t)(pi & 0xffff) << 8);
			w->sq_ds = cpu_to_be32((uint32_t)t->qpn << 8 | 4);
			w->flags = ce;
			w->ctrl1 = cpu_to_be32(3 << 24); /* AES-GCM, encrypt */
			w->ctrl2 = quic ? d->key : keys[key];
			w->opaque_lkey = w->dst.lkey = (uint32_t)t->lkey;
			w->src.lkey = p->layout == GATHER ? gather[quic ? slot * DEPTH + d->at : slot] : (uint32_t)t->lkey;
			w->opaque_addr = cpu_to_be64(buf);
			/* quic: its own length, and its own data frame, by the slot's key for that frame */
			const uint32_t plain = quic ? quic_plain(d->frame) : BENCH_PLAIN;
			w->src.bcount = cpu_to_be32(AAD + plain);
			w->dst.bcount = cpu_to_be32(AAD + plain + TAG);
			w->src.addr = p->layout == GATHER   ? 0 /* indirect keys start at address 0 */
				      : p->layout == SHARED ? cpu_to_be64(p->shared + (slot & (p->copies - 1)) * p->stride)
							    : cpu_to_be64(buf + OPAQUE);
			w->dst.addr = cpu_to_be64(buf + out);
			if (++key == p->nkeys)
				key = 0;
		}
		if (posted != first) {
			w->flags = complete;
			__dpa_thread_window_writeback();
			/* shortcut: with two or more threads the engine read a record before this
			 * write reached it about once in 500,000 requests; waiting until the last
			 * record reads back has not failed. Drop it if the ordering gets documented. */
			do {
				__dpa_thread_window_read_inv();
			} while (rec[3] != sizes);
			__dpa_thread_fence(__DPA_MEMORY, __DPA_W, __DPA_W);
			flexio_dev_qp_sq_ring_db((uint16_t)pi, (uint32_t)t->qpn);
		}
		now = __dpa_thread_cycles();
		if (posted + sealed + done != before) /* idle polls are not the cost of a packet */
			busy += now - start;
	}
	t->cqi = cqi, t->sq_cqi = sq_cqi;
	t->cycles = now - c0, t->busy = busy, t->completed = done;
	t->done = 1;
	__dpa_thread_memory_writeback();
	flexio_dev_thread_reschedule();
}

__dpa_rpc__ uint64_t mmo_start(uint64_t ids, uint64_t n)
{
	for (uint64_t i = 0; i < n; i++)
		flexio_dev_event_handler_activate(((const uint32_t *)ids)[i]);
	return 0;
}

/* Clock calibration: burn a known number of cycles while the host times the call. */
__dpa_rpc__ uint64_t mmo_spin(uint64_t cycles)
{
	uint64_t c0 = __dpa_thread_cycles(), c;
	while ((c = __dpa_thread_cycles() - c0) < cycles)
		;
	return c;
}
