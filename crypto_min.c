// crypto_min — self-contained SHA-256, HMAC-SHA256, PBKDF2-HMAC-SHA256
// and AES-256-CBC (PKCS7). Small enough for embedded targets, no deps.
#include "crypto_min.h"
#include <string.h>

// ---------- SHA-256 ----------
static const uint32_t K256[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static uint32_t rotr32(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

static void sha256_block(uint32_t h[8], const uint8_t *p) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
               ((uint32_t)p[i * 4 + 2] << 8) | (uint32_t)p[i * 4 + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
    uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = hh + S1 + ch + K256[i] + w[i];
        uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        hh = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

typedef struct {
    uint32_t h[8];
    uint8_t buf[64];
    size_t n;
    uint64_t total;
} Sha256;

static void sha_init(Sha256 *s) {
    static const uint32_t iv[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };
    memcpy(s->h, iv, sizeof iv);
    s->n = 0;
    s->total = 0;
}

static void sha_update(Sha256 *s, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    s->total += len;
    if (s->n) {
        size_t take = 64 - s->n;
        if (take > len) take = len;
        memcpy(s->buf + s->n, p, take);
        s->n += take; p += take; len -= take;
        if (s->n == 64) { sha256_block(s->h, s->buf); s->n = 0; }
    }
    while (len >= 64) { sha256_block(s->h, p); p += 64; len -= 64; }
    if (len) { memcpy(s->buf, p, len); s->n = len; }
}

static void sha_final(Sha256 *s, uint8_t out[32]) {
    uint64_t bits = s->total * 8;
    uint8_t pad = 0x80;
    sha_update(s, &pad, 1);
    uint8_t zero = 0;
    while (s->n != 56) sha_update(s, &zero, 1);
    uint8_t lenb[8];
    for (int i = 0; i < 8; i++) lenb[i] = (uint8_t)(bits >> (56 - 8 * i));
    sha_update(s, lenb, 8);
    for (int i = 0; i < 8; i++) {
        out[i * 4] = (uint8_t)(s->h[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(s->h[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(s->h[i] >> 8);
        out[i * 4 + 3] = (uint8_t)s->h[i];
    }
}

void min_sha256(const void *data, size_t len, uint8_t out[32]) {
    Sha256 s;
    sha_init(&s);
    if (len) sha_update(&s, data, len);
    sha_final(&s, out);
}

// ---------- HMAC-SHA256 / PBKDF2 ----------
typedef struct { Sha256 inner; Sha256 outer; } HKey;

static void hkey_init(HKey *hk, const uint8_t *key, size_t keylen) {
    uint8_t k[64], p[64];
    memset(k, 0, sizeof k);
    if (keylen > 64) min_sha256(key, keylen, k);
    else if (keylen) memcpy(k, key, keylen);
    sha_init(&hk->inner);
    for (int i = 0; i < 64; i++) p[i] = (uint8_t)(k[i] ^ 0x36);
    sha_update(&hk->inner, p, 64);
    sha_init(&hk->outer);
    for (int i = 0; i < 64; i++) p[i] = (uint8_t)(k[i] ^ 0x5c);
    sha_update(&hk->outer, p, 64);
    memset(k, 0, sizeof k);
    memset(p, 0, sizeof p);
}

static void hkey_hmac2(const HKey *hk, const void *a, size_t alen,
                       const void *b, size_t blen, uint8_t out[32]) {
    Sha256 c = hk->inner;
    uint8_t ih[32];
    if (alen) sha_update(&c, a, alen);
    if (blen) sha_update(&c, b, blen);
    sha_final(&c, ih);
    c = hk->outer;
    sha_update(&c, ih, 32);
    sha_final(&c, out);
}

void min_hmac_sha256(const void *key, size_t keylen,
                     const void *data, size_t datalen, uint8_t out[32]) {
    HKey hk;
    hkey_init(&hk, (const uint8_t *)key, keylen);
    hkey_hmac2(&hk, data, datalen, NULL, 0, out);
}

void min_pbkdf2_sha256(const void *pass, size_t passlen,
                       const void *salt, size_t saltlen, int iters,
                       uint8_t *out, size_t outlen) {
    HKey hk;
    hkey_init(&hk, (const uint8_t *)pass, passlen);
    uint8_t u[32], t[32];
    uint32_t blk = 1;
    size_t done = 0;
    while (done < outlen) {
        uint8_t ib[4] = { (uint8_t)(blk >> 24), (uint8_t)(blk >> 16),
                          (uint8_t)(blk >> 8), (uint8_t)blk };
        hkey_hmac2(&hk, salt, saltlen, ib, 4, u);
        memcpy(t, u, 32);
        for (int it = 1; it < iters; it++) {
            hkey_hmac2(&hk, u, 32, NULL, 0, u);
            for (int j = 0; j < 32; j++) t[j] ^= u[j];
        }
        size_t n = outlen - done < 32 ? outlen - done : 32;
        memcpy(out + done, t, n);
        done += n;
        blk++;
    }
    memset(u, 0, sizeof u);
    memset(t, 0, sizeof t);
}

// ---------- AES-256 ----------
static uint8_t SBOX[256], ISBOX[256];

static uint8_t gf_mul(uint8_t a, uint8_t b) {
    uint8_t p = 0;
    for (int i = 0; i < 8; i++) {
        if (b & 1) p ^= a;
        uint8_t hi = a & 0x80;
        a = (uint8_t)(a << 1);
        if (hi) a ^= 0x1b;
        b >>= 1;
    }
    return p;
}

static uint8_t gf_inv(uint8_t a) {
    if (!a) return 0;
    uint8_t r = 1, base = a;
    for (int e = 254; e; e >>= 1) {
        if (e & 1) r = gf_mul(r, base);
        base = gf_mul(base, base);
    }
    return r;
}

static uint8_t rotl8(uint8_t x, int n) { return (uint8_t)((x << n) | (x >> (8 - n))); }

static void aes_init(void) {
    if (SBOX[0]) return;
    for (int i = 0; i < 256; i++) {
        uint8_t v = gf_inv((uint8_t)i);
        uint8_t s = (uint8_t)(v ^ rotl8(v, 1) ^ rotl8(v, 2) ^ rotl8(v, 3) ^ rotl8(v, 4) ^ 0x63);
        SBOX[i] = s;
        ISBOX[s] = (uint8_t)i;
    }
}

typedef struct { uint8_t rk[240]; } Aes256;

static void aes256_expand(Aes256 *ks, const uint8_t key[32]) {
    uint8_t w[240];
    memcpy(w, key, 32);
    uint8_t rcon = 1;
    for (int i = 8; i < 60; i++) {
        uint8_t t[4];
        memcpy(t, w + (i - 1) * 4, 4);
        if (i % 8 == 0) {
            uint8_t t0 = t[0];
            t[0] = (uint8_t)(SBOX[t[1]] ^ rcon);
            t[1] = SBOX[t[2]];
            t[2] = SBOX[t[3]];
            t[3] = SBOX[t0];
            rcon = gf_mul(rcon, 2);
        } else if (i % 8 == 4) {
            for (int j = 0; j < 4; j++) t[j] = SBOX[t[j]];
        }
        for (int j = 0; j < 4; j++)
            w[i * 4 + j] = (uint8_t)(w[(i - 8) * 4 + j] ^ t[j]);
    }
    memcpy(ks->rk, w, 240);
    memset(w, 0, sizeof w);
}

static void add_rk(uint8_t s[16], const uint8_t *rk) {
    for (int i = 0; i < 16; i++) s[i] ^= rk[i];
}

static void shift_rows(uint8_t s[16]) {
    uint8_t t[16];
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++)
            t[r + 4 * c] = s[r + 4 * ((c + r) % 4)];
    memcpy(s, t, 16);
}

static void inv_shift_rows(uint8_t s[16]) {
    uint8_t t[16];
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++)
            t[r + 4 * ((c + r) % 4)] = s[r + 4 * c];
    memcpy(s, t, 16);
}

static uint8_t xt(uint8_t x) { return (uint8_t)((x << 1) ^ ((x & 0x80) ? 0x1b : 0)); }

static void mix_columns(uint8_t s[16]) {
    for (int c = 0; c < 4; c++) {
        uint8_t *col = s + 4 * c;
        uint8_t a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
        uint8_t t = (uint8_t)(a0 ^ a1 ^ a2 ^ a3);
        col[0] = (uint8_t)(a0 ^ t ^ xt((uint8_t)(a0 ^ a1)));
        col[1] = (uint8_t)(a1 ^ t ^ xt((uint8_t)(a1 ^ a2)));
        col[2] = (uint8_t)(a2 ^ t ^ xt((uint8_t)(a2 ^ a3)));
        col[3] = (uint8_t)(a3 ^ t ^ xt((uint8_t)(a3 ^ a0)));
    }
}

static void inv_mix_columns(uint8_t s[16]) {
    for (int c = 0; c < 4; c++) {
        uint8_t *col = s + 4 * c;
        uint8_t a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
        col[0] = (uint8_t)(gf_mul(a0, 14) ^ gf_mul(a1, 11) ^ gf_mul(a2, 13) ^ gf_mul(a3, 9));
        col[1] = (uint8_t)(gf_mul(a0, 9) ^ gf_mul(a1, 14) ^ gf_mul(a2, 11) ^ gf_mul(a3, 13));
        col[2] = (uint8_t)(gf_mul(a0, 13) ^ gf_mul(a1, 9) ^ gf_mul(a2, 14) ^ gf_mul(a3, 11));
        col[3] = (uint8_t)(gf_mul(a0, 11) ^ gf_mul(a1, 13) ^ gf_mul(a2, 9) ^ gf_mul(a3, 14));
    }
}

static void aes256_enc_block(const Aes256 *ks, const uint8_t in[16], uint8_t out[16]) {
    uint8_t s[16];
    memcpy(s, in, 16);
    add_rk(s, ks->rk);
    for (int r = 1; r < 14; r++) {
        for (int i = 0; i < 16; i++) s[i] = SBOX[s[i]];
        shift_rows(s);
        mix_columns(s);
        add_rk(s, ks->rk + r * 16);
    }
    for (int i = 0; i < 16; i++) s[i] = SBOX[s[i]];
    shift_rows(s);
    add_rk(s, ks->rk + 14 * 16);
    memcpy(out, s, 16);
}

static void aes256_dec_block(const Aes256 *ks, const uint8_t in[16], uint8_t out[16]) {
    uint8_t s[16];
    memcpy(s, in, 16);
    add_rk(s, ks->rk + 14 * 16);
    for (int r = 13; r >= 1; r--) {
        inv_shift_rows(s);
        for (int i = 0; i < 16; i++) s[i] = ISBOX[s[i]];
        add_rk(s, ks->rk + r * 16);
        inv_mix_columns(s);
    }
    inv_shift_rows(s);
    for (int i = 0; i < 16; i++) s[i] = ISBOX[s[i]];
    add_rk(s, ks->rk);
    memcpy(out, s, 16);
}

int min_aes256_cbc(const uint8_t key[32], const uint8_t iv[16],
                   const uint8_t *in, size_t inlen,
                   uint8_t *out, size_t *outlen, int enc) {
    aes_init();
    Aes256 ks;
    aes256_expand(&ks, key);
    *outlen = 0;
    if (enc) {
        uint8_t pad = (uint8_t)(16 - (inlen % 16));
        uint8_t prev[16];
        memcpy(prev, iv, 16);
        size_t full = inlen - (inlen % 16);
        for (size_t off = 0; off < full; off += 16) {
            uint8_t blk[16];
            for (int i = 0; i < 16; i++) blk[i] = (uint8_t)(in[off + i] ^ prev[i]);
            aes256_enc_block(&ks, blk, out + off);
            memcpy(prev, out + off, 16);
        }
        uint8_t blk[16];
        size_t rem = inlen - full;
        if (rem) memcpy(blk, in + full, rem);
        for (size_t i = rem; i < 16; i++) blk[i] = pad;
        for (int i = 0; i < 16; i++) blk[i] ^= prev[i];
        aes256_enc_block(&ks, blk, out + full);
        *outlen = full + 16;
        memset(ks.rk, 0, sizeof ks.rk);
        return 0;
    }
    if (inlen == 0 || (inlen % 16) != 0) return -1;
    uint8_t prev[16];
    memcpy(prev, iv, 16);
    for (size_t off = 0; off < inlen; off += 16) {
        uint8_t dec[16];
        aes256_dec_block(&ks, in + off, dec);
        for (int i = 0; i < 16; i++) out[off + i] = (uint8_t)(dec[i] ^ prev[i]);
        memcpy(prev, in + off, 16);
    }
    uint8_t pad = out[inlen - 1];
    if (pad == 0 || pad > 16 || pad > inlen) return -1;
    for (size_t i = 0; i < pad; i++)
        if (out[inlen - 1 - i] != pad) return -1;
    *outlen = inlen - pad;
    memset(ks.rk, 0, sizeof ks.rk);
    return 0;
}
