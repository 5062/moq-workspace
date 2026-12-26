/* Layouts the Arm programs (mmo_probe, mmo_bench) and the DPA code in mmo_dev.c share. */
#pragma once
#include <stdint.h>

enum {
	LOG_DEPTH = 6, /* entries in each send ring and completion queue, log2 */
	DEPTH = 1 << LOG_DEPTH,
	OPAQUE = 64, /* per-request side record: syndrome, IV, tag and AAD sizes */
	AAD = 16,
	TAG = 16,
	BENCH_PLAIN = 1200,
	SLOT = 4096, /* Arm memory per ring slot in mmo_bench: side record | AAD | payload | tag */
	DST = 2048,  /* where a slot's output starts when it does not overwrite the source */
	/* mmo_bench layouts: where a request's AAD | payload comes from */
	IN_PLACE = 0, /* the slot itself, overwritten by the output */
	SHARED = 1,   /* one buffer every request reads */
	GATHER = 2,   /* the slot's own AAD at OPAQUE, then the shared payload, through an indirect key */
	APART = 3,    /* the slot itself, with the output beside it */
	/* armed, quic: what the Arm side and a sending thread tell each other while the thread
	 * stays up, in parts of its slots that the gather layout leaves free. One writer per cache line. */
	FEED = 3328, /* slot 0: tail (packets handed over so far), then stop; the Arm side writes */
	HEAD = 3392, /* slot 0: packets sent and completed so far; the thread writes */
	ROWS = 1024, /* slot 0: a struct row for the request in each slot; the Arm side writes */
	WIRE = 3584, /* every slot: the finished frame header of the packet in it; the Arm side writes */
	STREAM_HDR = 17, /* the STREAM frame's header: type, 8 B stream ID, 8 B offset, no length */
	FRAME_HDR = 58, /* Ethernet | IPv4 | UDP | 16 B packet header, which is the AAD */
	HDR = 64,       /* DPA memory per frame header; the header is its last FRAME_HDR bytes */
};

/* mlx5_gga_wqe in DPDK; every field is big-endian. */
struct gga_wqe {
	uint32_t opcode, sq_ds, flags, ctrl1, ctrl2, opaque_lkey;
	uint64_t opaque_addr;
	struct {
		uint32_t bcount, lkey;
		uint64_t addr;
	} src, dst;
};
_Static_assert(sizeof(struct gga_wqe) == 64, "one send-queue slot");

/* One 64-byte send request: control, Ethernet and two data segments, big-endian. */
struct send_wqe {
	uint32_t opcode, sq_ds, flags, rsvd0;
	uint32_t rsvd1, cs_flags, rsvd2, inline_hdr;
	struct {
		uint32_t bcount, lkey;
		uint64_t addr;
	} seg[2];
};

/* armed, quic: one packet the Arm side has made ready, as the thread needs it to fire it. All
 * else is in the packet's slot, where the engine and the NIC read it and the thread does not:
 *   0       the side record, with the packet's IV
 *   OPAQUE  the packet header, unprotected, which is the AAD, then the STREAM frame's header
 *   WIRE    Ethernet | IPv4 | UDP | the packet header, protected
 * Header protection does not wait for the seal. Its sample is the first 16 bytes of ciphertext
 * (the packet number has 4 B), and the STREAM_HDR bytes of the frame's header, its stream ID
 * and offset in 8 B each, cover them. So the mask follows from keys, packet number, stream ID,
 * offset and FIN, and is right for any data.
 * shortcut: the connection ID must be 11 bytes so the header is the 16 B AAD; make AAD
 * per connection when a peer that picks another length has to be served. */
struct row {
	uint32_t key;   /* ID of the key object to seal under, a big-endian word */
	uint32_t src;   /* memory key that joins the slot's AAD and frame header to the data, big-endian */
	uint32_t plain; /* plaintext bytes: frame header and data */
	uint32_t rsvd;
};
_Static_assert(sizeof(struct row) == 16, "four to a cache line");

/* One mmo_bench run; the Arm side writes it before waking the threads. */
struct bench_params {
	uint64_t keys;      /* DPA address of the key-object IDs, each a big-endian word */
	uint64_t nkeys;     /* how many of them the run cycles through */
	uint64_t total;     /* requests per thread */
	uint64_t in_flight; /* most requests a thread leaves outstanding */
	uint64_t budget;    /* give up after this many cycles */
	uint64_t window_id, window_mkey; /* FlexIO window onto the slots, to write side records */
	uint64_t layout;
	uint64_t shared; /* Arm address of the shared AAD | payload: copies of it, stride bytes apart */
	uint64_t copies; /* a power of two up to DEPTH; ring slot i reads copy i % copies */
	uint64_t stride;
	/* send: after each seal, header protection (the 16 B AAD as a short header with a 4 B
	 * packet number at its end), then the frame goes out on the thread's send queue */
	uint64_t send;
	uint64_t aes;      /* DPA address of te[256] then sbox[256], see aes_block.h */
	uint64_t hp_keys;  /* DPA address of the header-protection round keys, AES_RK_WORDS words each */
	uint64_t hdr_lkey; /* memory key of the frame headers, big-endian */
	/* of the seals, and of the sends, that a thread posts with one doorbell, only the last
	 * asks for a completion; it covers the ones before it */
	uint64_t one_cqe;
};

struct bench_thread {
	uint64_t params, ring, cq_ring, cq_dbr, qpn;
	uint64_t slots; /* Arm address of this thread's DEPTH slots */
	uint64_t lkey;  /* their memory key, big-endian */
	uint64_t salt;  /* bytes 8-15 of every side record: reserved, then the IV's first 4 bytes */
	uint64_t gather; /* DPA address of the slots' indirect keys, big-endian words; armed: the rows have them */
	uint64_t pi;    /* requests posted on the queue pair so far; all of them completed */
	uint64_t key;   /* index of the first request's key */
	uint64_t sq_ring, sq_cq_ring, sq_cq_dbr, sqn;
	uint64_t hdrs;  /* DPA address of this thread's DEPTH frame headers */
	uint64_t spi;   /* frames posted on the send queue so far; all of them completed */
	uint64_t cqi, sq_cqi; /* completions taken from each completion queue so far; the thread's own */
	/* The thread does not finish after params.total requests. It stays up and takes the
	 * requests the Arm side hands over by moving the tail at FEED, until told to stop. The one
	 * in ring slot i is the packet of that slot's row.
	 * shortcut: the thread spins while it has nothing to send; have an event wake it when an
	 * idle DPA core costs something. */
	uint64_t armed;
	/* results */
	uint64_t cycles, busy, completed, errors, done;
	uint64_t error_seq, error_cqe; /* first refusal: request number, completion bytes 48-55 */
	uint64_t error_send;           /* it was a send, not a seal */
};
