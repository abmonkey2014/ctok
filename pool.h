// Account pool: canonical JSON state, encrypted at rest in ~/.claude-pool/pool.tok (CTK1).
#ifndef POOL_H
#define POOL_H
#include "json.h"

#define POOL_DIR_NAME ".claude-pool"
#define POOL_TOK "pool.tok"
#ifdef CTOK_VEX
#define POOL_SALT "pool.salt"      // flat SD-card names (FAT32 root)
#define POOL_KEY "pool.key"
#else
#define POOL_SALT ".salt"
#define POOL_KEY ".key"          // cached derived key (b64), 0600
#endif
#define POOL_PROFILE "profile"   // CLAUDE_CONFIG_DIR for the wrapped claude
#define POOL_PORT 8317

const char *pool_home(void);            // ensures dir exists, returns path
char *pool_file(const char *name);      // malloc'd path
int pool_ensure_salt(unsigned char salt[16]);

// passphrase prompt (echo off). Returns malloc'd or NULL on EOF.
char *prompt_pass(const char *prompt);

// Derive 64-byte key from passphrase+salt.
void pool_derive(const char *pass, const unsigned char *salt, unsigned char dk[64]);
void pool_derive_bound(const char *pass, const unsigned char *salt, unsigned char dk[64]);

// Import an addon-exported .tok (pass = its password) into the pool.
// Returns 0 ok; err filled on failure. Uses pass as the pool password too.
int pool_import(const char *tokpath, const char *pass, char *err, size_t errlen);

// Load pool using cached key; if absent returns NULL (caller may prompt+unlock).
JVal *pool_load_cached(char *err, size_t errlen);
// Load pool with explicit derived key.
JVal *pool_load_dk(const unsigned char dk[64], char *err, size_t errlen);
// Save pool with derived key.
int pool_save_dk(const unsigned char dk[64], JVal *pool, char *err, size_t errlen);
// Unlock: verify pass against pool.tok, cache derived key. Returns 0 ok.
int pool_unlock(const char *pass, char *err, size_t errlen);
int pool_create(const char *pass, char *err, size_t errlen);  // fresh empty pool, no .tok needed
void pool_lock(void);                   // remove cached key
int pool_is_unlocked(void);

// helpers over pool JSON
JVal *pool_accounts(JVal *pool);
JVal *acct_by_id(JVal *pool, const char *id);
const char *acctj_type(const JVal *acct);     // "claude" (default), "gemini", "agy", "devin", "chatgpt", "oauth", "openai"

// Add/update a generic OpenAI-compatible provider account.
int pool_upsert_openai(JVal *pool, const char *providerId, const char *apiKey,
                       const char *accountId, const char *baseUrlOverride,
                       const char *name, char *err, size_t errlen);
const char *acctj_session_key(JVal *acct);   // "sessionKey" field
long acctj_cd(JVal *acct);                   // cooldown-until ms, 0 = ready
int acctj_ready(JVal *acct);
void acctj_set_cd(JVal *acct, long ms);
void pool_touch(JVal *pool);
int pool_save_current(JVal *pool);          // save using cached dk; -1 if locked

// Upsert non-claude provider accounts into an already-loaded pool object.
int pool_upsert_gemini(JVal *pool, const char *apiKey, const char *name, char *err, size_t errlen);
int pool_upsert_acp(JVal *pool, const char *type, const char *name, char *err, size_t errlen);
int pool_upsert_oauth(JVal *pool, const char *token, const char *name, char *err, size_t errlen);
// cred is either a bare accessToken or a "name=value; name=value" cookie header.
int pool_upsert_chatgpt(JVal *pool, const char *cred, const char *email, const char *name,
                        char *err, size_t errlen);
// cred is a "name=value; name=value" cookie header for gemini.google.com.
int pool_upsert_gemini_web(JVal *pool, const char *cred, const char *email,
                           const char *name, char *err, size_t errlen);
// cred is a "name=value; name=value" cookie header for google.com (AI Mode).
int pool_upsert_aimode(JVal *pool, const char *cred, const char *email,
                       const char *name, const char *bridge,
                       char *err, size_t errlen);

// sessionKey extraction from addon sessions object is done in pool_import.

#endif
