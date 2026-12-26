/* Single-block AES-128 encryption with one T-table and rotates: the one block per
 * packet that QUIC header protection needs. Shared by the DPA kernel and the Arm
 * reference so both run identical code. Not constant-time (table lookups). */
#ifndef AES_BLOCK_H
#define AES_BLOCK_H

#include <stdint.h>
#ifdef __ARM_FEATURE_CRYPTO
#include <arm_neon.h>
#endif

#define AES_TABLES_BYTES (256 * 4 + 256) /* te[256] then sbox[256] */
#define AES_RK_WORDS 44

static inline uint32_t aes_ror(uint32_t x, int n)
{
	return (x >> n) | (x << (32 - n));
}

static inline uint32_t aes_load(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static inline void aes_store(uint8_t *p, uint32_t v)
{
	p[0] = v >> 24;
	p[1] = v >> 16;
	p[2] = v >> 8;
	p[3] = v;
}

#define AES_COL(a, b, c, d, k)                                                                   \
	(te[(a) >> 24] ^ aes_ror(te[((b) >> 16) & 0xff], 8) ^ aes_ror(te[((c) >> 8) & 0xff], 16) ^ \
	 aes_ror(te[(d)&0xff], 24) ^ (k))
#define AES_SUB(a, b, c, d)                                                                \
	((uint32_t)sbox[(a) >> 24] << 24 | (uint32_t)sbox[((b) >> 16) & 0xff] << 16 |     \
	 (uint32_t)sbox[((c) >> 8) & 0xff] << 8 | sbox[(d)&0xff])

/* in and out may alias. */
static inline void aes128_block(const uint32_t *te, const uint8_t *sbox, const uint32_t *rk, const uint8_t *in,
				uint8_t *out)
{
	uint32_t s0 = aes_load(in) ^ rk[0], s1 = aes_load(in + 4) ^ rk[1];
	uint32_t s2 = aes_load(in + 8) ^ rk[2], s3 = aes_load(in + 12) ^ rk[3];
	for (int r = 1; r < 10; r++) {
		const uint32_t *k = rk + 4 * r;
		uint32_t t0 = AES_COL(s0, s1, s2, s3, k[0]);
		uint32_t t1 = AES_COL(s1, s2, s3, s0, k[1]);
		uint32_t t2 = AES_COL(s2, s3, s0, s1, k[2]);
		uint32_t t3 = AES_COL(s3, s0, s1, s2, k[3]);
		s0 = t0, s1 = t1, s2 = t2, s3 = t3;
	}
	aes_store(out, AES_SUB(s0, s1, s2, s3) ^ rk[40]);
	aes_store(out + 4, AES_SUB(s1, s2, s3, s0) ^ rk[41]);
	aes_store(out + 8, AES_SUB(s2, s3, s0, s1) ^ rk[42]);
	aes_store(out + 12, AES_SUB(s3, s0, s1, s2) ^ rk[43]);
}

/* Thread t of n chains iters blocks, starting from bytes t+i and cycling through
 * its own keys t, t+n, t+2n, ... below nkeys, one key per block: the worst case
 * where every packet belongs to a different connection. */
static inline void aes_chain(const uint32_t *te, const uint8_t *sbox, const uint32_t *rks, uint64_t nkeys,
			     unsigned t, unsigned n, uint64_t iters, uint8_t b[16])
{
	uint64_t first = t % nkeys, k = first;
	for (int i = 0; i < 16; i++)
		b[i] = (uint8_t)(t + i);
	for (uint64_t i = 0; i < iters; i++) {
		aes128_block(te, sbox, rks + AES_RK_WORDS * k, b, b);
		k += n;
		if (k >= nkeys)
			k = first;
	}
}

#ifdef __ARM_FEATURE_CRYPTO
/* One block with ARMv8's AESE/AESMC, for the Arm side. */
static inline void aes128_aese(const uint8x16_t k[11], uint8_t b[16])
{
	uint8x16_t s = vld1q_u8(b);
	for (int r = 0; r < 9; r++)
		s = vaesmcq_u8(vaeseq_u8(s, k[r]));
	vst1q_u8(b, veorq_u8(vaeseq_u8(s, k[9]), k[10]));
}

static inline void aese_keys(const uint32_t *rk, uint8x16_t k[11])
{
	for (int r = 0; r < 11; r++) {
		uint8_t bytes[16];
		for (int w = 0; w < 4; w++)
			aes_store(bytes + 4 * w, rk[4 * r + w]);
		k[r] = vld1q_u8(bytes);
	}
}
#endif

static inline uint8_t aes_rotl8(uint8_t x, int s)
{
	return (uint8_t)(x << s | x >> (8 - s));
}

/* Table and key setup, for the Arm side. */
static inline void aes_tables(uint32_t *te, uint8_t *sbox)
{
	uint8_t p = 1, q = 1;
	do { /* walk GF(2^8) by generator 3 and its inverse */
		p = p ^ (uint8_t)(p << 1) ^ (p & 0x80 ? 0x1b : 0);
		q ^= q << 1;
		q ^= q << 2;
		q ^= q << 4;
		if (q & 0x80)
			q ^= 0x09;
		sbox[p] = q ^ aes_rotl8(q, 1) ^ aes_rotl8(q, 2) ^ aes_rotl8(q, 3) ^ aes_rotl8(q, 4) ^ 0x63;
	} while (p != 1);
	sbox[0] = 0x63;
	for (int x = 0; x < 256; x++) {
		uint8_t s = sbox[x], s2 = (uint8_t)(s << 1) ^ (s & 0x80 ? 0x1b : 0);
		te[x] = (uint32_t)s2 << 24 | (uint32_t)s << 16 | (uint32_t)s << 8 | (uint8_t)(s2 ^ s);
	}
}

static inline void aes128_expand(const uint8_t *sbox, const uint8_t key[16], uint32_t *rk)
{
	uint8_t rcon = 1;
	for (int i = 0; i < 4; i++)
		rk[i] = aes_load(key + 4 * i);
	for (int i = 4; i < AES_RK_WORDS; i++) {
		uint32_t t = rk[i - 1];
		if (i % 4 == 0) {
			t = ((uint32_t)sbox[(t >> 16) & 0xff] << 24 | (uint32_t)sbox[(t >> 8) & 0xff] << 16 |
			     (uint32_t)sbox[t & 0xff] << 8 | sbox[t >> 24]) ^
			    (uint32_t)rcon << 24;
			rcon = (uint8_t)(rcon << 1) ^ (rcon & 0x80 ? 0x1b : 0);
		}
		rk[i] = rk[i - 4] ^ t;
	}
}

#endif
