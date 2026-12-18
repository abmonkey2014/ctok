// toolkit plugin loader — see toolkit.h / toolkit_abi.h
#include "toolkit.h"
#include "toolkit_abi.h"

#include <dlfcn.h>
#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <limits.h>
#include <unistd.h>
#include <sys/stat.h>

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

typedef struct {
    char name[96];
    char *desc;
    JVal *schema;          // parsed input_schema object (owned)
    CtToolDef def;         // copy of the plugin's def (strings borrowed -> we strdup'd)
    void *dlh;             // dlopen handle, kept open for process lifetime
} TkEnt;

static TkEnt *g_tools;
static int g_n, g_cap;
static int g_loaded;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;

static int name_taken(const char *name) {
    for (int i = 0; i < g_n; i++)
        if (!strcmp(g_tools[i].name, name)) return 1;
    return 0;
}

static void register_lib(void *dlh, const CtToolkitDesc *td) {
    if (!td || !td->name || !td->tools || !td->ntools) return;
    int added = 0;
    for (size_t i = 0; i < td->ntools; i++) {
        const CtToolDef *d = &td->tools[i];
        if (!d->name || !*d->name || !d->call) continue;
        if (strlen(d->name) >= sizeof g_tools[0].name) {
            fprintf(stderr, "[ctok] toolkit %s: tool name too long, skipped\n", td->name);
            continue;
        }
        if (!g_tools) { g_cap = 16; g_tools = calloc(g_cap, sizeof *g_tools); }
        if (name_taken(d->name)) {
            fprintf(stderr, "[ctok] toolkit %s: duplicate tool \"%s\", skipped\n",
                    td->name, d->name);
            continue;
        }
        if (g_n == g_cap) {
            g_cap *= 2;
            g_tools = realloc(g_tools, (size_t)g_cap * sizeof *g_tools);
        }
        TkEnt *e = &g_tools[g_n++];
        memset(e, 0, sizeof *e);
        snprintf(e->name, sizeof e->name, "%s", d->name);
        e->desc = strdup(d->description ? d->description : "");
        e->dlh = dlh;
        e->def = *d;
        // params_json is the full input_schema object; absent -> empty object
        if (d->params_json && *d->params_json) {
            e->schema = jparse(d->params_json, strlen(d->params_json));
        }
        if (!e->schema || e->schema->t != J_OBJ) {
            jfree(e->schema);
            e->schema = jparse("{\"type\":\"object\"}", 17);
        }
        added++;
    }
    fprintf(stderr, "[ctok] toolkit \"%s\" loaded: %d tool%s\n",
            td->name, added, added == 1 ? "" : "s");
    if (td->init) td->init();
}

static int is_plugin(const char *name) {
    size_t n = strlen(name);
    return (n > 6 && !strcmp(name + n - 6, ".dylib")) ||
           (n > 3 && !strcmp(name + n - 3, ".so"));
}

static char g_seen[32][PATH_MAX];
static int g_nseen;

static int already_seen(const char *path) {
    char rp[PATH_MAX];
    if (!realpath(path, rp)) snprintf(rp, sizeof rp, "%s", path);
    for (int i = 0; i < g_nseen; i++)
        if (!strcmp(g_seen[i], rp)) return 1;
    if (g_nseen < 32) snprintf(g_seen[g_nseen++], PATH_MAX, "%s", rp);
    return 0;
}

