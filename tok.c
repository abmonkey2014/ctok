#include "tok.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef CTOK_VEX
#include "vex/vex_platform.h"
#else
#include <sys/stat.h>
#include <unistd.h>
#endif
#ifdef __APPLE__
#include <CommonCrypto/CommonCryptor.h>
#include <CommonCrypto/CommonHMAC.h>
#elif defined(CTOK_MIN_CRYPTO)
#include "crypto_min.h"
#else
#include <openssl/evp.h>
#include <openssl/core_names.h>
#include <openssl/params.h>
#endif

#define KDF_ITER 250000
#define KEY_LEN 32
#define MAC_LEN 32
#define DK_LEN 64          // enc key [0:32] + mac key [32:64]

#ifdef __APPLE__
static void pbkdf2_sha256(const char *pass, size_t passlen,
                          const unsigned char *salt, size_t saltlen,
                          unsigned char *out, size_t outlen) {
    uint32_t blk = 1;
    size_t done = 0;
    while (done < outlen) {
        CCHmacContext ctx;
        unsigned char u[CC_SHA256_DIGEST_LENGTH], t[CC_SHA256_DIGEST_LENGTH];
        CCHmacInit(&ctx, kCCHmacAlgSHA256, pass, passlen);
        CCHmacUpdate(&ctx, salt, saltlen);
        unsigned char ib[4] = { (unsigned char)(blk >> 24), (unsigned char)(blk >> 16), (unsigned char)(blk >> 8), (unsigned char)blk };
        CCHmacUpdate(&ctx, ib, 4);
        CCHmacFinal(&ctx, u);
        memcpy(t, u, sizeof t);
        for (int i = 1; i < KDF_ITER; i++) {
            CCHmacInit(&ctx, kCCHmacAlgSHA256, pass, passlen);
            CCHmacUpdate(&ctx, u, sizeof u);
            CCHmacFinal(&ctx, u);
            for (int j = 0; j < (int)sizeof t; j++) t[j] ^= u[j];
        }
        size_t n = outlen - done < sizeof t ? outlen - done : sizeof t;
        memcpy(out + done, t, n);
        done += n;
        blk++;
    }
}
static void hmac_sha256(const unsigned char *key, size_t keylen,
                        const unsigned char *data, size_t datalen,
                        unsigned char out[MAC_LEN]) {
    CCHmac(kCCHmacAlgSHA256, key, keylen, data, datalen, out);
}
static int aes_cbc(const unsigned char *key, const unsigned char *iv,
                   const unsigned char *in, size_t inlen,
                   unsigned char *out, size_t *outlen, int enc) {
    CCCryptorStatus st = CCCrypt(enc ? kCCEncrypt : kCCDecrypt, kCCAlgorithmAES, kCCOptionPKCS7Padding,
                                 key, KEY_LEN, iv, in, inlen, out, inlen + 16, outlen);
    return st == kCCSuccess ? 0 : -1;
}
#elif defined(CTOK_MIN_CRYPTO)
static void pbkdf2_sha256(const char *pass, size_t passlen,
                          const unsigned char *salt, size_t saltlen,
                          unsigned char *out, size_t outlen) {
    min_pbkdf2_sha256(pass, passlen, salt, saltlen, KDF_ITER, out, outlen);
}
static void hmac_sha256(const unsigned char *key, size_t keylen,
                        const unsigned char *data, size_t datalen,
                        unsigned char out[MAC_LEN]) {
    min_hmac_sha256(key, keylen, data, datalen, out);
}
static int aes_cbc(const unsigned char *key, const unsigned char *iv,
                   const unsigned char *in, size_t inlen,
                   unsigned char *out, size_t *outlen, int enc) {
    return min_aes256_cbc(key, iv, in, inlen, out, outlen, enc);
}
#else
static void pbkdf2_sha256(const char *pass, size_t passlen,
                          const unsigned char *salt, size_t saltlen,
                          unsigned char *out, size_t outlen) {
    PKCS5_PBKDF2_HMAC(pass, (int)passlen, salt, (int)saltlen,
                      KDF_ITER, EVP_sha256(), (int)outlen, out);
}

// HMAC-SHA256 via EVP_MAC (OpenSSL 3.x non-deprecated API)
static void hmac_sha256(const unsigned char *key, size_t keylen,
                        const unsigned char *data, size_t datalen,
                        unsigned char out[MAC_LEN]) {
    EVP_MAC *mac = EVP_MAC_fetch(NULL, "HMAC", NULL);
    EVP_MAC_CTX *ctx = EVP_MAC_CTX_new(mac);
    size_t olen = 0;
    OSSL_PARAM params[2] = {
        OSSL_PARAM_construct_utf8_string(OSSL_MAC_PARAM_DIGEST, "SHA256", 0),
        OSSL_PARAM_construct_end()
    };
    if (ctx && EVP_MAC_init(ctx, key, keylen, params)) {
        EVP_MAC_update(ctx, data, datalen);
        EVP_MAC_final(ctx, out, &olen, MAC_LEN);
    }
    EVP_MAC_CTX_free(ctx);
    EVP_MAC_free(mac);
}

