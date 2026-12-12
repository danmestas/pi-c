/* See noise.h. Noise's names (MixHash, MixKey, MixKeyAndHash, EncryptAndHash) are kept in the
 * comments so the code reads against the specification, revision 34. */
#include <string.h>

#include "bearssl.h"
#include "noise.h"
#include "platform.h"

#define NZ_IK "Noise_IK_P256_AESGCM_SHA256"
#define NZ_IKPSK1 "Noise_IKpsk1_P256_AESGCM_SHA256"

static void nz_wipe(void *p, size_t n) {
    volatile unsigned char *v = p;
    while (n--) {
        *v++ = 0;
    }
}

void pic_noise_sha256(unsigned char out[32], const void *a, size_t an, const void *b, size_t bn) {
    br_sha256_context c;
    br_sha256_init(&c);
    br_sha256_update(&c, a, an);
    if (bn) {
        br_sha256_update(&c, b, bn);
    }
    br_sha256_out(&c, out);
    nz_wipe(&c, sizeof c);
}

void pic_noise_hmac(unsigned char out[32], const void *key, size_t kn, const void *a, size_t an, const void *b,
                    size_t bn) {
    br_hmac_key_context kc;
    br_hmac_context c;
    br_hmac_key_init(&kc, &br_sha256_vtable, key, kn);
    br_hmac_init(&c, &kc, 0);
    br_hmac_update(&c, a, an);
    if (bn) {
        br_hmac_update(&c, b, bn);
    }
    br_hmac_out(&c, out);
    nz_wipe(&kc, sizeof kc);
    nz_wipe(&c, sizeof c);
}

void pic_noise_id(unsigned char out[16], const char *label, const unsigned char token[32]) {
    unsigned char d[32];
    pic_noise_sha256(d, label, strlen(label), token, 32);
    memcpy(out, d, 16);
    nz_wipe(d, sizeof d);
}

void pic_noise_pair_derive(const unsigned char ps[32], unsigned char psk[32], unsigned char token[32],
                           unsigned char channel[16]) {
    static const char lp[] = "pic-rc/1 pair psk", lt[] = "pic-rc/1 pair token";
    pic_noise_hmac(psk, ps, 32, lp, sizeof lp - 1, NULL, 0);
    pic_noise_hmac(token, ps, 32, lt, sizeof lt - 1, NULL, 0);
    pic_noise_id(channel, "pic-rc/1 channel", token);
}

void pic_noise_offer(const unsigned char mailbox[16], const unsigned char pub[PIC_NOISE_PUB], const unsigned char ps[32],
                     uint64_t expires, unsigned char out[PIC_NOISE_OFFER]) {
    out[0] = 0x01;
    memcpy(out + 1, mailbox, 16);
    memcpy(out + 17, pub, PIC_NOISE_PUB);
    memcpy(out + 82, ps, 32);
    for (int i = 0; i < 8; i++) {
        out[114 + i] = (unsigned char)(expires >> (8 * (7 - i)));
    }
}

int pic_noise_offer_read(const unsigned char *in, size_t n, unsigned char mailbox[16], unsigned char pub[PIC_NOISE_PUB],
                         unsigned char ps[32], uint64_t *expires) {
    if (n != PIC_NOISE_OFFER || in[0] != 0x01) {
        return -1;
    }
    memcpy(mailbox, in + 1, 16);
    memcpy(pub, in + 17, PIC_NOISE_PUB);
    memcpy(ps, in + 82, 32);
    *expires = 0;
    for (int i = 0; i < 8; i++) {
        *expires = (*expires << 8) | in[114 + i];
    }
    return 0;
}

/* ---- P-256 (section 2's DH) ------------------------------------------------ */

int pic_noise_pub_valid(const unsigned char pub[PIC_NOISE_PUB]) {
    unsigned char p[PIC_NOISE_PUB];
    static const unsigned char one = 1;
    if (pub[0] != 0x04) {
        return 0;
    }
    memcpy(p, pub, sizeof p);
    return br_ec_p256_m31.mul(p, sizeof p, &one, 1, BR_EC_secp256r1) == 1;
}

/* Constant-time helpers: value barrier prevents -O2 from re-introducing secret branches. */
static inline uint32_t nz_ct_barrier_u32(uint32_t x) {
#if (defined(__GNUC__) || defined(__clang__)) && !defined(__FILC__)
    __asm__ volatile("" : "+r"(x));
    return x;
#else
    volatile uint32_t v = x;
    return v;
#endif
}

/* ARM64 Data-Independent Timing (FEAT_DIT, mandatory on all Apple Silicon): disable data-dependent
 * memory prefetching across secret-bearing crypto and encoding operations, restoring prior state. */
#if defined(__aarch64__) && defined(__APPLE__) && !defined(__FILC__)
static inline uint64_t nz_dit_enter(void) {
    uint64_t prev;
    __asm__ volatile("mrs %0, S3_3_C4_C2_5\n\t"
                     "msr S3_3_C4_C2_5, %1"
                     : "=&r"(prev)
                     : "r"((uint64_t)(1u << 24))
                     : "memory");
    return prev;
}

static inline void nz_dit_leave(uint64_t prev) {
    __asm__ volatile("msr S3_3_C4_C2_5, %0" :: "r"(prev) : "memory");
}
#else
static inline uint64_t nz_dit_enter(void) { return 0; }
static inline void nz_dit_leave(uint64_t prev) { (void)prev; }
#endif

