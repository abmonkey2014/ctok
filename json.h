// Minimal JSON DOM: parse, serialize, accessors.
#ifndef JSON_H
#define JSON_H
#include <stddef.h>

// Bare-metal Arm (VEX IQ 2nd gen / VEXcode, arm-none-eabi) auto-config:
// no POSIX, no curl/OpenSSL. Host VEX build passes these on the command line.
#if !defined(CTOK_VEX) && (defined(__arm__) || defined(__thumb__)) && \
    !defined(__linux__) && !defined(__APPLE__) && !defined(_WIN32)
#define CTOK_VEX 1
#define CTOK_VEX_DEVICE 1
#define CTOK_MIN_CRYPTO 1
#endif

typedef enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ } JType;

typedef struct JVal JVal;
struct JVal {
    JType t;
    int boolean;
    double num;
    char *str;              // J_STR contents (unescaped), J_NUM raw lexeme
    JVal **items; size_t len, cap;              // J_ARR
    char **keys; JVal **vals; size_t klen, kcap; // J_OBJ
};

JVal *jnew(JType t);
void jfree(JVal *v);
JVal *jparse(const char *s, size_t n);          // NULL on error; consumes one value + ws
const char *jerr(void);

// accessors (NULL-safe)
const JVal *jget(const JVal *obj, const char *key);
JVal *jget_mut(JVal *obj, const char *key);      // mutable tree only
const char *jstr(const JVal *v);                // J_STR -> str, J_NUM -> raw, else NULL
long jnum(const JVal *v, long dflt);
double jdouble(const JVal *v, double dflt);
int jbool(const JVal *v, int dflt);
const JVal *jarr_at(const JVal *arr, size_t i);
size_t jarr_len(const JVal *arr);

// constructors for building
JVal *jstr_new(const char *s);
JVal *jstrn_new(const char *s, size_t n);
JVal *jnum_new(double d);
JVal *jbool_new(int b);
JVal *jnull_new(void);
JVal *jarr_new(void);
JVal *jobj_new(void);
void jarr_push(JVal *arr, JVal *v);
void jobj_set(JVal *obj, const char *key, JVal *v);   // takes ownership
void jobj_set_owned(JVal *obj, char *key, JVal *v);

// serialize (returns malloc'd)
char *jdump(const JVal *v);
char *jdump_pretty(const JVal *v);

// string escape helper
char *jescape(const char *s, size_t n);

#endif