// AES-256-CBC with PKCS7 padding via EVP
static int aes_cbc(const unsigned char *key, const unsigned char *iv,
                   const unsigned char *in, size_t inlen,
                   unsigned char *out, size_t *outlen, int enc) {
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    const EVP_CIPHER *c = EVP_aes_256_cbc();
    int ok = 0, fin = 0, olen = 0;
    if (!ctx) return -1;
    *outlen = 0;
    if (enc) {
        ok = EVP_EncryptInit_ex(ctx, c, NULL, key, iv)
          && EVP_EncryptUpdate(ctx, out, &olen, in, (int)inlen)
          && EVP_EncryptFinal_ex(ctx, out + olen, &fin);
        *outlen = (size_t)olen + (size_t)fin;
    } else {
        ok = EVP_DecryptInit_ex(ctx, c, NULL, key, iv)
          && EVP_DecryptUpdate(ctx, out, &olen, in, (int)inlen)
          && EVP_DecryptFinal_ex(ctx, out + olen, &fin);
        *outlen = (size_t)olen + (size_t)fin;
    }
    EVP_CIPHER_CTX_free(ctx);
    return ok ? 0 : -1;
}
#endif

void tok_derive(const char *pass, const unsigned char *salt, size_t saltlen, unsigned char dk[64]) {
    pbkdf2_sha256(pass, strlen(pass), salt, saltlen, dk, DK_LEN);
}

static uint32_t rd32(const unsigned char *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void wr32(unsigned char *p, uint32_t v) {
    p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8); p[2] = (unsigned char)(v >> 16); p[3] = (unsigned char)(v >> 24);
}

// Parse header; returns pointer past ctlen field. Fills salt/iv/ct/mac pointers.
static int parse_header(const unsigned char *buf, size_t n,
                        const unsigned char **salt, uint32_t *saltlen,
                        const unsigned char **iv, uint32_t *ivlen,
                        const unsigned char **ct, uint32_t *ctlen,
                        const unsigned char **mac) {
    if (n < 8 + 4 + 4 + 4 + MAC_LEN || memcmp(buf, "CTK1", 4)) return -1;
    if (buf[4] != 1 || buf[5] != 1) return -1;   // version / kdf id
    const unsigned char *p = buf + 8;
    *saltlen = rd32(p); p += 4;
    if (*saltlen > 4096 || p + *saltlen + 4 > buf + n) return -1;
    *salt = p; p += *saltlen;
    *ivlen = rd32(p); p += 4;
    if (*ivlen != 16 || p + *ivlen + 4 > buf + n) return -1;
    *iv = p; p += *ivlen;
    *ctlen = rd32(p); p += 4;
    if (p + *ctlen + MAC_LEN != buf + n) return -1;
    *ct = p; p += *ctlen;
    *mac = p;
    return 0;
}

static int ct_memeq(const unsigned char *a, const unsigned char *b, size_t n) {
    unsigned char d = 0;
    for (size_t i = 0; i < n; i++) d |= (unsigned char)(a[i] ^ b[i]);
    return d == 0;
}

static JVal *decrypt_payload(const unsigned char *buf, size_t n,
                             const unsigned char dk[64], char *err, size_t errlen) {
    const unsigned char *salt, *iv, *ct, *mac;
    uint32_t saltlen, ivlen, ctlen;
    if (parse_header(buf, n, &salt, &saltlen, &iv, &ivlen, &ct, &ctlen, &mac)) {
        snprintf(err, errlen, "corrupt .tok file"); return NULL;
    }
    (void)salt; (void)saltlen;
    unsigned char calc[MAC_LEN];
    hmac_sha256(dk + KEY_LEN, KEY_LEN, buf, n - MAC_LEN, calc);
    if (!ct_memeq(calc, mac, MAC_LEN)) { snprintf(err, errlen, "bad password or corrupted file"); return NULL; }
    unsigned char *pt = malloc(ctlen + 16);
    if (!pt) { snprintf(err, errlen, "out of memory"); return NULL; }
    size_t ptlen = 0;
    if (aes_cbc(dk, iv, ct, ctlen, pt, &ptlen, 0)) { snprintf(err, errlen, "decrypt failed"); free(pt); return NULL; }
    pt[ptlen] = 0;
    JVal *v = jparse((char *)pt, ptlen);
    free(pt);
    if (!v) { snprintf(err, errlen, "payload parse failed: %s", jerr()); return NULL; }
    return v;
}

JVal *tok_read_dk(const char *path, const unsigned char dk[64], char *err, size_t errlen) {
    size_t n = 0;
    unsigned char *buf = slurp(path, &n);
    if (!buf) { snprintf(err, errlen, "cannot read %s", path); return NULL; }
    if (n < 8 || memcmp(buf, "CTK1", 4)) { snprintf(err, errlen, "not a .tok file"); free(buf); return NULL; }
    // derive nothing here; dk must correspond to this file's salt (caller's job)
    JVal *v = decrypt_payload(buf, n, dk, err, errlen);
    free(buf);
    return v;
}