static void scan_dir(const char *dir) {
    DIR *dp = opendir(dir);
    if (!dp) return;
    struct dirent *de;
    while ((de = readdir(dp))) {
        if (de->d_name[0] == '.') continue;
        if (!is_plugin(de->d_name)) continue;
        char path[PATH_MAX];
        snprintf(path, sizeof path, "%s/%s", dir, de->d_name);
        if (already_seen(path)) continue;
        void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        if (!h) {
            fprintf(stderr, "[ctok] toolkit dlopen %s failed: %s\n",
                    path, dlerror());
            continue;
        }
        const CtToolkitDesc *(*sym)(void) =
            (const CtToolkitDesc *(*)(void))dlsym(h, "ctok_toolkit");
        if (!sym) {
            fprintf(stderr, "[ctok] toolkit %s: no ctok_toolkit symbol\n", path);
            continue;   // handle intentionally leaked
        }
        const CtToolkitDesc *td = sym();
        if (!td) {
            fprintf(stderr, "[ctok] toolkit %s: ctok_toolkit() returned NULL\n", path);
            continue;
        }
        register_lib(h, td);
    }
    closedir(dp);
}

static void exe_dir(char *out, size_t cap) {
    out[0] = 0;
#ifdef __APPLE__
    uint32_t sz = (uint32_t)cap;
    if (_NSGetExecutablePath(out, &sz) != 0) return;
#elif defined(__linux__)
    ssize_t n = readlink("/proc/self/exe", out, cap - 1);
    if (n <= 0) return;
    out[n] = 0;
#else
    return;
#endif
    char *sl = strrchr(out, '/');
    if (sl) *sl = 0;
}

static void load_all(void) {
    char dirs[8][PATH_MAX];
    int nd = 0;
    const char *env = getenv("CTOK_TOOLKIT_DIR");
    if (env && *env) { snprintf(dirs[nd], PATH_MAX, "%s", env); nd++; }
    snprintf(dirs[nd], PATH_MAX, "toolkit"); nd++;
    char ex[PATH_MAX];
    exe_dir(ex, sizeof ex);
    if (ex[0]) {
        snprintf(dirs[nd], PATH_MAX, "%s/toolkit", ex); nd++;
        snprintf(dirs[nd], PATH_MAX, "%s/../toolkit", ex); nd++;
    }
    const char *home = getenv("HOME");
    if (home) {
        snprintf(dirs[nd], PATH_MAX, "%s/.claude-pool/toolkit", home); nd++;
    }
    for (int i = 0; i < nd; i++) scan_dir(dirs[i]);
}

void toolkit_ensure(void) {
    pthread_mutex_lock(&g_mu);
    if (!g_loaded) { g_loaded = 1; load_all(); }
    pthread_mutex_unlock(&g_mu);
}

int toolkit_count(void) {
    toolkit_ensure();
    return g_n;
}

const char *toolkit_name(int i) {
    toolkit_ensure();
    return (i >= 0 && i < g_n) ? g_tools[i].name : "";
}

const char *toolkit_desc(int i) {
    toolkit_ensure();
    return (i >= 0 && i < g_n) ? g_tools[i].desc : "";
}

const JVal *toolkit_schema(int i) {
    toolkit_ensure();
    return (i >= 0 && i < g_n) ? g_tools[i].schema : NULL;
}

int toolkit_is_tool(const char *name) {
    if (!name || !*name) return 0;
    toolkit_ensure();
    for (int i = 0; i < g_n; i++)
        if (!strcmp(g_tools[i].name, name)) return 1;
    for (int i = 0; i < g_n; i++)
        if (!strcasecmp(g_tools[i].name, name)) return 1;
    return 0;
}

int toolkit_call(const char *name, const char *argsJson,
                 char *out, size_t outcap) {
    toolkit_ensure();
    if (outcap) out[0] = 0;
    if (!name || !outcap) return -1;
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < g_n; i++) {
            int match = pass == 0 ? !strcmp(g_tools[i].name, name)
                                  : !strcasecmp(g_tools[i].name, name);
            if (!match) continue;
            char *aj = argsJson && *argsJson ? (char *)argsJson : (char *)"{}";
            int rc = g_tools[i].def.call(aj, out, outcap);
            if (outcap && !out[0]) snprintf(out, outcap, "(tool returned no output)");
            return rc;
        }
    }
    if (outcap) snprintf(out, outcap, "unknown toolkit tool \"%s\"", name);
    return -1;
}
