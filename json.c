#include "json.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <ctype.h>
#include <limits.h>
#include <locale.h>
#ifdef __APPLE__
#include <xlocale.h>
#endif

#define MAX_DEPTH 200

static const char *parse_err;
const char *jerr(void) { return parse_err ? parse_err : "parse error"; }

JVal *jnew(JType t) {
    JVal *v = calloc(1, sizeof(JVal));
    if (v) v->t = t;
    return v;
}

void jfree(JVal *v) {
    if (!v) return;
    if (v->t == J_STR || v->t == J_NUM) free(v->str);
    if (v->t == J_ARR) { for (size_t i = 0; i < v->len; i++) jfree(v->items[i]); free(v->items); }
    if (v->t == J_OBJ) {
        for (size_t i = 0; i < v->klen; i++) { free(v->keys[i]); jfree(v->vals[i]); }
        free(v->keys); free(v->vals);
    }
    free(v);
}

static void *xrealloc(void *p, size_t n) { void *r = realloc(p, n); if (!r) { fprintf(stderr, "oom\n"); exit(1); } return r; }

static size_t obj_find(const JVal *o, const char *key);

// ---------- parser ----------
typedef struct { const char *s, *p, *end; int depth; } P;

static void ws(P *p) { while (p->p < p->end && (*p->p == ' ' || *p->p == '\t' || *p->p == '\n' || *p->p == '\r')) p->p++; }
static int peek(P *p) { return p->p < p->end ? (unsigned char)*p->p : -1; }
static int eat(P *p, char c) { ws(p); if (peek(p) == c) { p->p++; return 1; } return 0; }

