// CTK1 encrypted container: PBKDF2-HMAC-SHA256 -> AES-256-CBC + HMAC-SHA256 (encrypt-then-MAC).
//
// Layout (integers little-endian):
//   "CTK1" | u8 version=1 | u8 kdf=1 | u16 flags=0
//   u32 salt_len | salt | u32 iv_len | iv | u32 ct_len | ciphertext
//   HMAC-SHA256(macKey, all preceding bytes)  [32 bytes]
// KDF output 64 bytes: encKey=[0:32], macKey=[32:64].
#ifndef TOK_H
#define TOK_H
#include "json.h"

void tok_derive(const char *pass, const unsigned char *salt, size_t saltlen, unsigned char dk[64]);

// Decrypt using an already-derived key (dk must match the file's salt).
JVal *tok_read_dk(const char *path, const unsigned char dk[64], char *err, size_t errlen);
// Decrypt deriving the key from passphrase + the salt embedded in the file.
JVal *tok_read(const char *path, const char *pass, char *err, size_t errlen);
// Encrypt with an already-derived key; salt is embedded in the output.
int tok_write_dk(const char *path, const unsigned char salt[16], const unsigned char dk[64],
                 const JVal *payload, char *err, size_t errlen);

unsigned char *slurp(const char *path, size_t *len);
int ensure_dir(const char *path);   // mkdir -p for a file's parent dir

#endif