/* Valid for a, b < 2^31 (all callers pass bytes or 5/6-bit values). */
static inline uint32_t nz_ct_ge_mask(uint32_t a, uint32_t b) {
    uint32_t borrow = nz_ct_barrier_u32(a - b) >> 31;
    return borrow - 1u;
}

static inline uint32_t nz_ct_eq_mask(uint32_t a, uint32_t b) {
    uint32_t d = nz_ct_barrier_u32(a ^ b);
    uint32_t nz = (d | (0u - d)) >> 31;
    return nz - 1u;
}

static uint32_t nz_is_zero_ct(const unsigned char *buf, size_t n) {
    uint32_t acc = 0;
    for (size_t i = 0; i < n; i++) {
        acc |= nz_ct_barrier_u32((uint32_t)buf[i]);
    }
    return 1u - ((acc | (0u - acc)) >> 31);
}

/* The X coordinate of PRIV times PUB; -1 when PUB is not a valid point. */
static int nz_dh(unsigned char out[32], const unsigned char priv[32], const unsigned char pub[PIC_NOISE_PUB]) {
    unsigned char p[PIC_NOISE_PUB];
    uint64_t dit;
    int ok;
    if (pub[0] != 0x04) {
        return -1;
    }
    memcpy(p, pub, sizeof p);
    dit = nz_dit_enter();
    ok = br_ec_p256_m31.mul(p, sizeof p, priv, 32, BR_EC_secp256r1) == 1;
    nz_dit_leave(dit);
    if (!ok) {
        nz_wipe(p, sizeof p);
        return -1;
    }
    memcpy(out, p + 1, 32);
    nz_wipe(p, sizeof p);
    return 0;
}

int pic_noise_keypair_make(pic_noise_keypair *k, const unsigned char *priv) {
    uint64_t dit = nz_dit_enter();
    int rc = -1;
    if (priv) {
        memcpy(k->priv, priv, PIC_NOISE_PRIV);
        if (nz_is_zero_ct(k->priv, sizeof k->priv)) {
            nz_wipe(k->priv, sizeof k->priv);
            goto out;
        }
    } else {
        /* A scalar whose first four bytes are not all 0xff is below the group order, and one that
         * is zero is refused: retrying those leaves a uniform key in [1, n - 1]. */
        uint32_t bad;
        do {
            uint32_t top4;
            if (pic_platform_get()->entropy(k->priv, PIC_NOISE_PRIV) != 0) {
                nz_wipe(k->priv, sizeof k->priv);
                goto out;
            }
            top4 = (uint32_t)(k->priv[0] & k->priv[1] & k->priv[2] & k->priv[3]);
            bad = nz_ct_barrier_u32((nz_ct_eq_mask(top4, 0xffu) & 1u) | nz_is_zero_ct(k->priv, sizeof k->priv));
        } while (bad);
    }
    if (br_ec_p256_m31.mulgen(k->pub, k->priv, PIC_NOISE_PRIV, BR_EC_secp256r1) == PIC_NOISE_PUB &&
        pic_noise_pub_valid(k->pub)) {
        rc = 0;
    } else {
        nz_wipe(k->priv, sizeof k->priv);
    }
out:
    nz_dit_leave(dit);
    return rc;
}

/* ---- the symmetric state (Noise 5.1, 5.2) ------------------------------------ */

static void nz_mix_hash(pic_noise_hs *hs, const unsigned char *d, size_t n) { pic_noise_sha256(hs->h, hs->h, 32, d, n); }

/* HKDF(ck, ikm) as section 4.3 writes it: up to three outputs. */
static void nz_hkdf(const unsigned char ck[32], const unsigned char *ikm, size_t n, unsigned char o1[32],
                    unsigned char o2[32], unsigned char *o3) {
    unsigned char t[32];
    static const unsigned char one = 1, two = 2, three = 3;
    pic_noise_hmac(t, ck, 32, ikm, n, NULL, 0);
    pic_noise_hmac(o1, t, 32, &one, 1, NULL, 0);
    pic_noise_hmac(o2, t, 32, o1, 32, &two, 1);
    if (o3) {
        pic_noise_hmac(o3, t, 32, o2, 32, &three, 1);
    }
    nz_wipe(t, sizeof t);
}

static void nz_mix_key(pic_noise_hs *hs, const unsigned char *ikm, size_t n) {
    unsigned char a[32], b[32];
    nz_hkdf(hs->ck, ikm, n, a, b, NULL);
    memcpy(hs->ck, a, 32);
    memcpy(hs->k, b, 32);
    hs->has_k = 1;
    hs->n = 0;
    nz_wipe(a, sizeof a);
    nz_wipe(b, sizeof b);
}

static void nz_mix_key_and_hash(pic_noise_hs *hs, const unsigned char *ikm, size_t n) {
    unsigned char a[32], b[32], c[32];
    nz_hkdf(hs->ck, ikm, n, a, b, c);
    memcpy(hs->ck, a, 32);
    nz_mix_hash(hs, b, 32);
    memcpy(hs->k, c, 32);
    hs->has_k = 1;
    hs->n = 0;
    nz_wipe(a, sizeof a);
    nz_wipe(b, sizeof b);
    nz_wipe(c, sizeof c);
}

/* AES-256-GCM with Noise's nonce (12.4): four zero bytes, then N big-endian. ENCRYPT 1 seals
 * LEN bytes of BUF in place and writes the tag after them; 0 opens them in place and checks the
 * tag at BUF + LEN (1 when it verifies). */