static int hexv(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static char *parse_string(P *p) {  // p->p at '"'; returns malloc'd unescaped
    p->p++;
    size_t cap = 32, n = 0;
    char *out = malloc(cap);
    while (p->p < p->end) {
        unsigned char c = (unsigned char)*p->p++;
        if (c == '"') { out[n] = 0; return out; }
        if (c < 0x20) { parse_err = "control char in string"; free(out); return NULL; }
        if (c == '\\') {
            if (p->p >= p->end) break;
            char e = *p->p++;
            switch (e) {
            case '"': case '\\': case '/': c = (unsigned char)e; break;
            case 'b': c = '\b'; break;
            case 'f': c = '\f'; break;
            case 'n': c = '\n'; break;
            case 'r': c = '\r'; break;
            case 't': c = '\t'; break;
            case 'u': {
                if (p->end - p->p < 4) { parse_err = "bad \\u"; free(out); return NULL; }
                int cp = 0;
                for (int i = 0; i < 4; i++) { int h = hexv((unsigned char)*p->p++); if (h < 0) { parse_err = "bad \\u"; free(out); return NULL; } cp = cp * 16 + h; }
                // pair high surrogate with a following \uDC00-\uDFFF
                if (cp >= 0xD800 && cp <= 0xDBFF && p->end - p->p >= 6 &&
                    p->p[0] == '\\' && p->p[1] == 'u') {
                    int lo = 0, ok = 1;
                    for (int i = 0; i < 4; i++) { int h = hexv((unsigned char)p->p[2 + i]); if (h < 0) { ok = 0; break; } lo = lo * 16 + h; }
                    if (ok && lo >= 0xDC00 && lo <= 0xDFFF) {
                        p->p += 6;
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    }
                }
                // encode UTF-8 (unpaired surrogates -> U+FFFD)
                if (cp >= 0xD800 && cp <= 0xDFFF) cp = 0xFFFD;
                if (cp < 0x80) { if (n + 1 >= cap) { cap *= 2; out = xrealloc(out, cap); } out[n++] = (char)cp; }
                else if (cp < 0x800) {
                    if (n + 2 >= cap) { cap *= 2; out = xrealloc(out, cap); }
                    out[n++] = (char)(0xC0 | (cp >> 6)); out[n++] = (char)(0x80 | (cp & 63));
                } else if (cp < 0x10000) {
                    if (n + 3 >= cap) { cap *= 2; out = xrealloc(out, cap); }
                    out[n++] = (char)(0xE0 | (cp >> 12)); out[n++] = (char)(0x80 | ((cp >> 6) & 63)); out[n++] = (char)(0x80 | (cp & 63));
                } else {
                    if (n + 4 >= cap) { cap *= 2; out = xrealloc(out, cap); }
                    out[n++] = (char)(0xF0 | (cp >> 18)); out[n++] = (char)(0x80 | ((cp >> 12) & 63));
                    out[n++] = (char)(0x80 | ((cp >> 6) & 63)); out[n++] = (char)(0x80 | (cp & 63));
                }
                continue;
            }
            default: parse_err = "bad escape"; free(out); return NULL;
            }
        }
        if (n + 1 >= cap) { cap *= 2; out = xrealloc(out, cap); }
        out[n++] = (char)c;
    }
    parse_err = "unterminated string"; free(out); return NULL;
}

static JVal *parse_val(P *p);

static JVal *parse_arr(P *p) {
    JVal *a = jnew(J_ARR);
    p->p++; ws(p);
    if (eat(p, ']')) return a;
    for (;;) {
        JVal *v = parse_val(p);
        if (!v) { jfree(a); return NULL; }
        if (a->len == a->cap) { a->cap = a->cap ? a->cap * 2 : 8; a->items = xrealloc(a->items, a->cap * sizeof(JVal*)); }
        a->items[a->len++] = v;
        if (eat(p, ']')) return a;
        if (!eat(p, ',')) { parse_err = "expected , or ]"; jfree(a); return NULL; }
    }
}

static JVal *parse_obj(P *p) {
    JVal *o = jnew(J_OBJ);
    p->p++; ws(p);
    if (eat(p, '}')) return o;
    for (;;) {
        ws(p);
        if (peek(p) != '"') { parse_err = "expected key"; jfree(o); return NULL; }
        char *k = parse_string(p);
        if (!k) { jfree(o); return NULL; }
        if (!eat(p, ':')) { parse_err = "expected :"; free(k); jfree(o); return NULL; }
        JVal *v = parse_val(p);
        if (!v) { free(k); jfree(o); return NULL; }
        // duplicate key: last wins, consistent with jobj_set
        size_t di = obj_find(o, k);
        if (di != (size_t)-1) {
            free(o->keys[di]); jfree(o->vals[di]);
            o->keys[di] = k; o->vals[di] = v;
        } else {
            if (o->klen == o->kcap) {
                o->kcap = o->kcap ? o->kcap * 2 : 8;
                o->keys = xrealloc(o->keys, o->kcap * sizeof(char*));
                o->vals = xrealloc(o->vals, o->kcap * sizeof(JVal*));
            }
            o->keys[o->klen] = k; o->vals[o->klen] = v; o->klen++;
        }
        if (eat(p, '}')) return o;
        if (!eat(p, ',')) { parse_err = "expected , or }"; jfree(o); return NULL; }
    }
}

static JVal *parse_val(P *p) {
    ws(p);
    int c = peek(p);
    if (c < 0) { parse_err = "eof"; return NULL; }
    if (c == '"') { char *s = parse_string(p); if (!s) return NULL; JVal *v = jnew(J_STR); if (!v) { free(s); return NULL; } v->str = s; return v; }
    if (c == '{' || c == '[') {
        if (p->depth >= MAX_DEPTH) { parse_err = "nesting too deep"; return NULL; }
        p->depth++;
        JVal *v = c == '{' ? parse_obj(p) : parse_arr(p);
        p->depth--;
        return v;
    }
    if (c == 't' && p->end - p->p >= 4 && !memcmp(p->p, "true", 4)) { p->p += 4; JVal *v = jnew(J_BOOL); v->boolean = 1; return v; }
    if (c == 'f' && p->end - p->p >= 5 && !memcmp(p->p, "false", 5)) { p->p += 5; JVal *v = jnew(J_BOOL); return v; }
    if (c == 'n' && p->end - p->p >= 4 && !memcmp(p->p, "null", 4)) { p->p += 4; return jnew(J_NULL); }
    // number
    const char *start = p->p;
    if (c == '-') p->p++;
    if (peek(p) == '0') p->p++;
    else if (peek(p) >= '1' && peek(p) <= '9') { while (peek(p) >= '0' && peek(p) <= '9') p->p++; }
    else { parse_err = "bad number"; return NULL; }
    if (peek(p) == '.') { p->p++; if (!isdigit(peek(p))) { parse_err = "bad number"; return NULL; } while (isdigit(peek(p))) p->p++; }
    if (peek(p) == 'e' || peek(p) == 'E') {
        p->p++; if (peek(p) == '+' || peek(p) == '-') p->p++;
        if (!isdigit(peek(p))) { parse_err = "bad number"; return NULL; }
        while (isdigit(peek(p))) p->p++;
    }
    JVal *v = jnew(J_NUM);
    if (!v) return NULL;
    size_t n = (size_t)(p->p - start);
    v->str = malloc(n + 1); memcpy(v->str, start, n); v->str[n] = 0;
    // strtod_l with C locale so "1.5" parses correctly under any user locale
#if defined(_WIN32) || defined(CTOK_VEX)
    v->num = strtod(v->str, NULL);
#else
    static locale_t c_loc;
    if (!c_loc) c_loc = newlocale(LC_ALL_MASK, "C", (locale_t)0);
    v->num = c_loc ? strtod_l(v->str, NULL, c_loc) : strtod(v->str, NULL);
#endif
    return v;
}

JVal *jparse(const char *s, size_t n) {
    P p = { s, s, s + n, 0 };
    parse_err = NULL;
    JVal *v = parse_val(&p);
    if (!v) return NULL;
    ws(&p);
    if (p.p != p.end) { parse_err = "trailing data"; jfree(v); return NULL; }
    return v;
}

// ---------- accessors ----------
const JVal *jget(const JVal *obj, const char *key) {
    if (!obj || obj->t != J_OBJ) return NULL;
    for (size_t i = 0; i < obj->klen; i++) if (!strcmp(obj->keys[i], key)) return obj->vals[i];
    return NULL;
}
JVal *jget_mut(JVal *obj, const char *key) {
    return (JVal *)jget(obj, key);
}
const char *jstr(const JVal *v) {
    if (!v) return NULL;
    if (v->t == J_STR) return v->str;
    if (v->t == J_NUM) return v->str;
    return NULL;
}
long jnum(const JVal *v, long dflt) {
    if (!v || v->t != J_NUM) return dflt;
    double d = v->num;
    if (!isfinite(d)) return dflt;
    if (d >= (double)LONG_MAX) return LONG_MAX;
    if (d <= (double)LONG_MIN) return LONG_MIN;
    return (long)d;
}
double jdouble(const JVal *v, double dflt) { return v && v->t == J_NUM ? v->num : dflt; }
int jbool(const JVal *v, int dflt) { return v ? (v->t == J_BOOL ? v->boolean : (v->t == J_NUM ? v->num != 0 : dflt)) : dflt; }
const JVal *jarr_at(const JVal *arr, size_t i) { return (arr && arr->t == J_ARR && i < arr->len) ? arr->items[i] : NULL; }
size_t jarr_len(const JVal *arr) { return (arr && arr->t == J_ARR) ? arr->len : 0; }

// ---------- constructors ----------
JVal *jstr_new(const char *s) { JVal *v = jnew(J_STR); v->str = strdup(s ? s : ""); return v; }
JVal *jstrn_new(const char *s, size_t n) { if (!s) n = 0; JVal *v = jnew(J_STR); v->str = malloc(n + 1); if (n) memcpy(v->str, s, n); v->str[n] = 0; return v; }
JVal *jnum_new(double d) { if (!isfinite(d)) d = 0; JVal *v = jnew(J_NUM); char b[64]; snprintf(b, sizeof b, "%.17g", d); v->str = strdup(b); v->num = d; return v; }
JVal *jbool_new(int b) { JVal *v = jnew(J_BOOL); v->boolean = !!b; return v; }
JVal *jnull_new(void) { return jnew(J_NULL); }
JVal *jarr_new(void) { return jnew(J_ARR); }
JVal *jobj_new(void) { return jnew(J_OBJ); }

void jarr_push(JVal *arr, JVal *v) {
    if (arr->len == arr->cap) { arr->cap = arr->cap ? arr->cap * 2 : 8; arr->items = xrealloc(arr->items, arr->cap * sizeof(JVal*)); }
    arr->items[arr->len++] = v;
}
static size_t obj_find(const JVal *o, const char *key) {
    for (size_t i = 0; i < o->klen; i++) if (!strcmp(o->keys[i], key)) return i;
    return (size_t)-1;
}
void jobj_set_owned(JVal *obj, char *key, JVal *v) {
    size_t i = obj_find(obj, key);
    if (i != (size_t)-1) { free(obj->keys[i]); jfree(obj->vals[i]); obj->keys[i] = key; obj->vals[i] = v; return; }
    if (obj->klen == obj->kcap) {
        obj->kcap = obj->kcap ? obj->kcap * 2 : 8;
        obj->keys = xrealloc(obj->keys, obj->kcap * sizeof(char*));
        obj->vals = xrealloc(obj->vals, obj->kcap * sizeof(JVal*));
    }
    obj->keys[obj->klen] = key; obj->vals[obj->klen] = v; obj->klen++;
}
void jobj_set(JVal *obj, const char *key, JVal *v) { jobj_set_owned(obj, strdup(key), v); }

// ---------- serialize ----------
char *jescape(const char *s, size_t n) {
    size_t cap = n * 2 + 8, o = 0;
    char *out = malloc(cap);
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        const char *rep = NULL; char tmp[8];
        switch (c) {
        case '"': rep = "\\\""; break;
        case '\\': rep = "\\\\"; break;
        case '\b': rep = "\\b"; break;
        case '\f': rep = "\\f"; break;
        case '\n': rep = "\\n"; break;
        case '\r': rep = "\\r"; break;
        case '\t': rep = "\\t"; break;
        default:
            if (c < 0x20) { snprintf(tmp, sizeof tmp, "\\u%04x", c); rep = tmp; }
        }
        if (rep) { size_t l = strlen(rep); if (o + l + 1 > cap) { cap = (o + l + 1) * 2; out = xrealloc(out, cap); } memcpy(out + o, rep, l); o += l; }
        else { if (o + 2 > cap) { cap *= 2; out = xrealloc(out, cap); } out[o++] = (char)c; }
    }
    out[o] = 0;
    return out;
}

