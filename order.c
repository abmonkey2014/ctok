// Provider-order resolution — parses the embedded order.json (generated as
// order_json.c by the Makefile) once and matches client model strings
// against the route table. See order.h for the schema.
#include "order.h"
#include "json.h"
#include <string.h>

extern const char ctok_order_json[];

const char *order_json_src(void) { return ctok_order_json; }

static JVal *order_root(void) {
    static JVal *root;   // lazy, never freed — daemon lifetime
    if (!root) root = jparse(ctok_order_json, strlen(ctok_order_json));
    return root;
}

static void cp(char *dst, size_t cap, const char *src) {
    if (!src) { dst[0] = 0; return; }
    strncpy(dst, src, cap - 1);
    dst[cap - 1] = 0;
}

int order_resolve(const char *clientModel, OrderEntry *out, int max) {
    JVal *root = order_root();
    if (!root || !clientModel || max <= 0) return 0;
    const JVal *routes = jget(root, "routes");
    size_t n = jarr_len(routes);
    for (size_t i = 0; i < n; i++) {
        const JVal *r = jarr_at(routes, i);
        const char *m = jstr(jget(r, "match"));
        if (!m) continue;
        int hit = 0;
        if (!strcmp(m, "default")) {
            hit = 1;
        } else if (!strncmp(m, "prefix:", 7)) {
            const char *p = m + 7;
            hit = !strncmp(clientModel, p, strlen(p));
        } else if (!strncmp(m, "exact:", 6)) {
            hit = !strcmp(clientModel, m + 6);
        }
        if (!hit) continue;
        const JVal *provs = jget(r, "providers");
        int cnt = 0;
        size_t pn = jarr_len(provs);
        for (size_t j = 0; j < pn && cnt < max; j++) {
            const JVal *p = jarr_at(provs, j);
            const char *id = jstr(jget(p, "id"));
            if (!id) continue;
            cp(out[cnt].provider, sizeof(out[cnt].provider), id);
            cp(out[cnt].model, sizeof(out[cnt].model), jstr(jget(p, "model")));
            cnt++;
        }
        return cnt;
    }
    return 0;
}