/* Encrypt LEN bytes of BUF in place and write its tag after them; or decrypt them in place and check
 * TAG (the 16 bytes after BUF when TAG is NULL). BUF is never written past LEN, except the tag on
 * encrypt. */
static int nz_gcm_tag(const unsigned char k[32], size_t klen, const unsigned char nonce[12], const unsigned char *aad,
                      size_t aadn, unsigned char *buf, size_t len, int encrypt, const unsigned char *tag_in) {
    br_aes_ct_ctr_keys bc;
    br_gcm_context g;
    uint64_t dit = nz_dit_enter();
    int ok = 1;
    br_aes_ct_ctr_init(&bc, k, klen);
    br_gcm_init(&g, &bc.vtable, br_ghash_ctmul32);
    br_gcm_reset(&g, nonce, 12);
    if (aadn) {
        br_gcm_aad_inject(&g, aad, aadn);
    }
    br_gcm_flip(&g);
    if (encrypt) {
        br_gcm_run(&g, 1, buf, len);
        br_gcm_get_tag(&g, buf + len);
    } else {
        unsigned char tag[16];
        memcpy(tag, tag_in ? tag_in : buf + len, 16);
        br_gcm_run(&g, 0, buf, len);
        ok = br_gcm_check_tag(&g, tag) == 1;
        nz_wipe(tag, sizeof tag);
    }
    nz_wipe(&bc, sizeof bc);
    nz_wipe(&g, sizeof g);
    nz_dit_leave(dit);
    return ok;
}

static int nz_gcm(const unsigned char k[32], size_t klen, const unsigned char nonce[12], const unsigned char *aad,
                  size_t aadn, unsigned char *buf, size_t len, int encrypt) {
    return nz_gcm_tag(k, klen, nonce, aad, aadn, buf, len, encrypt, NULL);
}

static void nz_nonce(unsigned char out[12], uint64_t n) {
    memset(out, 0, 4);
    for (int i = 0; i < 8; i++) {
        out[11 - i] = (unsigned char)(n >> (8 * i));
    }
}

/* EncryptAndHash: LEN bytes of PT to OUT (LEN + 16 when there is a key). The bytes written. */
static size_t nz_encrypt_and_hash(pic_noise_hs *hs, const void *pt, size_t len, unsigned char *out) {
    unsigned char nonce[12];
    if (len) {
        memmove(out, pt, len);
    }
    if (!hs->has_k) {
        nz_mix_hash(hs, out, len);
        return len;
    }
    nz_nonce(nonce, hs->n++);
    (void)nz_gcm(hs->k, 32, nonce, hs->h, 32, out, len, 1);
    nz_mix_hash(hs, out, len + 16);
    return len + 16;
}

/* DecryptAndHash of LEN bytes of CT (its tag included when there is a key) into OUT. The
 * plaintext's length, or -1. */
static long nz_decrypt_and_hash(pic_noise_hs *hs, const unsigned char *ct, size_t len, unsigned char *out) {
    unsigned char nonce[12], h[32], tag[16];
    size_t pn;
    if (!hs->has_k) {
        memmove(out, ct, len);
        nz_mix_hash(hs, ct, len);
        return (long)len;
    }
    if (len < 16) {
        return -1;
    }
    pn = len - 16;
    memcpy(h, hs->h, 32);
    memcpy(tag, ct + pn, 16);
    nz_mix_hash(hs, ct, len); /* the hash covers the ciphertext, so take it before OUT may overwrite it */
    /* Only the plaintext's bytes go to OUT: a caller sizes OUT for the plaintext alone. */
    memmove(out, ct, pn);
    nz_nonce(nonce, hs->n);
    if (!nz_gcm_tag(hs->k, 32, nonce, h, 32, out, pn, 0, tag)) {
        nz_wipe(out, pn);
        nz_wipe(h, sizeof h);
        nz_wipe(tag, sizeof tag);
        return -1;
    }
    nz_wipe(h, sizeof h);
    nz_wipe(tag, sizeof tag);
    hs->n++;
    return (long)pn;
}

/* ---- the handshake ------------------------------------------------------------- */

static void nz_init(pic_noise_hs *hs, const char *name, int initiator, const pic_noise_keypair *s,
                    const unsigned char *rs, const unsigned char *psk, const unsigned char *prologue,
                    size_t prologue_len) {
    size_t nn = strlen(name);
    memset(hs, 0, sizeof *hs);
    hs->initiator = initiator;
    hs->psk_mode = psk != NULL;
    if (nn <= 32) { /* zero-padded, or hashed when longer (5.2) */
        memcpy(hs->h, name, nn);
    } else {
        pic_noise_sha256(hs->h, name, nn, NULL, 0);
    }
    memcpy(hs->ck, hs->h, 32);
    hs->s = *s;
    if (psk) {
        memcpy(hs->psk, psk, 32);
    }
    nz_mix_hash(hs, prologue, prologue_len);
    if (initiator) { /* <- s, the pre-message */
        memcpy(hs->rs, rs, PIC_NOISE_PUB);
        nz_mix_hash(hs, hs->rs, PIC_NOISE_PUB);
    } else {
        nz_mix_hash(hs, hs->s.pub, PIC_NOISE_PUB);
    }
}

void pic_noise_hs_init(pic_noise_hs *hs, int initiator, const pic_noise_keypair *s, const unsigned char *rs,
                       const unsigned char *psk, const unsigned char *prologue, size_t prologue_len) {
    nz_init(hs, psk ? NZ_IKPSK1 : NZ_IK, initiator, s, rs, psk, prologue, prologue_len);
}

