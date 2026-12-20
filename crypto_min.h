// crypto_min — self-contained crypto for ctok's CTK1 container.
// Used when CommonCrypto (macOS) and OpenSSL (Linux) are unavailable,
// e.g. the Android NDK build and embedded ports. No external deps.
#ifndef CTOK_CRYPTO_MIN_H
#define CTOK_CRYPTO_MIN_H

#if !defined(CTOK_VEX) && (defined(__arm__) || defined(__thumb__)) && \
    !defined(__linux__) && !defined(__APPLE__) && !defined(_WIN32)
#define CTOK_VEX 1
#define CTOK_VEX_DEVICE 1
#define CTOK_MIN_CRYPTO 1
#endif

#include <stddef.h>
#include <stdint.h>

void min_sha256(const void *data, size_t len, uint8_t out[32]);
void min_hmac_sha256(const void *key, size_t keylen,
                     const void *data, size_t datalen, uint8_t out[32]);
void min_pbkdf2_sha256(const void *pass, size_t passlen,
                       const void *salt, size_t saltlen, int iters,
                       uint8_t *out, size_t outlen);
// AES-256-CBC with PKCS7 padding. out must hold inlen+16 bytes for enc.
// Returns 0 on success (bad padding on decrypt returns -1).
int min_aes256_cbc(const uint8_t key[32], const uint8_t iv[16],
                   const uint8_t *in, size_t inlen,
                   uint8_t *out, size_t *outlen, int enc);

#endif