typedef struct { char *buf; size_t len, cap; int pretty, depth, lvl; } SB;
static void sb_put(SB *b, const char *s, size_t n) {
    if (b->len + n + 1 > b->cap) { while (b->len + n + 1 > b->cap) b->cap = b->cap ? b->cap * 2 : 256; b->buf = xrealloc(b->buf, b->cap); }
    memcpy(b->buf + b->len, s, n); b->len += n; b->buf[b->len] = 0;
}
static void sb_str(SB *b, const char *s) { sb_put(b, s, strlen(s)); }
static void sb_ch(SB *b, char c) { sb_put(b, &c, 1); }
static void sb_indent(SB *b) { if (b->pretty) for (int i = 0; i < b->depth; i++) sb_str(b, "  "); }

static void dump_val(SB *b, const JVal *v) {
    if (++b->lvl > MAX_DEPTH) { b->lvl--; sb_str(b, "null"); return; }
    switch (v->t) {
    case J_NULL: sb_str(b, "null"); break;
    case J_BOOL: sb_str(b, v->boolean ? "true" : "false"); break;
    case J_NUM: sb_str(b, v->str ? v->str : "0"); break;
    case J_STR: {
        sb_ch(b, '"');
        char *e = jescape(v->str ? v->str : "", strlen(v->str ? v->str : ""));
        sb_str(b, e); free(e); sb_ch(b, '"'); break;
    }
    case J_ARR:
        sb_ch(b, '[');
        if (v->len) {
            b->depth++;
            for (size_t i = 0; i < v->len; i++) {
                if (i) sb_ch(b, ',');
                if (b->pretty) { sb_ch(b, '\n'); sb_indent(b); }
                dump_val(b, v->items[i]);
            }
            b->depth--;
            if (b->pretty) { sb_ch(b, '\n'); sb_indent(b); }
        }
        sb_ch(b, ']'); break;
    case J_OBJ:
        sb_ch(b, '{');
        if (v->klen) {
            b->depth++;
            for (size_t i = 0; i < v->klen; i++) {
                if (i) sb_ch(b, ',');
                if (b->pretty) { sb_ch(b, '\n'); sb_indent(b); }
                sb_ch(b, '"'); char *e = jescape(v->keys[i], strlen(v->keys[i])); sb_str(b, e); free(e); sb_str(b, "\":");
                if (b->pretty) sb_ch(b, ' ');
                dump_val(b, v->vals[i]);
            }
            b->depth--;
            if (b->pretty) { sb_ch(b, '\n'); sb_indent(b); }
        }
        sb_ch(b, '}'); break;
    }
    b->lvl--;
}

static char *dump_common(const JVal *v, int pretty) {
    if (!v) return strdup("null");
    SB b = {0};
    b.pretty = pretty;
    dump_val(&b, v);
    if (!b.buf) return strdup("");
    return b.buf;
}
char *jdump(const JVal *v) { return dump_common(v, 0); }
char *jdump_pretty(const JVal *v) { return dump_common(v, 1); }