void pic_noise_hs_init_prekey(pic_noise_hs *hs, int initiator, const pic_noise_keypair *s, const unsigned char *rs,
                              const unsigned char *prologue, size_t prologue_len) {
    nz_init(hs, PIC_NOISE_IKPREKEY, initiator, s, rs, NULL, prologue, prologue_len);
    hs->prekey_mode = 1;
}

int pic_noise_hs_ephemeral(pic_noise_hs *hs, const unsigned char *priv) {
    hs->fixed_e = 1;
    return pic_noise_keypair_make(&hs->e, priv);
}

/* The token e: this side's ephemeral to OUT. */
static int nz_write_e(pic_noise_hs *hs, unsigned char *out) {
    if (!hs->fixed_e && pic_noise_keypair_make(&hs->e, NULL) != 0) {
        return -1;
    }
    memcpy(out, hs->e.pub, PIC_NOISE_PUB);
    nz_mix_hash(hs, hs->e.pub, PIC_NOISE_PUB);
    if (hs->psk_mode) { /* 9.2 */
        nz_mix_key(hs, hs->e.pub, PIC_NOISE_PUB);
    }
    return 0;
}

static int nz_read_e(pic_noise_hs *hs, const unsigned char *in) {
    memcpy(hs->re, in, PIC_NOISE_PUB);
    if (!pic_noise_pub_valid(hs->re)) {
        return -1;
    }
    nz_mix_hash(hs, hs->re, PIC_NOISE_PUB);
    if (hs->psk_mode) {
        nz_mix_key(hs, hs->re, PIC_NOISE_PUB);
    }
    return 0;
}

static int nz_mix_dh(pic_noise_hs *hs, const unsigned char priv[32], const unsigned char pub[PIC_NOISE_PUB]) {
    unsigned char d[32];
    if (nz_dh(d, priv, pub) != 0) {
        return -1;
    }
    nz_mix_key(hs, d, 32);
    nz_wipe(d, sizeof d);
    return 0;
}

/* Message 1's e, es, s, ss: NZ_M1_HEAD bytes. */
#define NZ_M1_HEAD (PIC_NOISE_PUB + PIC_NOISE_PUB + 16)
/* A split read between its halves, and a state a refused call wiped. */
#define NZ_BEGUN 3
#define NZ_DEAD (-1)

static int nz_write1_head(pic_noise_hs *hs, unsigned char *out) {
    if (nz_write_e(hs, out) != 0 || nz_mix_dh(hs, hs->e.priv, hs->rs) != 0) { /* e, es */
        return -1;
    }
    (void)nz_encrypt_and_hash(hs, hs->s.pub, PIC_NOISE_PUB, out + PIC_NOISE_PUB); /* s */
    return nz_mix_dh(hs, hs->s.priv, hs->rs);                                      /* ss */
}

static int nz_read1_head(pic_noise_hs *hs, const unsigned char *msg) {
    unsigned char s[PIC_NOISE_PUB + 16];
    if (nz_read_e(hs, msg) != 0 || nz_mix_dh(hs, hs->s.priv, hs->re) != 0) { /* e, es */
        return -1;
    }
    if (nz_decrypt_and_hash(hs, msg + PIC_NOISE_PUB, PIC_NOISE_PUB + 16, s) != PIC_NOISE_PUB) { /* s */
        nz_wipe(s, sizeof s);
        return -1;
    }
    memcpy(hs->rs, s, PIC_NOISE_PUB);
    nz_wipe(s, sizeof s);
    if (!pic_noise_pub_valid(hs->rs) || nz_mix_dh(hs, hs->s.priv, hs->rs) != 0) { /* ss */
        return -1;
    }
    return 0;
}

int pic_noise_write1(pic_noise_hs *hs, const void *payload, size_t len, unsigned char *out, size_t cap, size_t *n) {
    size_t o = NZ_M1_HEAD;
    if (!hs->initiator || hs->prekey_mode || hs->step != 0 || len > cap || cap - len < NZ_M1_HEAD + 16) {
        return -1;
    }
    if (nz_write1_head(hs, out) != 0) {
        return -1;
    }
    if (hs->psk_mode) {
        nz_mix_key_and_hash(hs, hs->psk, 32);
    }
    o += nz_encrypt_and_hash(hs, payload, len, out + o);
    hs->step = 1;
    *n = o;
    return 0;
}

int pic_noise_read1(pic_noise_hs *hs, const unsigned char *msg, size_t len, unsigned char *out, size_t cap, size_t *n) {
    long pn;
    if (hs->initiator || hs->prekey_mode || hs->step != 0 || len < NZ_M1_HEAD + 16 ||
        cap < len - (NZ_M1_HEAD + 16)) {
        return -1;
    }
    if (nz_read1_head(hs, msg) != 0) {
        return -1;
    }
    if (hs->psk_mode) {
        nz_mix_key_and_hash(hs, hs->psk, 32);
    }
    pn = nz_decrypt_and_hash(hs, msg + NZ_M1_HEAD, len - NZ_M1_HEAD, out);
    if (pn < 0) {
        return -1;
    }
    *n = (size_t)pn;
    hs->step = 1;
    return 0;
}

/* ---- message 1 with the early tag and a prekey ------------------------------------- */

static int nz_refuse(pic_noise_hs *hs) {
    nz_wipe(hs, sizeof *hs);
    hs->step = NZ_DEAD;
    return -1;
}

