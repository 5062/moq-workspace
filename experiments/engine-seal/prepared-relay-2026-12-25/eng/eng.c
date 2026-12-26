// eng EAL-args...: seals packets in all lanes with engine.c and compares them with OpenSSL.
#include <rte_eal.h>
#include <rte_ethdev.h>
#include <openssl/evp.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
struct key;
struct qd_prepared { const struct key *key; uint16_t slot, header_len, head_len, tail_len; uint8_t nonce[12]; };
int qd_engine_open(uint16_t, uint16_t, uint8_t **, uint8_t **);
struct key *qd_engine_key(const uint8_t *, const uint8_t *, uint16_t);
void qd_engine_post(uint16_t, const struct qd_prepared *, uint16_t);
uint32_t qd_engine_turn(uint16_t, uint64_t *, uint64_t *);
// RFC 9001 5.4 from the finished ciphertext
static void protect(const uint8_t *hp, int len, const uint8_t *ct, uint8_t *h, int hl) {
    int n = (h[0] & 3) + 1, o; uint8_t m[32]; EVP_CIPHER_CTX *e = EVP_CIPHER_CTX_new();
    EVP_EncryptInit_ex(e, len == 16 ? EVP_aes_128_ecb() : EVP_aes_256_ecb(), 0, hp, 0);
    EVP_EncryptUpdate(e, m, &o, ct + 4 - n, 16); EVP_CIPHER_CTX_free(e);
    h[0] ^= m[0] & 0x1f; for (int i = 0; i < n; i++) h[hl - n + i] ^= m[1 + i];
}
int qd_init(int, char **); int qd_port_start(uint16_t, uint16_t *, uint8_t *, uint8_t *);
int main(int c, char **v) {
    uint8_t mac[6], off, *slots, *pieces; uint16_t q = 17; int bad = 0, badh = 0;
    if (qd_init(c, v) || (!getenv("NOSTART") && qd_port_start(0, &q, mac, &off))) return puts("port failed"), 1;
    int rc = qd_engine_open(0, q, &slots, &pieces);
    printf("open %d lanes %u\n", rc, q);
    if (rc) return 1;
    for (int len = 16; len <= 32; len += 16) for (int lane = 0; lane < q; lane++) {
        uint8_t key[32], hp[32], plain[40][1600]; uint64_t sent = 0, done = 0, before; struct key *k;
        for (int i = 0; i < 32; i++) key[i] = i * 7 + lane, hp[i] = i * 11 + lane;
        if (!(k = qd_engine_key(key, hp, len))) return printf("key of %d refused\n", len), 1;
        qd_engine_turn(lane, &sent, &done); before = sent;
        struct qd_prepared p[40];
        for (int i = 0; i < 40; i++) {
            // Four packets share each piece; the last pieces of the lane too
            int slot = (len == 16 ? 0 : 1024 - 40) + i, piece = slot / 4, hl = 9 + i % 13, own = i * 5 % 90, tail = 1100 + piece % 50;
            if (i == 7) own = 10, tail = 9;
            uint8_t *s = slots + ((size_t)lane * 1024 + slot) * 2048, *w = s + 64, *pc = pieces + ((size_t)lane * 256 + piece) * 1536;
            for (int j = 0; j < 1400; j++) pc[j] = piece * 3 + j * 5;
            uint8_t *head = s + 320 - hl - own;
            for (int j = 0; j < hl + own; j++) head[j] = i * 3 + j;
            head[0] = 0x40 | i % 4;
            memcpy(plain[i], head, hl + own); memcpy(plain[i] + hl + own, pc, tail);
            p[i] = (struct qd_prepared){.key = k, .slot = slot, .header_len = hl, .head_len = hl + own, .tail_len = tail};
            for (int j = 0; j < 12; j++) p[i].nonce[j] = i + j;
            memset(w, 0x02, 12); w[12] = 0x88; w[13] = 0xb5; // to nobody, a local test type
            if (getenv("WIRE")) {
                uint8_t to[6] = {0x60, 0x5e, 0x65, 0xd0, 0xd4, 0xde}; int u = 8 + hl + own + tail + 16;
                memset(w, 0, 42); memcpy(w, to, 6); memcpy(w + 6, mac, 6); w[12] = 8; w[14] = 0x45;
                w[16] = (u + 20) >> 8; w[17] = u + 20; w[20] = 0x40; w[22] = 64; w[23] = 17;
                memcpy(w + 26, "\x0a\xc8\x00\x03\x0a\xc8\x00\x02", 8);
                w[34] = 0x30; w[35] = 9; w[36] = 0x30; w[37] = 9; w[38] = u >> 8; w[39] = u;
            }
        }
        qd_engine_post(lane, p, 40);
        uint32_t f = 0;
        for (long n = 0; done < before + 40 && !f && n < 100000000; n++) f = qd_engine_turn(lane, &sent, &done);
        if (f || done != before + 40) return printf("lane %d failed %x sent %lu done %lu\n", lane, f, sent, done), 1;
        for (int i = 0; i < 40; i++) {
            uint8_t *s = slots + ((size_t)lane * 1024 + p[i].slot) * 2048, want[1600]; int n, hl = p[i].header_len, pl = p[i].head_len + p[i].tail_len - hl;
            EVP_CIPHER_CTX *e = EVP_CIPHER_CTX_new();
            EVP_EncryptInit_ex(e, len == 16 ? EVP_aes_128_gcm() : EVP_aes_256_gcm(), 0, key, p[i].nonce);
            EVP_EncryptUpdate(e, 0, &n, plain[i], hl);
            EVP_EncryptUpdate(e, want, &n, plain[i] + hl, pl);
            EVP_EncryptFinal_ex(e, want + n, &n); EVP_CIPHER_CTX_ctrl(e, EVP_CTRL_GCM_GET_TAG, 16, want + pl);
            EVP_CIPHER_CTX_free(e);
            bad += memcmp(want, s + 512 + hl, pl + 16) != 0;
            protect(hp, len, want, plain[i], hl);
            badh += memcmp(plain[i], s + 64 + 42, hl) != 0;
        }
    }
    if (getenv("HOLD")) sleep(8);
    printf("%d ciphertexts and %d headers of %d differ from OpenSSL\n", bad, badh, 2 * q * 40);
    return bad || badh;
}