JVal *tok_read(const char *path, const char *pass, char *err, size_t errlen) {
    size_t n = 0;
    unsigned char *buf = slurp(path, &n);
    if (!buf) { snprintf(err, errlen, "cannot read %s", path); return NULL; }
    const unsigned char *salt, *iv, *ct, *mac;
    uint32_t saltlen, ivlen, ctlen;
    if (parse_header(buf, n, &salt, &saltlen, &iv, &ivlen, &ct, &ctlen, &mac)) {
        snprintf(err, errlen, "corrupt .tok file"); free(buf); return NULL;
    }
    unsigned char dk[DK_LEN];
    tok_derive(pass, salt, saltlen, dk);
    JVal *v = decrypt_payload(buf, n, dk, err, errlen);
    free(buf);
    return v;
}

int tok_write_dk(const char *path, const unsigned char salt[16], const unsigned char dk[64],
                 const JVal *payload, char *err, size_t errlen) {
    char *json = jdump(payload);
    if (!json) { snprintf(err, errlen, "serialize failed"); return -1; }
    size_t ptlen = strlen(json);
    unsigned char iv[16];
#ifdef CTOK_VEX
    ctok_vex_random(iv, sizeof iv);
#else
    arc4random_buf(iv, sizeof iv);
#endif
    size_t ctcap = ((ptlen / 16) + 2) * 16;
    unsigned char *ct = malloc(ctcap);
    size_t ctlen = 0;
    if (aes_cbc(dk, iv, (const unsigned char *)json, ptlen, ct, &ctlen, 1)) { snprintf(err, errlen, "aes encrypt failed"); free(json); free(ct); return -1; }

    size_t total = 8 + 4 + 16 + 4 + 16 + 4 + ctlen + MAC_LEN;
    unsigned char *buf = calloc(1, total);
    unsigned char *p = buf;
    memcpy(p, "CTK1", 4); p += 4;
    *p++ = 1; *p++ = 1; *p++ = 0; *p++ = 0;
    wr32(p, 16); p += 4; memcpy(p, salt, 16); p += 16;
    wr32(p, 16); p += 4; memcpy(p, iv, 16); p += 16;
    wr32(p, (uint32_t)ctlen); p += 4;
    memcpy(p, ct, ctlen); p += ctlen;
    hmac_sha256(dk + KEY_LEN, KEY_LEN, buf, (size_t)(p - buf), p);

#ifdef CTOK_VEX
    int ok = ctok_vex_write_file(path, buf, total) == 0;
    free(json); free(ct); free(buf);
    if (!ok) { snprintf(err, errlen, "write failed"); return -1; }
    return 0;
#else
    char *dir = strdup(path);
    char *slash = strrchr(dir, '/');
    if (slash) { *slash = 0; ensure_dir(dir); mkdir(dir, 0755); }  // ensure_dir skips last component
    free(dir);

    // write temp + rename so a crash can't leave a torn file behind
    size_t plen = strlen(path);
    char *tmp = malloc(plen + 32);
    if (!tmp) { snprintf(err, errlen, "out of memory"); free(json); free(ct); free(buf); return -1; }
    sprintf(tmp, "%s.tmp.%ld", path, (long)getpid());
    FILE *f = fopen(tmp, "wb");
    if (!f) { snprintf(err, errlen, "cannot open %s", tmp); free(tmp); free(json); free(ct); free(buf); return -1; }
    size_t wr = fwrite(buf, 1, total, f);
    int ok = wr == total;
    if (fclose(f) != 0) ok = 0;
    if (ok) ok = chmod(tmp, 0600) == 0;
    if (ok) ok = rename(tmp, path) == 0;
    if (!ok) unlink(tmp);
    free(tmp);
    free(json); free(ct); free(buf);
    if (!ok) { snprintf(err, errlen, "write failed"); return -1; }
    return 0;
#endif
}

unsigned char *slurp(const char *path, size_t *len) {
#ifdef CTOK_VEX
    // chunked read: no fseek/ftell dependency, works on FAT32 SD files
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    size_t cap = 1024, n = 0;
    unsigned char *b = malloc(cap + 1);
    if (!b) { fclose(f); return NULL; }
    for (;;) {
        if (n == cap) {
            size_t ncap = cap * 2;
            unsigned char *nb = realloc(b, ncap + 1);
            if (!nb) { free(b); fclose(f); return NULL; }
            b = nb; cap = ncap;
        }
        size_t r = fread(b + n, 1, cap - n, f);
        if (r == 0) break;
        n += r;
    }
    fclose(f);
    b[n] = 0; *len = n;
    return b;
#else
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    if (n < 0) { fclose(f); return NULL; }
    unsigned char *b = malloc((size_t)n + 1);
    if (!b) { fclose(f); return NULL; }
    size_t r = fread(b, 1, (size_t)n, f);
    fclose(f);
    if (r != (size_t)n) { free(b); return NULL; }
    b[n] = 0; *len = (size_t)n;
    return b;
#endif
}

int ensure_dir(const char *path) {
#ifdef CTOK_VEX
    (void)path;   // flat SD-card files, no directories to create
    return 0;
#else
    char tmp[1200];
    if (strlen(path) >= sizeof tmp) return -1;
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    return 0;
#endif
}