/* MixKey(DH(PRIV, PUB)), refusing an invalid point and an all-zero output. */
static int nz_mix_dh_nonzero(pic_noise_hs *hs, const unsigned char priv[32], const unsigned char pub[PIC_NOISE_PUB]) {
    unsigned char d[32];
    uint32_t zero;
    if (nz_dh(d, priv, pub) != 0) {
        return -1;
    }
    zero = nz_is_zero_ct(d, sizeof d);
    if (!zero) {
        nz_mix_key(hs, d, 32);
    }
    nz_wipe(d, sizeof d);
    return zero ? -1 : 0;
}

/* BIND only with a prekey, and a length only with a bind. */
static int nz_bind_ok(const void *prekey, const unsigned char *bind, size_t bind_len) {
    return (prekey || !bind) && (bind || !bind_len);
}

int pic_noise_write1_prekey(pic_noise_hs *hs, const unsigned char prekey[PIC_NOISE_PUB], const unsigned char *bind,
                            size_t bind_len, const void *payload, size_t len, unsigned char *out, size_t cap, size_t *n) {
    size_t o = NZ_M1_HEAD;
    if (!hs->initiator || !hs->prekey_mode || hs->psk_mode || hs->step != 0 || !nz_bind_ok(prekey, bind, bind_len) ||
        len > cap || cap - len < NZ_M1_HEAD + 16 + 16 || (prekey && !pic_noise_pub_valid(prekey))) {
        return nz_refuse(hs);
    }
    if (nz_write1_head(hs, out) != 0) {
        return nz_refuse(hs);
    }
    o += nz_encrypt_and_hash(hs, NULL, 0, out + o); /* the early tag */
    if (prekey) {
        nz_mix_hash(hs, bind, bind_len);
        if (nz_mix_dh_nonzero(hs, hs->e.priv, prekey) != 0 || nz_mix_dh_nonzero(hs, hs->s.priv, prekey) != 0) {
            return nz_refuse(hs);
        }
    }
    o += nz_encrypt_and_hash(hs, payload, len, out + o);
    hs->step = 1;
    *n = o;
    return 0;
}

int pic_noise_read1_begin(pic_noise_hs *hs, const unsigned char *msg, size_t len, size_t *used) {
    unsigned char none[1];
    if (hs->initiator || !hs->prekey_mode || hs->psk_mode || hs->step != 0 || len < NZ_M1_HEAD + 16) {
        return nz_refuse(hs);
    }
    if (nz_read1_head(hs, msg) != 0 || nz_decrypt_and_hash(hs, msg + NZ_M1_HEAD, 16, none) != 0) {
        return nz_refuse(hs);
    }
    hs->step = NZ_BEGUN;
    *used = NZ_M1_HEAD + 16;
    return 0;
}

int pic_noise_read1_finish(pic_noise_hs *hs, const unsigned char *payload, size_t len, const pic_noise_keypair *prekey,
                           const unsigned char *bind, size_t bind_len, unsigned char *out, size_t cap, size_t *n) {
    long pn;
    if (hs->initiator || !hs->prekey_mode || hs->psk_mode || hs->step != NZ_BEGUN ||
        !nz_bind_ok(prekey, bind, bind_len) || len < 16 || cap < len - 16) {
        return nz_refuse(hs);
    }
    if (prekey) {
        nz_mix_hash(hs, bind, bind_len);
        if (nz_mix_dh_nonzero(hs, prekey->priv, hs->re) != 0 || nz_mix_dh_nonzero(hs, prekey->priv, hs->rs) != 0) {
            return nz_refuse(hs);
        }
    }
    pn = nz_decrypt_and_hash(hs, payload, len, out);
    if (pn < 0) {
        return nz_refuse(hs);
    }
    *n = (size_t)pn;
    hs->step = 1;
    return 0;
}

int pic_noise_write2(pic_noise_hs *hs, const void *payload, size_t len, unsigned char *out, size_t cap, size_t *n) {
    size_t o = PIC_NOISE_PUB;
    if (hs->initiator || hs->step != 1 || len > cap || cap - len < PIC_NOISE_PUB + 16) {
        return -1;
    }
    if (nz_write_e(hs, out) != 0 || nz_mix_dh(hs, hs->e.priv, hs->re) != 0 || /* e, ee */
        nz_mix_dh(hs, hs->e.priv, hs->rs) != 0) {                             /* se */
        return -1;
    }
    o += nz_encrypt_and_hash(hs, payload, len, out + o);
    hs->step = 2;
    *n = o;
    return 0;
}

int pic_noise_read2(pic_noise_hs *hs, const unsigned char *msg, size_t len, unsigned char *out, size_t cap, size_t *n) {
    long pn;
    if (!hs->initiator || hs->step != 1 || len < PIC_NOISE_PUB + 16 || cap < len - PIC_NOISE_PUB - 16) {
        return -1;
    }
    if (nz_read_e(hs, msg) != 0 || nz_mix_dh(hs, hs->e.priv, hs->re) != 0 || /* e, ee */
        nz_mix_dh(hs, hs->s.priv, hs->re) != 0) {                            /* se */
        return -1;
    }
    pn = nz_decrypt_and_hash(hs, msg + PIC_NOISE_PUB, len - PIC_NOISE_PUB, out);
    if (pn < 0) {
        return -1;
    }
    *n = (size_t)pn;
    hs->step = 2;
    return 0;
}

int pic_noise_split(const pic_noise_hs *hs, unsigned char up[32], unsigned char down[32]) {
    if (hs->step != 2) {
        nz_wipe(up, 32);
        nz_wipe(down, 32);
        return -1;
    }
    nz_hkdf(hs->ck, NULL, 0, up, down, NULL);
    return 0;
}

