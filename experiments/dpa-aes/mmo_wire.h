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
	/* quic: what the Arm side and a sending thread tell each other while the thread stays up,
	 * in parts of its slots that no layout uses. One writer per cache line. */
	FEED = 3328, /* slot 0: tail (packets handed over so far), then stop; the Arm side writes */
	HEAD = 3392, /* slot 0: packets sent and completed so far; the thread writes */
	DESC = 3584, /* every slot: a struct quic_desc for the request in it; the Arm side writes */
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

/* quic: one packet of a real connection, as the Arm side describes it to the thread. Keys
 * and header come with every packet because a connection's keys change while it lives, and
 * because the next packet may be another connection's copy of the same data: the engine
 * reads AAD and frame header from the slot and the data behind them from the shared frame.
 * Where the packet goes comes with it for the same reason: the thread writes it over the
 * frame header's destination MAC, IPv4 address and UDP port.
 * shortcut: the connection ID must be 11 bytes so the header is the 16 B AAD; make AAD
 * per connection when a peer that picks another length has to be served. */
struct quic_desc {
	uint64_t pn;     /* packet number: the stack picks them, with gaps */
	uint64_t hdr[2]; /* flags | 11 B connection ID | 4 B packet number 0, as two loaded words */
	uint32_t ip;     /* the subscriber's IPv4 address, as the frame has it */
	uint32_t iv4;    /* the IV's first 4 bytes */
	uint64_t iv8;    /* the IV's last 8 bytes, loaded */
	uint32_t key;    /* ID of the key object to seal under, a big-endian word */
	uint16_t hp;     /* index of the connection's header-protection key in params.hp_keys */
	uint16_t at;     /* which of the DEPTH shared data frames follows the frame header */
	uint64_t frame;  /* the payload's first 8 bytes: STREAM type, stream ID, offset, length */
	uint64_t to;     /* the subscriber's or its gateway's MAC, then its UDP port, as the frame has them */
};
_Static_assert(sizeof(struct quic_desc) == 64, "one cache line");

/* quic: a packet's plaintext length. Its STREAM frame says how much data it has, in the
 * 2-byte length that ends the frame header: the last packet of an object can be short. */
static inline uint32_t quic_plain(uint64_t frame)
{
	return 8 + ((uint32_t)(frame >> 48 & 0x3f) << 8 | (uint32_t)(frame >> 56));
}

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
	uint64_t gather; /* DPA address of the slots' indirect keys, big-endian words; quic: DEPTH a slot, one a data frame */
	uint64_t pi;    /* requests posted on the queue pair so far; all of them completed */
	uint64_t key;   /* index of the first request's key */
	uint64_t sq_ring, sq_cq_ring, sq_cq_dbr, sqn;
	uint64_t hdrs;  /* DPA address of this thread's DEPTH frame headers */
	uint64_t spi;   /* frames posted on the send queue so far; all of them completed */
	uint64_t cqi, sq_cqi; /* completions taken from each completion queue so far; the thread's own */
	/* quic: the thread does not finish after params.total requests. It stays up and takes the
	 * requests the Arm side hands over by moving the tail at FEED, until told to stop. The one
	 * in ring slot i is the packet that slot's quic_desc describes.
	 * shortcut: the thread spins while it has nothing to send; have an event wake it when an
	 * idle DPA core costs something. */
	uint64_t quic;
	/* results */
	uint64_t cycles, busy, completed, errors, done;
	uint64_t error_seq, error_cqe; /* first refusal: request number, completion bytes 48-55 */
	uint64_t error_send;           /* it was a send, not a seal */
};