void pic_noise_sas(const unsigned char h[32], char out[7]) {
    unsigned char d[32];
    uint32_t v;
    static const char label[] = "pic-rc/1 sas";
    pic_noise_hmac(d, h, 32, label, sizeof label - 1, NULL, 0);
    v = ((uint32_t)d[0] << 24) | ((uint32_t)d[1] << 16) | ((uint32_t)d[2] << 8) | (uint32_t)d[3];
    nz_wipe(d, sizeof d);
    v %= 1000000u;
    for (int i = 5; i >= 0; i--) {
        out[i] = (char)('0' + v % 10);
        v /= 10;
    }
    out[6] = '\0';
}

void pic_noise_hs_wipe(pic_noise_hs *hs) { nz_wipe(hs, sizeof *hs); }

/* ---- records and the transport (section 3) ------------------------------------- */

size_t pic_noise_head(int type, const unsigned char sid[PIC_NOISE_SID], const unsigned char *msg, size_t len,
                      unsigned char *out) {
    out[0] = (unsigned char)type;
    memcpy(out + 1, sid, PIC_NOISE_SID);
    if (len) {
        memmove(out + 1 + PIC_NOISE_SID, msg, len);
    }
    return 1 + PIC_NOISE_SID + len;
}

void pic_noise_transport_init(pic_noise_transport *t, int initiator, const unsigned char sid[PIC_NOISE_SID],
                              const unsigned char up[32], const unsigned char down[32]) {
    memset(t, 0, sizeof *t);
    memcpy(t->sid, sid, PIC_NOISE_SID);
    memcpy(t->send_k, initiator ? up : down, 32);
    memcpy(t->recv_k, initiator ? down : up, 32);
    t->last = -1;
}

size_t pic_noise_record(pic_noise_transport *t, int flag, const void *data, size_t len, unsigned char *out) {
    unsigned char nonce[12];
    uint64_t n = t->send_n++;
    size_t o = 1 + PIC_NOISE_SID;
    if (len > PIC_NOISE_CHUNK) {
        len = PIC_NOISE_CHUNK;
    }
    out[0] = PIC_NOISE_REC_DATA;
    memcpy(out + 1, t->sid, PIC_NOISE_SID);
    for (int i = 0; i < 8; i++) {
        out[o + (size_t)i] = (unsigned char)(n >> (8 * (7 - i)));
    }
    o += 8;
    out[o] = (unsigned char)flag;
    if (len) {
        memcpy(out + o + 1, data, len);
    }
    nz_nonce(nonce, n);
    (void)nz_gcm(t->send_k, 32, nonce, NULL, 0, out + o, len + 1, 1);
    return o + len + 1 + 16;
}

int pic_noise_open_record(pic_noise_transport *t, const unsigned char *rec, size_t len, int *flag, unsigned char *out,
                          size_t *n, int *gap) {
    unsigned char buf[PIC_NOISE_RECORD_CAP], nonce[12];
    uint64_t c = 0;
    size_t body;
    const size_t head = 1 + PIC_NOISE_SID + 8;
    if (len < head + 1 + 16 || len > PIC_NOISE_RECORD_CAP || rec[0] != PIC_NOISE_REC_DATA ||
        memcmp(rec + 1, t->sid, PIC_NOISE_SID) != 0) {
        return -1;
    }
    for (int i = 0; i < 8; i++) {
        c = (c << 8) | rec[1 + PIC_NOISE_SID + (size_t)i];
    }
    if (c >= (1ull << 32) || (int64_t)c <= t->last) { /* past 2^32, as the page, a replay or a duplicate: dropped unread */
        return -1;
    }
    body = len - head - 16;
    memcpy(buf, rec + head, len - head);
    nz_nonce(nonce, c);
    if (!nz_gcm(t->recv_k, 32, nonce, NULL, 0, buf, body, 0)) {
        nz_wipe(buf, sizeof buf);
        return -1;
    }
    if (buf[0] > 1) {
        nz_wipe(buf, sizeof buf);
        return -1;
    }
    *gap = (int64_t)c > t->last + 1;
    t->last = (int64_t)c;
    *flag = buf[0];
    *n = body - 1;
    memcpy(out, buf + 1, body - 1);
    nz_wipe(buf, sizeof buf);
    return 0;
}

/* ---- base64url ------------------------------------------------------------------ */

static char nz_b64_enc_ct(uint32_t v) {
    uint32_t x = nz_ct_barrier_u32(v & 63u);
    uint32_t c = (uint32_t)'A' + x;
    c += nz_ct_ge_mask(x, 26u) & 6u;
    c -= nz_ct_ge_mask(x, 52u) & 75u;
    uint32_t m_dash = nz_ct_eq_mask(x, 62u);
    uint32_t m_under = nz_ct_eq_mask(x, 63u);
    uint32_t m_spec = m_dash | m_under;
    c = (c & ~m_spec) | ((uint32_t)'-' & m_dash) | ((uint32_t)'_' & m_under);
    return (char)c;
}

size_t pic_b64u_enc(const unsigned char *in, size_t n, char *out) {
    uint64_t dit = nz_dit_enter();
    size_t o = 0, i = 0;
    for (; i + 3 <= n; i += 3) {
        uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8) | in[i + 2];
        out[o++] = nz_b64_enc_ct(v >> 18);
        out[o++] = nz_b64_enc_ct(v >> 12);
        out[o++] = nz_b64_enc_ct(v >> 6);
        out[o++] = nz_b64_enc_ct(v);
    }
    if (n - i == 1) {
        uint32_t v = (uint32_t)in[i] << 16;
        out[o++] = nz_b64_enc_ct(v >> 18);
        out[o++] = nz_b64_enc_ct(v >> 12);
    } else if (n - i == 2) {
        uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8);
        out[o++] = nz_b64_enc_ct(v >> 18);
        out[o++] = nz_b64_enc_ct(v >> 12);
        out[o++] = nz_b64_enc_ct(v >> 6);
    }
    out[o] = '\0';
    nz_dit_leave(dit);
    return o;
}

static int nz_b64v(char c) {
    uint32_t x = nz_ct_barrier_u32((uint32_t)(unsigned char)c);
    uint32_t m_up = nz_ct_ge_mask(x, (uint32_t)'A') & nz_ct_ge_mask((uint32_t)'Z', x);
    uint32_t m_lo = nz_ct_ge_mask(x, (uint32_t)'a') & nz_ct_ge_mask((uint32_t)'z', x);
    uint32_t m_dig = nz_ct_ge_mask(x, (uint32_t)'0') & nz_ct_ge_mask((uint32_t)'9', x);
    uint32_t m_dash = nz_ct_eq_mask(x, (uint32_t)'-');
    uint32_t m_under = nz_ct_eq_mask(x, (uint32_t)'_');
    uint32_t valid = m_up | m_lo | m_dig | m_dash | m_under;
    uint32_t val = ((x - (uint32_t)'A') & m_up) | ((x - (uint32_t)'a' + 26u) & m_lo) |
                   ((x - (uint32_t)'0' + 52u) & m_dig) | (62u & m_dash) | (63u & m_under);
    return (int)(val & valid) - (int)(~valid & 1u);
}

long pic_b64u_dec(const char *in, size_t n, unsigned char *out, size_t cap) {
    uint64_t dit;
    size_t o = 0;
    uint32_t acc = 0;
    int bits = 0;
    long rc = -1;
    if (n % 4 == 1) {
        return -1;
    }
    dit = nz_dit_enter();
    for (size_t i = 0; i < n; i++) {
        int v = nz_b64v(in[i]);
        if (v < 0) {
            goto fail;
        }
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (o >= cap) {
                goto fail;
            }
            out[o++] = (unsigned char)(acc >> bits);
        }
    }
    if (bits && (acc & ((1u << bits) - 1)) != 0) { /* leftover bits must be zero */
        goto fail;
    }
    rc = (long)o;
    goto out;
fail:
    if (o) {
        nz_wipe(out, o);
    }
out:
    nz_dit_leave(dit);
    return rc;
}

/* ---- Web Push (section 5): VAPID and RFC 8291 --------------------------------------- */

int pic_noise_es256(const unsigned char priv[PIC_NOISE_PRIV], const char *input, unsigned char sig[64]) {
    unsigned char h[32], x[PIC_NOISE_PRIV];
    br_ec_private_key sk;
    uint64_t dit;
    size_t n;
    memcpy(x, priv, sizeof x);
    sk.curve = BR_EC_secp256r1;
    sk.x = x;
    sk.xlen = sizeof x;
    pic_noise_sha256(h, input, strlen(input), NULL, 0);
    dit = nz_dit_enter();
    n = br_ecdsa_i31_sign_raw(&br_ec_p256_m31, &br_sha256_vtable, h, &sk, sig);
    nz_dit_leave(dit);
    nz_wipe(x, sizeof x);
    nz_wipe(h, sizeof h);
    return n == 64 ? 0 : -1;
}

size_t pic_noise_webpush(const pic_noise_keypair *as, const unsigned char salt[16], const unsigned char ua_pub[65],
                         const unsigned char auth[16], const void *pt, size_t len, unsigned char *out) {
    unsigned char ecdh[32], t[32], ikm[32], prk[32], cek[32], nk[32], info[14 + 65 + 65 + 1];
    static const char wp[] = "WebPush: info", ce[] = "Content-Encoding: aes128gcm", cn[] = "Content-Encoding: nonce";
    static const unsigned char z1[2] = {0, 1};
    size_t o = 0;
    if (nz_dh(ecdh, as->priv, ua_pub) != 0) {
        return 0;
    }
    memcpy(info, wp, sizeof wp); /* its NUL is the 0x00 */
    memcpy(info + sizeof wp, ua_pub, 65);
    memcpy(info + sizeof wp + 65, as->pub, 65);
    info[sizeof wp + 130] = 1;
    pic_noise_hmac(t, auth, 16, ecdh, 32, NULL, 0);
    pic_noise_hmac(ikm, t, 32, info, sizeof wp + 131, NULL, 0);
    pic_noise_hmac(prk, salt, 16, ikm, 32, NULL, 0);
    pic_noise_hmac(cek, prk, 32, ce, sizeof ce - 1, z1, 2);
    pic_noise_hmac(nk, prk, 32, cn, sizeof cn - 1, z1, 2);
    memcpy(out, salt, 16);
    o = 16;
    out[o++] = 0x00;
    out[o++] = 0x00;
    out[o++] = 0x10;
    out[o++] = 0x00;
    out[o++] = 65;
    memcpy(out + o, as->pub, 65);
    o += 65;
    if (len) {
        memcpy(out + o, pt, len);
    }
    out[o + len] = 0x02;
    (void)nz_gcm(cek, 16, nk, NULL, 0, out + o, len + 1, 1);
    o += len + 1 + 16;
    nz_wipe(ecdh, sizeof ecdh);
    nz_wipe(t, sizeof t);
    nz_wipe(ikm, sizeof ikm);
    nz_wipe(prk, sizeof prk);
    nz_wipe(cek, sizeof cek);
    nz_wipe(nk, sizeof nk);
    return o;
}

/* ---- typed pairing code (section 2, "A code to type") ------------------------------- */

#define NZ_CODE_SALT "pic-rc/1 code"
#define NZ_CODE_ITER 200000u

static char nz_b32_ct(uint32_t v) {
    uint32_t x = nz_ct_barrier_u32(v & 31u);
    uint32_t c = (uint32_t)'0' + x;
    c += nz_ct_ge_mask(x, 10u) & 7u; /* skip ':'..'@' -> 'A' */
    c += nz_ct_ge_mask(x, 18u) & 1u; /* skip 'I' */
    c += nz_ct_ge_mask(x, 20u) & 1u; /* skip 'L' */
    c += nz_ct_ge_mask(x, 22u) & 1u; /* skip 'O' */
    c += nz_ct_ge_mask(x, 27u) & 1u; /* skip 'U' */
    return (char)c;
}

void pic_noise_code_encode(const unsigned char bits[7], char code[11], char fmt[12]) {
    uint64_t dit = nz_dit_enter();
    uint64_t n = 0;
    for (int i = 0; i < 7; i++) {
        n = (n << 8) | bits[i];
    }
    n >>= 6; /* top 50 of 56 bits */
    for (int i = PIC_NOISE_CODE_LEN - 1; i >= 0; i--) {
        code[i] = nz_b32_ct((uint32_t)(n & 31u));
        n >>= 5;
    }
    code[PIC_NOISE_CODE_LEN] = '\0';
    if (fmt) {
        memcpy(fmt, code, 5);
        fmt[5] = '-';
        memcpy(fmt + 6, code + 5, 5);
        fmt[11] = '\0';
    }
    nz_dit_leave(dit);
}

static void nz_pbkdf2_sha256_block(const br_hmac_key_context *kc, const void *salt, size_t saltn, uint32_t idx,
                                   unsigned iterations, unsigned char out[32]) {
    br_hmac_context hc;
    unsigned char u[32], be[4];
    be[0] = (unsigned char)(idx >> 24);
    be[1] = (unsigned char)(idx >> 16);
    be[2] = (unsigned char)(idx >> 8);
    be[3] = (unsigned char)idx;
    br_hmac_init(&hc, kc, 0);
    br_hmac_update(&hc, salt, saltn);
    br_hmac_update(&hc, be, 4);
    br_hmac_out(&hc, u);
    memcpy(out, u, 32);
    for (unsigned i = 1; i < iterations; i++) {
        br_hmac_init(&hc, kc, 0);
        br_hmac_update(&hc, u, 32);
        br_hmac_out(&hc, u);
        for (size_t j = 0; j < 32; j++) {
            out[j] ^= u[j];
        }
    }
    nz_wipe(u, sizeof u);
    nz_wipe(&hc, sizeof hc);
}

static void nz_code_derive(const char code[10], unsigned char id[16], unsigned char key[32]) {
    br_hmac_key_context kc;
    unsigned char b1[32];
    uint64_t dit = nz_dit_enter();
    br_hmac_key_init(&kc, &br_sha256_vtable, code, PIC_NOISE_CODE_LEN);
    if (id) {
        nz_pbkdf2_sha256_block(&kc, NZ_CODE_SALT, sizeof NZ_CODE_SALT - 1, 1, NZ_CODE_ITER, b1);
        memcpy(id, b1, 16);
        nz_wipe(b1, sizeof b1);
    }
    nz_pbkdf2_sha256_block(&kc, NZ_CODE_SALT, sizeof NZ_CODE_SALT - 1, 2, NZ_CODE_ITER, key);
    nz_wipe(&kc, sizeof kc);
    nz_dit_leave(dit);
}

void pic_noise_code_seal(const char code[10], const unsigned char offer[PIC_NOISE_OFFER], unsigned char id[16],
                         unsigned char box[PIC_NOISE_CODE_BOX]) {
    unsigned char key[32], iv[12];
    memset(iv, 0, sizeof iv);
    nz_code_derive(code, id, key);
    memcpy(box, offer, PIC_NOISE_OFFER);
    (void)nz_gcm(key, 32, iv, (const unsigned char *)NZ_CODE_SALT, sizeof NZ_CODE_SALT - 1, box, PIC_NOISE_OFFER, 1);
    nz_wipe(key, sizeof key);
}

int pic_noise_code_open(const char code[10], const unsigned char box[PIC_NOISE_CODE_BOX],
                        unsigned char offer[PIC_NOISE_OFFER]) {
    unsigned char key[32], iv[12], tmp[PIC_NOISE_CODE_BOX];
    int ok;
    memset(iv, 0, sizeof iv);
    nz_code_derive(code, NULL, key);
    memcpy(tmp, box, sizeof tmp);
    ok = nz_gcm(key, 32, iv, (const unsigned char *)NZ_CODE_SALT, sizeof NZ_CODE_SALT - 1, tmp, PIC_NOISE_OFFER, 0);
    if (ok) {
        memcpy(offer, tmp, PIC_NOISE_OFFER);
    } else {
        nz_wipe(offer, PIC_NOISE_OFFER);
    }
    nz_wipe(tmp, sizeof tmp);
    nz_wipe(key, sizeof key);
    return ok ? 0 : -1;
}
