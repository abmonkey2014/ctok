// ctok — Claude account pool CLI + local Anthropic-compatible proxy.
//
//   ctok import <file.tok>   import addon-exported encrypted token bundle
//   ctok list                show pooled accounts
//   ctok unlock / lock       manage the cached pool key
//   ctok serve [--port N] [--daemon] [--fast]   run the local proxy
//   ctok setup               create profile + claude wrapper, offer PATH replace
//   ctok uninstall           restore original claude, remove wrapper
//   ctok status              pool + proxy status
int cmd_mcp(int argc, char **argv);
#include "guard.h"
#include "json.h"
#include "tok.h"
#include "pool.h"
#include "claude.h"
#include "gemini.h"
#include "chatgpt.h"
#include "aimode.h"
#include "acp.h"
#include "openai.h"
#include "proxy.h"
#include "order.h"
#include "prov.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <stdint.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <dlfcn.h>
#endif
#include <time.h>

static int pool_fresh(void);
static int is_tty(void);

// path of the running executable (self for restart/deploy copies)
static int self_path(char *buf, size_t n) {
#ifdef __APPLE__
    uint32_t sz = (uint32_t)n;
    return _NSGetExecutablePath(buf, &sz) == 0;
#else
    ssize_t r = readlink("/proc/self/exe", buf, n - 1);
    if (r < 0) return 0;
    buf[r] = 0;
    return 1;
#endif
}

// passphrase from env (for GUI/agents) or interactive prompt
static char *pass_env_or_prompt(const char *env, const char *prompt) {
    const char *e = getenv(env);
    if (e && *e) return strdup(e);
    return prompt_pass(prompt);
}

static int ensure_unlocked(void) {
    if (pool_is_unlocked()) return 0;
    char *pp = pool_file(POOL_TOK);
    int exists = access(pp, R_OK) == 0;
    free(pp);
    if (!exists) {
        fprintf(stderr, "No pool yet. Run: ctok onboard (guided) or ctok import <file.tok>\n");
        return -1;
    }
    char *pass = pass_env_or_prompt("CTOK_POOL_PASS", "Pool passphrase: ");
    if (!pass) { fprintf(stderr, "cancelled\n"); return -1; }
    char err[256];
    int rc = pool_unlock(pass, err, sizeof err);
    memset(pass, 0, strlen(pass)); free(pass);
    if (rc) { fprintf(stderr, "%s\n", err); return -1; }
    return 0;
}

static JVal *load_pool_or_err(void) {
    if (ensure_unlocked()) return NULL;
    char err[256];
    JVal *p = pool_load_cached(err, sizeof err);
    if (!p) fprintf(stderr, "%s\n", err);
    return p;
}

static void print_accounts(JVal *pool, int verbose) {
    JVal *accs = pool_accounts(pool);
    if (!accs->len) { printf("No accounts in pool.\n"); return; }
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    long now = ts.tv_sec * 1000L + ts.tv_nsec / 1000000;
    for (size_t i = 0; i < accs->len; i++) {
        JVal *a = accs->items[i];
        const char *tp = acctj_type(a);
        const char *email = jstr(jget(a, "email"));
        const char *name = jstr(jget(a, "name"));
        const char *status = jstr(jget(a, "status"));
        long cd = acctj_cd(a);
        printf("%2zu. [%-6s] %-28s %-10s %s", i + 1, tp,
               email && *email ? email : "(unknown)",
               status ? status : "?", name && *name ? name : "");
        if (!ctok_prov_available(tp)) printf("  [no translater found can't be used]");
        if (cd > now) {
            long mins = (cd - now) / 60000;
            printf("  [cooldown %ldm]", mins);
        } else if (cd) {
            printf("  [ready]");
        }
        if (verbose) {
            const char *plan = jstr(jget(a, "plan"));
            const JVal *models = jget(a, "models");
            printf("  plan=%s models=%zu", plan && *plan ? plan : "?", models && models->t == J_ARR ? models->len : 0);
        }
        printf("\n");
    }
}

// restart the proxy. Prefer kicking the LaunchAgent: a detached
// `serve --daemon` is unmanaged, so when self-protection kills it after a
// binary swap nothing restarts it and the proxy stays dead. launchd's
// KeepAlive (SuccessfulExit=false) revives the service on non-zero exits.
static void restart_proxy(void) {
    char cmd[300];
    snprintf(cmd, sizeof cmd, "launchctl kickstart -k gui/%d/com.ctok.serve 2>/dev/null", (int)getuid());
    if (system(cmd) == 0) {
        // give launchd a moment to bind before callers proceed
        for (int i = 0; i < 30; i++) {
            struct sockaddr_in sa; memset(&sa, 0, sizeof sa);
            sa.sin_family = AF_INET; sa.sin_port = htons(POOL_PORT);
            sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            int s = socket(AF_INET, SOCK_STREAM, 0);
            if (s >= 0) {
                struct timeval tv = {0, 200000};
                setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
                if (connect(s, (struct sockaddr *)&sa, sizeof sa) == 0) { close(s); return; }
                close(s);
            }
            usleep(100000);
        }
        return;
    }
    system("pkill -f 'ctok serve' 2>/dev/null");
    char self[1200];
    if (self_path(self, sizeof self)) {
        // prefer the deployed binary so refresh/import restart the canonical build
        const char *home = getenv("HOME");
        char dep[1400];
        snprintf(dep, sizeof dep, "%s/.claude-pool/bin/ctok", home ? home : "");
        if (access(dep, X_OK) == 0) snprintf(self, sizeof self, "%s", dep);
        char cmd2[1700];
        snprintf(cmd2, sizeof cmd2, "'%s' serve --daemon >/dev/null 2>&1 &", self);
        system(cmd2);
    }
}

static int cmd_import(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: ctok import <file.tok>\n"); return 2; }
    char *pass = pass_env_or_prompt("CTOK_IMPORT_PASS", "Token file password: ");
    if (!pass) { fprintf(stderr, "cancelled\n"); return 1; }
    char err[512];
    int rc = pool_import(argv[1], pass, err, sizeof err);
    memset(pass, 0, strlen(pass)); free(pass);
    if (rc) { fprintf(stderr, "import failed: %s\n", err); return 1; }
    restart_proxy();
    printf("Pool ready at %s/%s (proxy restarted)\n", pool_home(), POOL_TOK);
    return 0;
}

// reset transient state on all non-expired accounts and re-warm on next use
static int cmd_refresh(int argc, char **argv) {
    (void)argc; (void)argv;
    JVal *p = load_pool_or_err();
    if (!p) return 1;
    JVal *accs = pool_accounts(p);
    int n = 0;
    for (size_t i = 0; i < accs->len; i++) {
        JVal *a = accs->items[i];
        const char *st = jstr(jget(a, "status"));
        if (st && !strcmp(st, "expired")) continue;
        jobj_set(a, "status", jstr_new("active"));
        jobj_set(a, "cd", jnum_new(0));
        jobj_set(a, "modelsAt", jnum_new(0));
        n++;
    }
    int rc = pool_save_current(p);
    jfree(p);
    if (rc) { fprintf(stderr, "failed to save pool state\n"); return 1; }
    restart_proxy();
    printf("Refreshed %d account(s); proxy restarted.\n", n);
    return 0;
}

static int cmd_list(int argc, char **argv) {
    (void)argc; (void)argv;
    JVal *p = load_pool_or_err();
    if (!p) return 1;
    print_accounts(p, 1);
    jfree(p);
    return 0;
}

// ctok models <idx|id> — force a model refresh for one account and print ids
static int cmd_models(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: ctok models <idx|id>\n"); return 2; }
    JVal *p = load_pool_or_err();
    if (!p) return 1;
    JVal *accs = pool_accounts(p);
    JVal *a = NULL;
    if (argv[1][0] >= '0' && argv[1][0] <= '9') {
        long idx = atol(argv[1]) - 1;
        if (idx >= 0 && (size_t)idx < accs->len) a = accs->items[idx];
    } else {
        a = acct_by_id(p, argv[1]);
    }
    if (!a) { fprintf(stderr, "account not found\n"); jfree(p); return 1; }
    const char *id = jstr(jget(a, "id"));
    const char *tp = acctj_type(a);
    char err[512] = {0};
    int inv = 0, rc = -1;
    if (!strcmp(tp, "gemini")) rc = gemini_refresh_models(a, &inv, err, sizeof err);
    else if (!strcmp(tp, "chatgpt")) rc = chatgpt_refresh_models(a, err, sizeof err);
    else if (!strcmp(tp, "aimode")) rc = aimode_refresh_models(a, err, sizeof err);
    else if (!strcmp(tp, "agy") || !strcmp(tp, "devin")) rc = acp_refresh_models(a, err, sizeof err);
    else if (!strcmp(tp, "openai")) rc = openai_refresh_models(a, err, sizeof err);
    else { fprintf(stderr, "no model refresh for type %s\n", tp); jfree(p); return 1; }
    if (rc) { fprintf(stderr, "%s refresh failed: %s\n", id ? id : "?", err); jfree(p); return 1; }
    const JVal *ms = jget(a, "models");
    printf("%s (%s): %zu models\n", id ? id : "?", tp, ms && ms->t == J_ARR ? ms->len : 0);
    size_t show = ms && ms->t == J_ARR && ms->len < 30 ? ms->len : 30;
    for (size_t i = 0; i < show; i++) {
        const char *mid = jstr(jget(ms->items[i], "id"));
        const char *mn = jstr(jget(ms->items[i], "name"));
        printf("  %s  %s\n", mid ? mid : "?", mn ? mn : "");
    }
    pool_save_current(p);
    jfree(p);
    return 0;
}

// ctok routes [model ...] — show provider order resolved from order.json
static int cmd_routes(int argc, char **argv) {
    if (argc < 2) {
        const char *models[] = { "auto", "claude-sonnet-4-5", "claude-opus-4-1",
            "gemini:gemini-2.5-pro", "gemini-web:x", "gpt-5", "swe-2-high",
            "agy:x", "chatgpt:x", "oauth:x", "devin:x", "opus", "unknown-thing" };
        for (size_t i = 0; i < sizeof models / sizeof *models; i++) {
            OrderEntry ents[16];
            int n = order_resolve(models[i], ents, 16);
            printf("%-24s -> ", models[i]);
            if (!n) { printf("(no route)\n"); continue; }
            for (int j = 0; j < n; j++) {
                if (j) printf(" > ");
                printf("%s", ents[j].provider);
                if (ents[j].model[0]) printf("(%s)", ents[j].model);
            }
            printf("\n");
        }
        return 0;
    }
    for (int i = 1; i < argc; i++) {
        OrderEntry ents[16];
        int n = order_resolve(argv[i], ents, 16);
        printf("%s -> ", argv[i]);
        if (!n) {
            char pid[64] = {0};
            const char *colon = strchr(argv[i], ':');
            if (colon) snprintf(pid, sizeof pid, "%.*s", (int)(colon - argv[i]), argv[i]);
            else snprintf(pid, sizeof pid, "%s", argv[i]);
            if (openai_provider(pid)) { printf("%s\n", pid); continue; }
            printf("(no route)\n"); continue;
        }
        for (int j = 0; j < n; j++) {
            if (j) printf(" > ");
            printf("%s", ents[j].provider);
            if (ents[j].model[0]) printf("(%s)", ents[j].model);
        }
        printf("\n");
    }
    return 0;
}

static int cmd_add_gemini(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: ctok add-gemini <api-key> [<api-key> ...] [--name <label>]\n"); return 2; }
    const char *name = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--name") && i + 1 < argc) { name = argv[++i]; }
    }
    JVal *p = load_pool_or_err();
    if (!p) return 1;
    int added = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--name")) { i++; continue; }
        char err[256] = {0};
        if (pool_upsert_gemini(p, argv[i], name, err, sizeof err)) {
            fprintf(stderr, "add-gemini failed: %s\n", err);
            continue;
        }
        added++;
    }
    if (!added) { jfree(p); return 1; }
    int rc = pool_save_current(p);
    jfree(p);
    if (rc) { fprintf(stderr, "failed to save pool\n"); return 1; }
    restart_proxy();
    printf("Added/updated %d Gemini key(s); proxy restarted.\n", added);
    return 0;
}

static int cmd_add_openai(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: ctok add-openai <provider-id> [key] [--account-id ID] [--base-url URL] [--name NAME]\n");
        return 2;
    }
    const char *pid = argv[1];
    const OpenProvider *p = openai_provider(pid);
    if (!p) {
        fprintf(stderr, "unknown provider '%s'; run `ctok providers`\n", pid);
        return 2;
    }
    const char *key = (argc > 2 && argv[2][0] != '-') ? argv[2] : NULL;
    if (!key && p->authEnv) key = getenv(p->authEnv);
    const char *aid = NULL, *bu = NULL, *name = NULL;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--account-id") && i + 1 < argc) aid = argv[++i];
        else if (!strcmp(argv[i], "--base-url") && i + 1 < argc) bu = argv[++i];
        else if (!strcmp(argv[i], "--name") && i + 1 < argc) name = argv[++i];
    }
    JVal *pool = load_pool_or_err();
    if (!pool) return 1;
    char err[256] = {0};
    if (pool_upsert_openai(pool, pid, key ? key : "", aid, bu, name, err, sizeof err)) {
        fprintf(stderr, "add-openai failed: %s\n", err);
        jfree(pool);
        return 1;
    }
    if (pool_save_current(pool)) { fprintf(stderr, "failed to save pool\n"); jfree(pool); return 1; }
    jfree(pool);
    restart_proxy();
    printf("Added %s (models discovered); proxy restarted.\n", pid);
    return 0;
}

static int cmd_providers(int argc, char **argv) {
    (void)argc; (void)argv;
    printf("%-22s %-3s %-24s %-8s %s\n", "id", "prio", "auth-env", "tools", "base-url");
    for (int i = 0; i < openai_provider_count(); i++) {
        const OpenProvider *p = openai_provider_at(i);
        printf("%-22s %-3d %-24s %-8s %s\n", p->id, p->priority,
               p->authEnv ? p->authEnv : "(none)", p->tools ? "yes" : "no", p->baseUrl);
    }
    return 0;
}

static int cmd_add_acp(const char *type, int argc, char **argv) {
    const char *name = (argc >= 2 && strcmp(argv[1], "--name") == 0 && argc >= 3) ? argv[2] : type;
    JVal *p = load_pool_or_err();
    if (!p) return 1;
    char err[256] = {0};
    if (pool_upsert_acp(p, type, name, err, sizeof err)) {
        fprintf(stderr, "add-%s failed: %s\n", type, err);
        jfree(p);
        return 1;
    }
    int rc = pool_save_current(p);
    jfree(p);
    if (rc) { fprintf(stderr, "failed to save pool\n"); return 1; }
    restart_proxy();
    printf("Added/updated %s CLI backend; proxy restarted.\n", type);
    return 0;
}

static int cmd_add_oauth(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: ctok add-oauth <token> [<token> ...] [--name <label>]\n"); return 2; }
    const char *name = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--name") && i + 1 < argc) { name = argv[++i]; }
    }
    JVal *p = load_pool_or_err();
    if (!p) return 1;
    int added = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--name")) { i++; continue; }
        char err[256] = {0};
        if (pool_upsert_oauth(p, argv[i], name, err, sizeof err)) {
            fprintf(stderr, "add-oauth warning: %s\n", err);
        }
        added++;
    }
    int rc = pool_save_current(p);
    jfree(p);
    if (rc) { fprintf(stderr, "failed to save pool\n"); return 1; }
    restart_proxy();
    printf("Added/updated %d OAuth token(s); proxy restarted.\n", added);
    return 0;
}

static int cmd_add_chatgpt(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr,
            "usage: ctok add-chatgpt <cookie-header|accessToken> [--name <label>] [--email <addr>]\n"
            "  cookie-header: 'a=b; c=d' from chatgpt.com (document.cookie or addon export)\n"
            "  accessToken:   bare JWT from /api/auth/session\n");
        return 2;
    }
    const char *name = NULL, *email = NULL;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--name") && i + 1 < argc) name = argv[++i];
        else if (!strcmp(argv[i], "--email") && i + 1 < argc) email = argv[++i];
    }
    JVal *p = load_pool_or_err();
    if (!p) return 1;
    char err[256] = {0};
    if (pool_upsert_chatgpt(p, argv[1], email, name, err, sizeof err)) {
        fprintf(stderr, "add-chatgpt failed: %s\n", err);
        jfree(p);
        return 1;
    }
    int rc = pool_save_current(p);
    jfree(p);
    if (rc) { fprintf(stderr, "failed to save pool\n"); return 1; }
    restart_proxy();
    printf("Added/updated ChatGPT account; proxy restarted.\n");
    return 0;
}

static int cmd_add_gemini_web(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr,
            "usage: ctok add-gemini-web <cookie-header> [--name <label>] [--email <addr>]\n"
            "  cookie-header: 'a=b; c=d' from gemini.google.com (document.cookie + HttpOnly values)\n");
        return 2;
    }
    const char *name = NULL, *email = NULL;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--name") && i + 1 < argc) name = argv[++i];
        else if (!strcmp(argv[i], "--email") && i + 1 < argc) email = argv[++i];
    }
    JVal *p = load_pool_or_err();
    if (!p) return 1;
    char err[256] = {0};
    if (pool_upsert_gemini_web(p, argv[1], email, name, err, sizeof err)) {
        fprintf(stderr, "add-gemini-web failed: %s\n", err);
        jfree(p);
        return 1;
    }
    int rc = pool_save_current(p);
    jfree(p);
    if (rc) { fprintf(stderr, "failed to save pool\n"); return 1; }
    restart_proxy();
    printf("Added/updated Gemini web account; proxy restarted.\n");
    return 0;
}

static int cmd_add_aimode(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr,
            "usage: ctok add-aimode <cookie-header> [--name <label>] [--email <addr>]\n"
            "  cookie-header: 'a=b; c=d' from google.com (document.cookie + HttpOnly values)\n"
            "  routes as model 'aimode' / 'aimode:<anything>'\n");
        return 2;
    }
    const char *name = NULL, *email = NULL, *bridge = NULL;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--name") && i + 1 < argc) name = argv[++i];
        else if (!strcmp(argv[i], "--email") && i + 1 < argc) email = argv[++i];
        else if (!strcmp(argv[i], "--bridge") && i + 1 < argc) bridge = argv[++i];
    }
    JVal *p = load_pool_or_err();
    if (!p) return 1;
    char err[256] = {0};
    if (pool_upsert_aimode(p, argv[1], email, name, bridge, err, sizeof err)) {
        fprintf(stderr, "add-aimode failed: %s\n", err);
        jfree(p);
        return 1;
    }
    int rc = pool_save_current(p);
    jfree(p);
    if (rc) { fprintf(stderr, "failed to save pool\n"); return 1; }
    restart_proxy();
    printf("Added/updated AI Mode account; proxy restarted.\n");
    return 0;
}

static int cmd_remove(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: ctok remove <index|id|email>\n"); return 2; }
    JVal *p = load_pool_or_err();
    if (!p) return 1;
    JVal *accs = pool_accounts(p);
    const char *target = argv[1];
    char *endp = NULL;
    long idx1 = strtol(target, &endp, 10);
    size_t rmIdx = (size_t)-1;
    if (endp && *endp == 0 && idx1 >= 1 && (size_t)idx1 <= accs->len) {
        rmIdx = (size_t)(idx1 - 1);
    } else {
        for (size_t i = 0; i < accs->len; i++) {
            const char *id = jstr(jget(accs->items[i], "id"));
            const char *em = jstr(jget(accs->items[i], "email"));
            if ((id && !strcmp(id, target)) || (em && !strcmp(em, target))) { rmIdx = i; break; }
        }
    }
    if (rmIdx == (size_t)-1) {
        fprintf(stderr, "account not found: %s\n", target);
        jfree(p);
        return 1;
    }
    jfree(accs->items[rmIdx]);
    memmove(accs->items + rmIdx, accs->items + rmIdx + 1, (accs->len - rmIdx - 1) * sizeof(JVal *));
    accs->len--;
    int rc = pool_save_current(p);
    jfree(p);
    if (rc) { fprintf(stderr, "failed to save pool\n"); return 1; }
    restart_proxy();
    printf("Removed account; proxy restarted.\n");
    return 0;
}

static int cmd_unlock(int argc, char **argv) {
    (void)argc; (void)argv;
    char *pass = pass_env_or_prompt("CTOK_POOL_PASS", "Pool passphrase: ");
    if (!pass) { fprintf(stderr, "cancelled\n"); return 1; }
    char err[256];
    // no pool.tok yet + passphrase supplied (e.g. from the GUI) → create one
    char *pp = pool_file(POOL_TOK);
    int have = access(pp, R_OK) == 0;
    free(pp);
    int rc = have ? pool_unlock(pass, err, sizeof err)
                  : pool_create(pass, err, sizeof err);
    memset(pass, 0, strlen(pass)); free(pass);
    if (rc) { fprintf(stderr, "%s\n", err); return 1; }
    printf(have ? "Unlocked.\n" : "Pool created.\n");
    return 0;
}

// `ctok gui` — load the SwiftUI frontend dylib and hand over the process.
// The GUI only ever appears via this explicit subcommand (or the .app,
// whose launcher execs `ctok gui`); normal CLI use never shows it.
static int cmd_gui(int argc, char **argv) {
    (void)argc; (void)argv;
    char self[4096];
    self_path(self, sizeof self);
    char dir[4096];
    snprintf(dir, sizeof dir, "%s", self);
    char *sl = strrchr(dir, '/');
    if (sl) *sl = 0;

    char cand[4200];
    const char *env = getenv("CTOK_GUI_LIB");
    const char *home = getenv("HOME");
    char *owned[4] = {0};
    const char *paths[8];
    int np = 0;
    if (env && *env) paths[np++] = env;
    snprintf(cand, sizeof cand, "%s/libctok_gui.dylib", dir);
    owned[np] = strdup(cand); paths[np++] = owned[np - 1];
    if (home) {
        snprintf(cand, sizeof cand, "%s/.claude-pool/bin/libctok_gui.dylib", home);
        owned[np] = strdup(cand); paths[np++] = owned[np - 1];
    }
    paths[np++] = "./macos/libctok_gui.dylib";
    paths[np++] = "./libctok_gui.dylib";
    paths[np] = NULL;

    void *h = NULL;
    for (int i = 0; paths[i] && !h; i++) {
        if (access(paths[i], R_OK) != 0) continue;
        h = dlopen(paths[i], RTLD_NOW | RTLD_LOCAL);
        if (!h) fprintf(stderr, "ctok gui: dlopen %s failed: %s\n", paths[i], dlerror());
    }
    for (int i = 0; i < 4; i++) free(owned[i]);
    if (!h) {
        fprintf(stderr, "ctok gui: libctok_gui.dylib not found — build it with `make gui`\n");
        return 1;
    }
    int (*gui_main)(void) = (int (*)(void))dlsym(h, "ctok_gui_main");
    if (!gui_main) {
        fprintf(stderr, "ctok gui: libctok_gui.dylib has no ctok_gui_main entry point\n");
        return 1;
    }
    return gui_main();
}

static int cmd_lock(int argc, char **argv) {
    (void)argc; (void)argv;
    pool_lock();
    printf("Locked (cached key removed).\n");
    return 0;
}

// overwrite argv strings so ps/top show a custom title (comm is capped ~15 chars).
// keeps "ctok serve" prefix so pkill -f 'ctok serve' still matches.
static void rename_argv(int argc, char **argv) {
    extern char **environ;
    const char *title = "ctok serve — breaking ToS by getting free claude code";
    if (strlen(title) + 1 > 400) return;
    char *start = argv[0];
    // argv strings are contiguous; env strings follow them on macOS —
    // stop at environ[0] so getenv() (e.g. CTOK_DEBUG) keeps working
    char *end = start;
    for (int i = 0; i < argc; i++) {
        char *e = argv[i] + strlen(argv[i]) + 1;
        if (e > end) end = e;   // argv strings aren't guaranteed address-ordered
    }
    if (environ && environ[0] && environ[0] >= end && environ[0] < end + 128)
        end = environ[0];
    // verify before memset: reject insane spans (launchd can lay them out differently)
    size_t span = end > start ? (size_t)(end - start) : 0;
    if (span < strlen(title) + 1 || span > 8192) return;
    memset(start, 0, span);
    strcpy(start, title);
    for (int i = 1; i < argc; i++) argv[i] = NULL;
}

// probe 127.0.0.1:port/health — 1 if a proxy is already serving
static int port_healthy(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return 0;
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    struct timeval tv = { 1, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    int ok = connect(fd, (struct sockaddr *)&sa, sizeof sa) == 0;
    if (ok) {
        static const char req[] = "GET /health HTTP/1.0\r\n\r\n";
        ok = send(fd, req, sizeof req - 1, 0) > 0 && recv(fd, (char[64]){0}, 64, 0) > 0;
    }
    close(fd);
    return ok;
}

// ---------- API keys ----------
static void keys_path(char *buf, size_t cap) {
    const char *home = getenv("HOME");
    snprintf(buf, cap, "%s/.claude-pool/apikeys.txt", home ? home : ".");
}
static void gen_key(char *out, size_t cap) {
    unsigned char b[12];
    arc4random_buf(b, sizeof b);
    static const char *hx = "0123456789abcdef";
    char *p = out;
    memcpy(p, "ctok-", 5); p += 5;
    for (int i = 0; i < 12 && (size_t)(p - out) + 3 < cap; i++) {
        *p++ = hx[b[i] >> 4]; *p++ = hx[b[i] & 15];
    }
    *p = 0;
}
static int cmd_keygen(int argc, char **argv) {
    (void)argc; (void)argv;
    char path[1200]; keys_path(path, sizeof path);
    char key[32]; gen_key(key, sizeof key);
    FILE *f = fopen(path, "a");
    if (!f) { perror(path); return 1; }
    fprintf(f, "%s\n", key);
    fclose(f);
    chmod(path, 0600);
    printf("%s\n", key);
    return 0;
}
static int cmd_keys(int argc, char **argv) {
    (void)argc; (void)argv;
    char path[1200]; keys_path(path, sizeof path);
    FILE *f = fopen(path, "r");
    if (!f) { printf("no keys yet — run: ctok keygen\n"); return 0; }
    char line[256]; int n = 0;
    while (fgets(line, sizeof line, f)) {
        char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        size_t l = strlen(s);
        while (l && (s[l-1] == '\n' || s[l-1] == '\r' || s[l-1] == ' ' || s[l-1] == '\t')) s[--l] = 0;
        if (!*s || *s == '#') continue;
        n++;
        // mask: keep prefix + last 4
        size_t pl = l > 16 ? 12 : (l > 8 ? l / 2 : l);
        printf("%.*s…%s\n", (int)pl, s, l > 4 ? s + l - 4 : "");
    }
    fclose(f);
    if (!n) printf("no keys yet — run: ctok keygen\n");
    return 0;
}
// first valid key in apikeys.txt, or NULL. out may be NULL to just probe.
static int api_key_first(char *out, size_t cap) {
    char path[1200]; keys_path(path, sizeof path);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char line[256]; int found = 0;
    while (fgets(line, sizeof line, f)) {
        char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        size_t l = strlen(s);
        while (l && (s[l-1] == '\n' || s[l-1] == '\r' || s[l-1] == ' ' || s[l-1] == '\t')) s[--l] = 0;
        if (!*s || *s == '#') continue;
        if (out && cap) snprintf(out, cap, "%s", s);
        found = 1;
        break;
    }
    fclose(f);
    return found;
}
// create a key on first serve so warn-mode users have something to send
static void ensure_first_key(void) {
    char path[1200]; keys_path(path, sizeof path);
    FILE *f = fopen(path, "r");
    int any = 0;
    if (f) {
        char line[256];
        while (fgets(line, sizeof line, f)) {
            char *s = line;
            while (*s == ' ' || *s == '\t') s++;
            size_t l = strlen(s);
            while (l && (s[l-1] == '\n' || s[l-1] == '\r' || s[l-1] == ' ' || s[l-1] == '\t')) s[--l] = 0;
            if (*s && *s != '#') { any = 1; break; }
        }
        fclose(f);
    }
    if (any) return;
    char key[32]; gen_key(key, sizeof key);
    f = fopen(path, "a");
    if (!f) return;
    fprintf(f, "%s\n", key);
    fclose(f);
    chmod(path, 0600);
    fprintf(stderr, "[ctok] generated first API key: %s (ctok keys lists them masked)\n", key);
}

static int cmd_serve(int argc, char **argv) {
    // NOTE: called with the real argv (argv[1] == "serve") so rename_argv
    // can use the full arg block — the shifted argv is too small for the title
    int port = POOL_PORT, daemon = 0;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--port")) {
            if (++i >= argc) { fprintf(stderr, "--port needs a value\n"); return 2; }
            port = atoi(argv[i]);
            if (port < 1 || port > 65535) { fprintf(stderr, "bad port: %s\n", argv[i]); return 2; }
        } else if (!strcmp(argv[i], "--daemon")) daemon = 1;
        else if (!strcmp(argv[i], "--fast")) setenv("CTOK_FAST", "1", 1);
        else { fprintf(stderr, "unknown option: %s\n", argv[i]); return 2; }
    }
    if (port_healthy(port)) {
        printf("ctok proxy already running on :%d\n", port);
        return 0;
    }
    ensure_first_key();
    JVal *p = load_pool_or_err();
    if (!p) return 1;
    proxy_set_pool(p);
    if (daemon) {
        // re-exec self without --daemon: fork() would drop the guard
        // watchdog thread (pthread doesn't survive fork), so the daemon
        // must start as a fresh process for guard_init to run cleanly
        char self[4096], portbuf[16];
        if (!self_path(self, sizeof self) || !self[0]) {
            fprintf(stderr, "cannot locate own executable for --daemon\n");
            jfree(p); return 1;
        }
        snprintf(portbuf, sizeof portbuf, "%d", port);
        pid_t pid = fork();
        if (pid < 0) { perror("fork"); jfree(p); return 1; }
        if (pid > 0) {
            printf("ctok proxy started (pid %d) on :%d\n", (int)pid, port);
            jfree(p); return 0;
        }
        setsid();
        freopen("/dev/null", "r", stdin);
        freopen("/dev/null", "a", stdout);
        freopen("/dev/null", "a", stderr);
        char *args[8]; int n = 0;
        args[n++] = self; args[n++] = "serve"; args[n++] = "--port"; args[n++] = portbuf;
        if (getenv("CTOK_FAST")) args[n++] = "--fast";
        args[n] = NULL;
        execv(self, args);
        _exit(127);
    }
    rename_argv(argc, argv);
#ifdef CTOK_CALM
    printf("don't push this to prod if you do i will fucking strangle you and leave you in a burning building\n");
#endif
    char err[256];
    int rc = proxy_serve(port, err, sizeof err);
    if (rc) fprintf(stderr, "proxy failed: %s\n", err);
    return rc;
}

// ---------- setup / wrapper ----------
static char *which(const char *name) {
    const char *path = getenv("PATH");
    if (!path) path = "/usr/bin:/bin";
    char *copy = strdup(path), *save = NULL;
    if (!copy) return NULL;
    for (char *d = strtok_r(copy, ":", &save); d; d = strtok_r(NULL, ":", &save)) {
        char cand[1200];
        snprintf(cand, sizeof cand, "%s/%s", d, name);
        if (access(cand, X_OK) == 0) { char *r = strdup(cand); free(copy); return r; }
    }
    free(copy);
    return NULL;
}

static int write_file(const char *path, const char *content, int mode) {
    FILE *f = fopen(path, "w");
    if (!f) return -1;
    fputs(content, f);
    int bad = ferror(f);
    if (fclose(f)) bad = 1;   // catches flush-time errors ferror misses
    if (bad) return -1;
    chmod(path, mode);
    return 0;
}

static const char *WRAPPER_TMPL =
"#!/bin/sh\n"
"# ctok claude wrapper — routes Claude Code through the local account pool\n"
"POOL=\"$HOME/.claude-pool\"\n"
"if ! curl -sf -m 2 http://127.0.0.1:%d/health >/dev/null 2>&1; then\n"
"  \"$POOL/bin/ctok\" serve --daemon >/dev/null 2>&1 &\n"
"fi\n"
"export ANTHROPIC_BASE_URL=\"http://127.0.0.1:%d\"\n"
"export ANTHROPIC_AUTH_TOKEN=\"%s\"\n"
"export CLAUDE_CONFIG_DIR=\"$POOL/profile\"\n"
"exec \"%s\" \"$@\"\n";

// Resolve the real claude binary for the wrapper to exec.
// Order: explicit path arg > <wrapper>.real sibling > claude.real on PATH.
static char *resolve_real_claude(const char *wrapperpath) {
    char cand[1400];
    snprintf(cand, sizeof cand, "%s.real", wrapperpath);
    if (access(cand, X_OK) == 0) return strdup(cand);
    char *r = which("claude.real");
    if (r) return r;
    return NULL;
}

static int is_our_wrapper(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    char head[64] = {0};
    size_t n = fread(head, 1, 63, f);
    fclose(f);
    head[n] = 0;
    return strstr(head, "ctok claude wrapper") != NULL;
}

// rewrite an `export NAME="..."` line in an existing wrapper script
static void wrapper_refresh_env(const char *path, const char *envname, const char *val) {
    char tmp[1600], prefix[128];
    snprintf(tmp, sizeof tmp, "%s.toktmp", path);
    snprintf(prefix, sizeof prefix, "export %s=", envname);
    FILE *f = fopen(path, "r"), *o = fopen(tmp, "w");
    if (!f || !o) { if (f) fclose(f); if (o) fclose(o); unlink(tmp); return; }
    char line[1024]; int done = 0;
    while (fgets(line, sizeof line, f)) {
        if (!strncmp(line, prefix, strlen(prefix))) {
            fprintf(o, "export %s=\"%s\"\n", envname, val);
            done = 1;
        } else fputs(line, o);
    }
    fclose(f); fclose(o);
    chmod(tmp, 0755);
    if (done && rename(tmp, path)) unlink(tmp);
}

static int cmd_setup_agy(int argc, char **argv);

static int cmd_setup(int argc, char **argv) {
    (void)argc; (void)argv;
    if (pool_fresh())
        fprintf(stderr, "note: no pool yet — `ctok onboard` sets up API keys + platforms in one go\n");
    ensure_first_key();
    char apikey[64] = "";
    api_key_first(apikey, sizeof apikey);
    const char *home = getenv("HOME");
    if (!home) home = "/tmp";   // same fallback as pool_home()
    char bindir[1200], ctdir[1200];
    snprintf(bindir, sizeof bindir, "%s/.claude-pool/bin", home);
    snprintf(ctdir, sizeof ctdir, "%s/.claude-pool/profile", home);
    ensure_dir(bindir); mkdir(bindir, 0755);
    ensure_dir(ctdir);  mkdir(ctdir, 0755);

    // copy ourselves as ctok binary for the daemon path
    char self[1200], dst[1400];
    if (!self_path(self, sizeof self)) {
        fprintf(stderr, "warning: cannot resolve own path; %s/ctok not installed\n", bindir);
    } else {
        snprintf(dst, sizeof dst, "%s/ctok", bindir);
        // if we're already the deployed binary, fopen(dst,"wb") would
        // truncate the running executable — skip the copy entirely
        char rp1[1200], rp2[1400];
        int same = realpath(self, rp1) && realpath(dst, rp2) && !strcmp(rp1, rp2);
        if (same) {
            chmod(dst, 0755);
        } else {
            // write to a temp then rename so a failed copy can't leave a torn binary
            char tmp[1500];
            snprintf(tmp, sizeof tmp, "%s.tmp", dst);
            FILE *in = fopen(self, "rb"), *out = fopen(tmp, "wb");
            int ok = in && out;
            if (ok) {
                char b[65536]; size_t n;
                while ((n = fread(b, 1, sizeof b, in)))
                    if (fwrite(b, 1, n, out) != n) { ok = 0; break; }
            }
            if (in) fclose(in);
            if (out && fclose(out)) ok = 0;
            if (ok && chmod(tmp, 0755) == 0 && rename(tmp, dst) == 0) {
                // installed
            } else {
                unlink(tmp);
                fprintf(stderr, "warning: could not install %s\n", dst);
            }
        }
    }

    char *real = which("claude");
    if (real && is_our_wrapper(real)) {
        printf("claude is already the ctok wrapper (%s).\n", real);
        if (*apikey) {
            wrapper_refresh_env(real, "ANTHROPIC_AUTH_TOKEN", apikey);
            printf("API key refreshed in wrapper.\n");
        }
        char *re = resolve_real_claude(real);
        if (!re) { fprintf(stderr, "warning: cannot locate real claude binary (.real)\n"); }
        free(real); free(re);
        printf("Profile dir: %s\n", ctdir);
        return 0;
    }
    if (!real) {
        printf("No claude binary found on PATH.\n");
        printf("Install Claude Code first (e.g. npm i -g @anthropic-ai/claude-code),\n");
        printf("then re-run: ctok setup\n");
        printf("Profile dir ready: %s\n", ctdir);
        return 0;
    }

    fprintf(stderr, "Found claude at %s\n", real);
    fprintf(stderr, "Replace it with the ctok wrapper? [y/N] ");
    char ans[8] = {0};
    int yes = fgets(ans, sizeof ans, stdin) && (ans[0] == 'y' || ans[0] == 'Y');
    if (!yes) {
        fprintf(stderr, "Skipped replace; installing wrapper at %s/claude instead.\n", bindir);
    }

    char realpath[1400];
    const char *wrapperpath;
    char poolwrapper[1400];
    snprintf(poolwrapper, sizeof poolwrapper, "%s/claude", bindir);

    if (yes) {
        snprintf(realpath, sizeof realpath, "%s.real", real);
        if (rename(real, realpath) != 0) {
            FILE *in = fopen(real, "rb"); FILE *out = fopen(realpath, "wb");
            if (in && out) {
                char b[65536]; size_t n;
                while ((n = fread(b,1,sizeof b,in))) fwrite(b,1,n,out);
            }
            if (in) fclose(in);
            if (out) { fclose(out); chmod(realpath, 0755); }
            if (access(realpath, X_OK) != 0) {
                fprintf(stderr, "could not move %s aside — install manually\n", real);
                free(real);
                return 1;
            }
        }
        wrapperpath = real;
    } else {
        wrapperpath = poolwrapper;
        // for the pool wrapper, exec the found real claude directly
        snprintf(realpath, sizeof realpath, "%s", real);
    }

    char w[4096];
    snprintf(w, sizeof w, WRAPPER_TMPL, POOL_PORT, POOL_PORT, *apikey ? apikey : "ctok-local", realpath);
    if (write_file(wrapperpath, w, 0755)) {
        fprintf(stderr, "could not write wrapper to %s\n", wrapperpath);
        if (yes) rename(realpath, real);   // put the real binary back
        free(real);
        return 1;
    }
    printf("Wrapper installed: %s -> %s\n", wrapperpath, realpath);
    if (!yes) {
        printf("Add %s to your PATH, e.g.:\n  export PATH=\"$HOME/.claude-pool/bin:$PATH\"\n", bindir);
    }
    printf("Profile dir: %s\n", ctdir);
    printf("Next: ctok import <addon-export.tok>  then run claude normally.\n");
    free(real);
    cmd_setup_agy(0, NULL);
    return 0;
}

static const char *AGY_WRAPPER_TMPL =
"#!/bin/sh\n"
"# ctok agy wrapper — routes the agy CLI through the ctok proxy gateway\n"
"export AGY_LLM_GATEWAY_URL=\"http://127.0.0.1:8317\"\n"
"export AGY_LLM_GATEWAY_API_KEY=\"${AGY_LLM_GATEWAY_API_KEY:-%s}\"\n"
"exec \"%s\" \"$@\"\n";

// insert the gateway URL export into an existing wrapper that predates it
static void agy_wrapper_ensure_url(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    char tmp[1600]; snprintf(tmp, sizeof tmp, "%s.toktmp", path);
    FILE *o = fopen(tmp, "w");
    if (!o) { fclose(f); unlink(tmp); return; }
    char line[1024]; int has = 0, anchor = 0;
    while (fgets(line, sizeof line, f)) {
        if (strstr(line, "AGY_LLM_GATEWAY_URL")) has = 1;
        if (strstr(line, "AGY_LLM_GATEWAY_API_KEY")) anchor = 1;
    }
    fclose(f);
    if (has || !anchor) { fclose(o); unlink(tmp); return; }
    f = fopen(path, "r");
    while (fgets(line, sizeof line, f)) {
        fputs(line, o);
        if (strstr(line, "AGY_LLM_GATEWAY_API_KEY"))
            fputs("export AGY_LLM_GATEWAY_URL=\"http://127.0.0.1:8317\"\n", o);
    }
    fclose(f); fclose(o);
    chmod(tmp, 0755);
    if (rename(tmp, path)) unlink(tmp);
}

// true when the file looks like our agy wrapper (carries the gateway key export)
static int is_agy_wrapper(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char line[1024]; int ours = 0;
    while (fgets(line, sizeof line, f))
        if (strstr(line, "AGY_LLM_GATEWAY_API_KEY")) { ours = 1; break; }
    fclose(f);
    return ours;
}

// give the agy CLI a working ctok API key: refresh our wrapper's
// AGY_LLM_GATEWAY_API_KEY, or install a wrapper next to agyreal.
static int cmd_setup_agy(int argc, char **argv) {
    (void)argc; (void)argv;
    ensure_first_key();
    char apikey[64] = "";
    api_key_first(apikey, sizeof apikey);
    if (!*apikey) { fprintf(stderr, "agy setup: no API key available\n"); return 1; }
    const char *home = getenv("HOME");
    if (!home) home = "/tmp";

    // NOTE: do NOT publish AGY_LLM_GATEWAY_* to the launchd user env —
    // GUI apps (Antigravity.app) inherit it and silently route through
    // the ctok gateway. The agy CLI wrapper sets the env vars itself.

    char *agy = which("agy");
    if (agy && is_agy_wrapper(agy)) {
        wrapper_refresh_env(agy, "AGY_LLM_GATEWAY_API_KEY", apikey);
        agy_wrapper_ensure_url(agy);
        printf("agy wrapper API key refreshed (%s).\n", agy);
        free(agy);
        return 0;
    }

    // find the real agy binary for a new wrapper to exec
    char agyreal[1400] = "";
    char *r = which("agyreal");
    if (r) { snprintf(agyreal, sizeof agyreal, "%s", r); free(r); }
    else {
        snprintf(agyreal, sizeof agyreal, "%s/.local/bin/agyreal", home);
        if (access(agyreal, X_OK)) agyreal[0] = 0;
    }
    if (!agyreal[0]) {
        fprintf(stderr, "agy setup: agyreal not found — install agy first\n");
        free(agy);
        return 1;
    }
    if (agy) {
        // foreign agy on PATH — don't clobber it; drop our wrapper in ~/.local/bin
        char wp[1400];
        snprintf(wp, sizeof wp, "%s/.local/bin/agy", home);
        if (is_agy_wrapper(wp)) {
            wrapper_refresh_env(wp, "AGY_LLM_GATEWAY_API_KEY", apikey);
            agy_wrapper_ensure_url(wp);
            printf("agy wrapper API key refreshed (%s).\n", wp);
        } else {
            char w[2048];
            snprintf(w, sizeof w, AGY_WRAPPER_TMPL, apikey, agyreal);
            char dir[1400]; snprintf(dir, sizeof dir, "%s/.local/bin", home);
            ensure_dir(dir); mkdir(dir, 0755);
            if (write_file(wp, w, 0755)) {
                fprintf(stderr, "agy setup: could not write %s\n", wp);
            } else {
                printf("agy wrapper installed: %s -> %s\n", wp, agyreal);
                printf("note: %s is first on PATH — move it ahead or invoke %s directly\n", agy, wp);
            }
        }
        free(agy);
        return 0;
    }

    // no agy on PATH at all — install wrapper in ~/.local/bin
    char dir[1400], wp[1400];
    snprintf(dir, sizeof dir, "%s/.local/bin", home);
    snprintf(wp, sizeof wp, "%s/agy", dir);
    ensure_dir(dir); mkdir(dir, 0755);
    char w[2048];
    snprintf(w, sizeof w, AGY_WRAPPER_TMPL, apikey, agyreal);
    if (write_file(wp, w, 0755)) {
        fprintf(stderr, "agy setup: could not write %s\n", wp);
        return 1;
    }
    printf("agy wrapper installed: %s -> %s\n", wp, agyreal);
    printf("add %s to your PATH to use it\n", dir);
    return 0;
}

static int cmd_uninstall(int argc, char **argv) {
    (void)argc; (void)argv;
    const char *home = getenv("HOME");
    if (!home) home = "/tmp";
    int removed = 0;
    // scan PATH dirs + pool bin for our wrapper / .real pairs
    char dirs[64][1200]; int nd = 0;
    const char *path = getenv("PATH");
    if (path) {
        char *copy = strdup(path), *save = NULL;
        for (char *d = strtok_r(copy, ":", &save); d && nd < 60; d = strtok_r(NULL, ":", &save))
            snprintf(dirs[nd++], 1200, "%s", d);
        free(copy);
    }
    snprintf(dirs[nd++], 1200, "%s/.claude-pool/bin", home);
    for (int i = 0; i < nd; i++) {
        char wp[1400], rp[1400];
        snprintf(wp, sizeof wp, "%s/claude", dirs[i]);
        snprintf(rp, sizeof rp, "%s/claude.real", dirs[i]);
        if (is_our_wrapper(wp) && access(rp, F_OK) == 0) {
            char tmp[1400];
            snprintf(tmp, sizeof tmp, "%s/ctok-removed-claude", dirs[i]);
            int moved = rename(wp, tmp) == 0;
            if (moved && rename(rp, wp) == 0) {
                unlink(tmp);   // our wrapper copy — no longer needed
                printf("Restored %s\n", wp);
                removed = 1;
            } else {
                if (moved) rename(tmp, wp);   // roll back so claude isn't left missing
                fprintf(stderr, "could not restore %s\n", wp);
            }
        } else if (is_our_wrapper(wp)) {
            unlink(wp);
            printf("Removed wrapper %s\n", wp);
            removed = 1;
        }
    }
    // also drop the pool-side wrapper if present
    char pw[1400];
    snprintf(pw, sizeof pw, "%s/.claude-pool/bin/claude", home);
    if (is_our_wrapper(pw)) { unlink(pw); removed = 1; }
    printf(removed ? "Uninstalled.\n" : "Nothing to remove.\n");
    return 0;
}

// ctok log [N] — pretty-print last N entries (default: only new), then follow live
static int g_logColor;
#define LC(code) do { if (g_logColor) printf("\033[%sm", code); } while (0)
#define LR()   do { if (g_logColor) printf("\033[0m"); } while (0)

// render one requests.log line in a friendlier layout; returns 1 if it was a
// block header (caller may want a blank separator before it)
static int log_line(const char *ln) {
    // header: "[YYYY-MM-DD HH:MM:SS] STATUS  Nms  MODE  REQ -> SERVED"
    if (ln[0] == '[' && strlen(ln) > 23 && ln[20] == ']' && ln[21] == ' ') {
        const char *ts = ln + 1;                 // "YYYY-MM-DD HH:MM:SS"
        const char *p = ln + 22;                 // status
        const char *st = p;
        while (*p && *p != ' ') p++;
        char status[32]; size_t sl = (size_t)(p - st); if (sl >= sizeof status) sl = sizeof status - 1;
        memcpy(status, st, sl); status[sl] = 0;
        // skip spaces, read "Nms"
        while (*p == ' ') p++;
        const char *ms = p; while (*p && *p != ' ') p++;
        char msbuf[24]; size_t ml = (size_t)(p - ms); if (ml >= sizeof msbuf) ml = sizeof msbuf - 1;
        memcpy(msbuf, ms, ml); msbuf[ml] = 0;
        while (*p == ' ') p++;
        char mode[24];
        {
            const char *ms2 = p; while (*p && *p != ' ') p++;
            size_t ml2 = (size_t)(p - ms2); if (ml2 >= sizeof mode) ml2 = sizeof mode - 1;
            memcpy(mode, ms2, ml2); mode[ml2] = 0;
        }
        while (*p == ' ') p++;
        // req -> served
        const char *arrow = strstr(p, " -> ");
        char req[160] = "-", served[160] = "-";
        if (arrow) {
            size_t rl = (size_t)(arrow - p); if (rl >= sizeof req) rl = sizeof req - 1;
            memcpy(req, p, rl); req[rl] = 0;
            snprintf(served, sizeof served, "%s", arrow + 4);
            served[strcspn(served, "\r\n")] = 0;
        }
        // timing: "1268ms" -> "1.3s"
        char tbuf[24];
        long msnum = atol(msbuf);
        if (msnum >= 1000) snprintf(tbuf, sizeof tbuf, "%.1fs", msnum / 1000.0);
        else snprintf(tbuf, sizeof tbuf, "%ldms", msnum);
        LC("1");                                  // bold time
        printf("%.*s ", 8, ts + 11);              // HH:MM:SS
        LR();
        if (!strcmp(status, "ok")) LC("32");
        else if (!strcmp(status, "partial") || !strcmp(status, "rate-limited")) LC("33");
        else LC("31");
        printf("%-11s", status);
        LR();
        LC("2");                                  // dim
        printf("%-6s %-10s", tbuf, mode);
        LR();
        printf("%s", req);
        if (strcmp(served, "-")) { LC("2"); printf(" → %s", served); LR(); }
        putchar('\n');
        return 1;
    }
    if (!strncmp(ln, "    via ", 8)) {
        // "via PROVIDER / ACCT   attempts=N  tokens in=A out=B  stop=S[  err=E]"
        char prov[64] = "-", acct[160] = "-", rest[512] = "";
        const char *p = ln + 8;
        // provider up to " / "
        const char *sep = strstr(p, " / ");
        if (sep) {
            size_t l = (size_t)(sep - p); if (l >= sizeof prov) l = sizeof prov - 1;
            memcpy(prov, p, l); prov[l] = 0;
            const char *a = sep + 3;
            while (*a == ' ') a++;
            // account up to 3+ spaces before "attempts"
            const char *at = strstr(a, "attempts=");
            if (at) {
                size_t al = (size_t)(at - a);
                while (al && a[al-1] == ' ') al--;
                if (al >= sizeof acct) al = sizeof acct - 1;
                memcpy(acct, a, al); acct[al] = 0;
            }
            snprintf(rest, sizeof rest, "%s", at ? at : "");
        }
        LC("2");
        printf("      %-11s %-22s ", prov, acct);
        LR();
        // compact the attempts/tokens/stop tail
        int att = 0; long tin = 0, tout = 0; char stop[64] = "", err[384] = "";
        sscanf(rest, "attempts=%d  tokens in=%ld out=%ld  stop=%63s", &att, &tin, &tout, stop);
        const char *ep = strstr(rest, "err=");
        if (ep) { snprintf(err, sizeof err, "%s", ep + 4); err[strcspn(err, "\r\n")] = 0; }
        LC("2");
        printf("%d try · %ld in / %ld out · %s", att, tin, tout, stop);
        LR();
        if (err[0]) { LC("31"); printf("  err=%s", err); LR(); }
        putchar('\n');
        return 0;
    }
    if (!strncmp(ln, "    note: ", 10) || !strncmp(ln, "    tool-reject: ", 17)) {
        LC("2");
        printf("      %s", ln + 4);
        LR();
        putchar('\n');
        return 0;
    }
    if (!strncmp(ln, "    ask: \"", 10)) {
        const char *q = ln + 10;
        size_t ql = strlen(q);
        if (ql && q[ql-1] == '\n') ql--;
        if (ql && q[ql-1] == '"') ql--;
        LC("36");                                  // cyan
        printf("      › ");
        LR();
        printf("%.*s\n", (int)ql, q);
        return 0;
    }
    // anything else: pass through dimmed
    LC("2"); fputs(ln, stdout); LR();
    return 0;
}

static int cmd_log(int argc, char **argv) {
    int n = argc > 1 ? atoi(argv[1]) : 0;   // 0 = only new entries
    g_logColor = isatty(STDOUT_FILENO);
    char *path = pool_file("requests.log");
    FILE *f = fopen(path, "r");
    free(path);
    if (!f) { fprintf(stderr, "no requests.log yet — the proxy writes it per /v1/messages call\n"); return 1; }

    // offsets of every block header for the optional "last N" replay
    if (n > 0) {
        enum { MAXOFF = 512 };
        long *offs = malloc(MAXOFF * sizeof(long));
        int cnt = 0;
        char line[2048];
        while (fgets(line, sizeof line, f)) {
            if (line[0] != '[') continue;
            if (cnt == MAXOFF) { memmove(offs, offs + 1, (MAXOFF - 1) * sizeof(long)); cnt--; }
            offs[cnt++] = ftell(f) - (long)strlen(line);
        }
        int show = cnt < n ? cnt : n;
        fseek(f, cnt > show ? offs[cnt - show] : 0, SEEK_SET);
        // stream-render existing blocks
        char buf[8192]; size_t rn;
        while ((rn = fread(buf, 1, sizeof buf - 1, f)) > 0) {
            buf[rn] = 0;
            char *p = buf;
            while (*p) {
                char *e = strchr(p, '\n');
                if (!e) break;
                *e = 0;
                log_line(p);
                p = e + 1;
            }
        }
        free(offs);
    } else {
        fseek(f, 0, SEEK_END);
    }
    long pos = ftell(f);
    printf("\033[2m— live (ctrl-c to stop) —\033[0m\n");
    fflush(stdout);

    // follow: poll for appended bytes, render complete lines only
    {
        char line[8192]; size_t ln = 0;
        for (;;) {
            clearerr(f);
            struct stat st;
            if (fstat(fileno(f), &st) == 0 && st.st_size < pos) { // truncated/rotated
                pos = 0; ln = 0; fseek(f, 0, SEEK_SET);
            }
            int c = fgetc(f);
            if (c == EOF) {
                if (ferror(f)) clearerr(f);
                usleep(400 * 1000);
                continue;
            }
            if (c == '\n') {
                line[ln] = 0;
                if (ln) log_line(line);
                ln = 0;
            } else if (ln < sizeof line - 1) {
                line[ln++] = (char)c;
            } else ln = 0;
            pos++;
        }
    }
}

static int cmd_status(int argc, char **argv) {
    (void)argc; (void)argv;
    printf("pool dir: %s\n", pool_home());
    printf("unlocked: %s\n", pool_is_unlocked() ? "yes" : "no");
    // probe proxy
    char hc[200];
    snprintf(hc, sizeof hc, "curl -sf -m 2 -o /dev/null http://127.0.0.1:%d/health 2>/dev/null", POOL_PORT);
    int up = system(hc) == 0;
    printf("proxy :%d -> %s\n", POOL_PORT, up ? "running" : "not running");
    // cheap self-heal check: Claude Code updates can overwrite the wrapper —
    // if claude exists, isn't our wrapper, but a .real sibling does, setup was undone
    char *cl = which("claude");
    if (cl) {
        if (!is_our_wrapper(cl)) {
            char rp[1500];
            snprintf(rp, sizeof rp, "%s.real", cl);
            if (access(rp, F_OK) == 0)
                printf("note: %s is not the ctok wrapper but %s exists — run: ctok setup\n", cl, rp);
        }
        free(cl);
    }
    JVal *pool = load_pool_or_err();
    if (pool) { print_accounts(pool, 0); jfree(pool); }
    return 0;
}

static int write_client_config(const char *relDir, const char *file, const char *body) {
    const char *home = getenv("HOME");
    if (!home) { fprintf(stderr, "HOME not set\n"); return 1; }
    char dir[512], path[512], cmd[600];
    if (relDir && *relDir) {
        snprintf(dir, sizeof dir, "%s/%s", home, relDir);
        snprintf(cmd, sizeof cmd, "mkdir -p '%s'", dir);
        if (system(cmd) != 0) { fprintf(stderr, "failed to create %s\n", dir); return 1; }
        snprintf(path, sizeof path, "%s/%s", dir, file);
    } else {
        snprintf(path, sizeof path, "%s/%s", home, file);
    }
    FILE *f = fopen(path, "w");
    if (!f) { perror(path); return 1; }
    fputs(body, f);
    fclose(f);
    printf("wrote %s\n", path);
    return 0;
}

static int cmd_setup_codex(int argc, char **argv) {
    (void)argc; (void)argv;
    int rc = write_client_config(".codex", "config.toml",
        "model_provider = \"ctok\"\n"
        "model = \"claude-sonnet-4-6\"\n\n"
        "[model_providers.ctok]\n"
        "name = \"ctok\"\n"
        "base_url = \"http://127.0.0.1:8317/v1\"\n"
        "env_key = \"CTOK_API_KEY\"\n");
    if (rc == 0) printf("run: CTOK_API_KEY=ctok codex\n");
    return rc;
}

static int cmd_setup_aider(int argc, char **argv) {
    (void)argc; (void)argv;
    int rc = write_client_config(NULL, ".aider.conf.yml",
        "openai-api-base: http://127.0.0.1:8317/v1\n"
        "openai-api-key: ctok\n"
        "model: openai/claude-sonnet-4-6\n");
    if (rc == 0) printf("run: aider\n");
    return rc;
}

static int cmd_setup_continue(int argc, char **argv) {
    (void)argc; (void)argv;
    int rc = write_client_config(".continue", "config.yaml",
        "name: ctok\n"
        "version: 0.0.1\n"
        "schema: v1\n"
        "models:\n"
        "  - name: Claude Sonnet 4.6 (ctok)\n"
        "    provider: openai\n"
        "    model: claude-sonnet-4-6\n"
        "    apiBase: http://127.0.0.1:8317/v1\n"
        "    apiKey: ctok\n");
    if (rc == 0) printf("restart Continue to pick up ~/.continue/config.yaml\n");
    return rc;
}

static int cmd_setup_goose(int argc, char **argv) {
    (void)argc; (void)argv;
    int rc = write_client_config(".config/goose", "config.yaml",
        "GOOSE_PROVIDER: openai\n"
        "GOOSE_MODEL: claude-sonnet-4-6\n"
        "OPENAI_HOST: http://127.0.0.1:8317\n"
        "OPENAI_API_KEY: ctok\n");
    if (rc == 0) printf("run: goose session\n");
    return rc;
}

static int cmd_setup_zed(int argc, char **argv) {
    (void)argc; (void)argv;
    int rc = write_client_config(".config/zed", "settings.json",
        "{\n"
        "  \"language_models\": {\n"
        "    \"openai\": {\n"
        "      \"api_url\": \"http://127.0.0.1:8317/v1\",\n"
        "      \"available_models\": [\n"
        "        { \"name\": \"claude-sonnet-4-6\", \"display_name\": \"Claude Sonnet 4.6 (ctok)\", \"max_tokens\": 200000 }\n"
        "      ]\n"
        "    }\n"
        "  }\n"
        "}\n");
    if (rc == 0) printf("set OPENAI_API_KEY=ctok when launching Zed\n");
    return rc;
}

static int cmd_setup_cline(int argc, char **argv) {
    (void)argc; (void)argv;
    printf("Add to VS Code settings.json (for Cline / Roo Code):\n"
           "  \"cline.apiProvider\": \"openai\",\n"
           "  \"cline.openAiBaseUrl\": \"http://127.0.0.1:8317/v1\",\n"
           "  \"cline.openAiApiKey\": \"ctok\",\n"
           "  \"cline.openAiModelId\": \"claude-sonnet-4-6\"\n");
    return 0;
}

static int cmd_setup_llm(int argc, char **argv) {
    (void)argc; (void)argv;
    int rc = write_client_config(".config/io.datasette.llm", "extra-openai-models.yaml",
        "- model_id: ctok-sonnet\n"
        "  model_name: claude-sonnet-4-6\n"
        "  api_base: http://127.0.0.1:8317/v1\n"
        "  api_key_name: ctok\n");
    if (rc == 0) printf("run: llm keys set ctok --value ctok && llm -m ctok-sonnet \"hello\"\n");
    return rc;
}

static int cmd_setup_openwebui(int argc, char **argv) {
    (void)argc; (void)argv;
    printf("OPENAI_API_BASE_URL=\"http://host.docker.internal:8317/v1\"\n"
           "OPENAI_API_KEY=\"ctok\"\n");
    return 0;
}

static int cmd_setup_env(int argc, char **argv) {
    (void)argc; (void)argv;
    printf("export ANTHROPIC_BASE_URL=\"http://127.0.0.1:8317\"\n"
           "export ANTHROPIC_API_KEY=\"ctok\"\n"
           "export OPENAI_BASE_URL=\"http://127.0.0.1:8317/v1\"\n"
           "export OPENAI_API_KEY=\"ctok\"\n");
    return 0;
}

// ---------- api-key onboarding ----------

static int pool_fresh(void) {
    char *pp = pool_file(POOL_TOK);
    int fresh = access(pp, F_OK) != 0;
    free(pp);
    return fresh;
}

static int is_tty(void) {
    return isatty(STDIN_FILENO) && isatty(STDOUT_FILENO);
}

static void yn_prompt(const char *q, int *out) {
    printf("%s [y/N] ", q);
    char ans[16] = {0};
    if (!fgets(ans, sizeof ans, stdin)) { *out = 0; return; }
    *out = (ans[0] == 'y' || ans[0] == 'Y');
}

// read a whole line of digits/commas; returns bitmask of 1-based picks
static unsigned read_picks(const char *prompt) {
    printf("%s ", prompt);
    char line[512] = {0};
    if (!fgets(line, sizeof line, stdin)) return 0;
    unsigned mask = 0;
    for (char *s = line; *s; s++) {
        if (*s >= '1' && *s <= '9') mask |= 1u << (*s - '1');
        else if (*s == 'a' || *s == 'A') mask = 0x1ff;
    }
    return mask;
}

static char *read_secret(const char *prompt) {
    char *s = prompt_pass(prompt);
    if (s && (!*s)) { free(s); return NULL; }
    return s;
}

static int upsert_svc_gemini(JVal *pool) {
    printf("Get a free key at https://aistudio.google.com/apikey\n");
    char *k = read_secret("Paste Gemini API key (blank to skip): ");
    if (!k) return 0;
    char err[256] = {0};
    int rc = pool_upsert_gemini(pool, k, NULL, err, sizeof err);
    memset(k, 0, strlen(k)); free(k);
    if (rc) fprintf(stderr, "gemini: %s\n", err);
    else printf("  + gemini key added\n");
    return rc == 0;
}

static int upsert_svc_openai(JVal *pool) {
    printf("OpenAI-compatible providers:\n");
    int n = openai_provider_count();
    for (int i = 0; i < n; i++) {
        const OpenProvider *p = openai_provider_at(i);
        printf("  %2d. %-20s %s\n", i + 1, p->id, p->baseUrl);
    }
    printf("Pick a number (blank to skip): ");
    char line[64] = {0};
    if (!fgets(line, sizeof line, stdin)) return 0;
    int pick = atoi(line) - 1;
    if (pick < 0 || pick >= n) return 0;
    const OpenProvider *p = openai_provider_at(pick);
    char *k = NULL;
    if (p->authEnv) {
        k = read_secret("Paste API key (blank to skip): ");
    } else {
        printf("No key needed for %s — press enter\n", p->id);
        char tmp[8]; fgets(tmp, sizeof tmp, stdin);
    }
    if (p->authEnv && !k) return 0;
    char err[256] = {0};
    int rc = pool_upsert_openai(pool, p->id, k ? k : "", NULL, NULL, NULL, err, sizeof err);
    if (k) { memset(k, 0, strlen(k)); free(k); }
    if (rc) fprintf(stderr, "%s: %s\n", p->id, err);
    else printf("  + %s added\n", p->id);
    return rc == 0;
}

static int upsert_svc_acp(JVal *pool, const char *type) {
    char err[256] = {0};
    if (pool_upsert_acp(pool, type, type, err, sizeof err)) {
        fprintf(stderr, "%s: %s\n", type, err);
        return 0;
    }
    printf("  + %s backend added (uses your local %s install)\n", type, type);
    return 1;
}

static int upsert_svc_legacy(JVal *pool, int which) {
    char err[256] = {0};
    int rc = -1;
    switch (which) {
    case 4: { // claude oauth
        char *t = read_secret("Paste Claude OAuth token (sk-ant-oat01-..., blank to skip): ");
        if (!t) return 0;
        rc = pool_upsert_oauth(pool, t, NULL, err, sizeof err);
        memset(t, 0, strlen(t)); free(t);
        break;
    }
    case 5: { // chatgpt
        char *c = read_secret("Paste ChatGPT cookie header or accessToken (blank to skip): ");
        if (!c) return 0;
        rc = pool_upsert_chatgpt(pool, c, NULL, NULL, err, sizeof err);
        memset(c, 0, strlen(c)); free(c);
        break;
    }
    case 6: { // gemini web
        char *c = read_secret("Paste gemini.google.com cookie header (blank to skip): ");
        if (!c) return 0;
        rc = pool_upsert_gemini_web(pool, c, NULL, NULL, err, sizeof err);
        memset(c, 0, strlen(c)); free(c);
        break;
    }
    case 7: { // aimode
        char *c = read_secret("Paste google.com cookie header (blank to skip): ");
        if (!c) return 0;
        rc = pool_upsert_aimode(pool, c, NULL, NULL, NULL, err, sizeof err);
        memset(c, 0, strlen(c)); free(c);
        break;
    }
    }
    if (rc) fprintf(stderr, "add failed: %s\n", err);
    else printf("  + account added\n");
    return rc == 0;
}

static int cmd_onboard(int argc, char **argv) {
    (void)argc; (void)argv;
    printf("ctok onboarding\n"
           "================\n"
           "Add provider accounts to the pool.\n\n");
    if (!is_tty()) {
        fprintf(stderr, "onboard needs an interactive terminal — use the ctok add-* commands instead\n");
        return 2;
    }

    int fresh = pool_fresh();
    if (fresh) {
        int go;
        yn_prompt("No pool found — this looks like a fresh install. Run setup?", &go);
        if (!go) { printf("Run `ctok onboard` anytime to continue.\n"); return 0; }
        char *p1 = prompt_pass("Pool passphrase: ");
        if (!p1) { fprintf(stderr, "cancelled\n"); return 1; }
        char *p2 = prompt_pass("Confirm passphrase: ");
        if (!p2 || strcmp(p1, p2)) {
            fprintf(stderr, "passphrases did not match\n");
            if (p1) { memset(p1, 0, strlen(p1)); free(p1); }
            if (p2) { memset(p2, 0, strlen(p2)); free(p2); }
            return 1;
        }
        char err[256] = {0};
        if (pool_create(p1, err, sizeof err)) {
            fprintf(stderr, "could not create pool: %s\n", err);
            memset(p1, 0, strlen(p1)); free(p1); memset(p2, 0, strlen(p2)); free(p2);
            return 1;
        }
        memset(p1, 0, strlen(p1)); free(p1);
        memset(p2, 0, strlen(p2)); free(p2);
        printf("Pool created at %s/%s\n\n", pool_home(), POOL_TOK);
    }

    JVal *pool = load_pool_or_err();
    if (!pool) return 1;

    printf("Services — enter numbers (comma separated) or 'a' for all:\n"
           "  1. Gemini API key      free key: https://aistudio.google.com/apikey\n"
           "  2. OpenAI-compatible   Groq / OpenRouter / NVIDIA / local Ollama / ...\n"
           "  3. agy CLI backend     uses your local agy install\n"
           "  4. devin CLI backend   uses your local devin install\n"
           "  --- session providers ---\n"
           "  5. Claude OAuth token  consumer token, last-resort fallback\n"
           "  6. ChatGPT web session cookies from chatgpt.com\n"
           "  7. Gemini web session  cookies from gemini.google.com\n"
           "  8. Google AI Mode      cookies from google.com\n");
    unsigned svcs = read_picks("Services:");
    if (!svcs) printf("No services selected.\n");
    if (svcs & (1u << 0)) upsert_svc_gemini(pool);
    if (svcs & (1u << 1)) upsert_svc_openai(pool);
    if (svcs & (1u << 2)) { upsert_svc_acp(pool, "agy"); cmd_setup_agy(0, NULL); }
    if (svcs & (1u << 3)) upsert_svc_acp(pool, "devin");
    if (svcs & (1u << 4)) upsert_svc_legacy(pool, 4);
    if (svcs & (1u << 5)) upsert_svc_legacy(pool, 5);
    if (svcs & (1u << 6)) upsert_svc_legacy(pool, 6);
    if (svcs & (1u << 7)) upsert_svc_legacy(pool, 7);

    printf("\nCoding platforms — enter numbers or 'a' (blank = Claude Code only):\n"
           "  1. Claude Code   2. Codex CLI   3. Aider   4. Continue   5. Goose\n"
           "  6. Zed           7. Cline/Roo   8. llm      9. Open WebUI\n");
    unsigned plats = read_picks("Platforms:");
    if (!plats) plats = 1u;

    int rc = pool_save_current(pool);
    jfree(pool);
    if (rc) { fprintf(stderr, "failed to save pool\n"); return 1; }
    restart_proxy();

    struct { unsigned bit; int (*fn)(int, char **); const char *name; } setups[] = {
        {1u << 0, cmd_setup, "claude"},
        {1u << 1, cmd_setup_codex, "codex"},
        {1u << 2, cmd_setup_aider, "aider"},
        {1u << 3, cmd_setup_continue, "continue"},
        {1u << 4, cmd_setup_goose, "goose"},
        {1u << 5, cmd_setup_zed, "zed"},
        {1u << 6, cmd_setup_cline, "cline"},
        {1u << 7, cmd_setup_llm, "llm"},
        {1u << 8, cmd_setup_openwebui, "openwebui"},
    };
    for (size_t i = 0; i < sizeof setups / sizeof setups[0]; i++)
        if (plats & setups[i].bit) {
            printf("\n--- %s ---\n", setups[i].name);
            setups[i].fn(0, NULL);
        }
    printf("\nDone. Proxy restarted — run `ctok status` to check.\n");
    return 0;
}

int main(int argc, char **argv) {
    guard_init();
    if (argc < 2) {
        fprintf(stderr,
            "\n"
            "   █▀▀ ▀█▀ █▀█ █ █\n"
            "   █▄▄  █  █▄█ █▀▄\n"
            "\n"
            "  WARNING: Proxies web sessions as an unofficial API and may violate provider ToS.\n"
            "  Accounts can be banned. Use at your own risk.\n"
            "\n"
            "  Multi-provider account pool proxy + CLI for Claude Code.\n"
            "  Routes Claude/OpenAI-compatible clients through pooled accounts.\n"
            "\n"
            "  Commands:\n"
            "    ctok import <file.tok>           import addon .tok export\n"
            "    ctok add-gemini <key>...         add Gemini API key(s)\n"
            "    ctok add-agy                     add agy CLI backend\n"
            "    ctok add-devin                   add devin CLI backend\n"
            "    ctok add-oauth <token>...        add Claude OAuth token(s) (last-resort fallback)\n"
            "    ctok add-chatgpt <cred>          add ChatGPT web session (cookie header or accessToken)\n"
            "    ctok add-gemini-web <cookie>     add gemini.google.com web session\n"
            "    ctok add-aimode <cookie>         add google.com AI Mode web session\n"
            "    ctok add-openai <id> [key] [--account-id ID] [--base-url URL] [--name NAME]\n"
            "                                     add OpenAI-compatible provider account\n"
            "    ctok providers                   list OpenAI-compatible providers\n"
            "    ctok list                        list accounts\n"
            "    ctok remove <idx|id>             remove an account\n"
            "    ctok refresh                     reset account state + restart proxy\n"
            "    ctok keygen                      generate an API key for clients\n"
            "    ctok keys                        list API keys (masked)\n"
            "    ctok models <idx|id>             refresh + list models for one account\n"
            "    ctok routes [model...]           show provider order from order.json\n"
            "    ctok unlock|lock                 manage key cache\n"
            "    ctok gui                          open the macOS app interface\n"
            "    ctok serve [--port N] [--daemon] [--fast]\n"
            "                                     run local proxy\n"
            "    ctok onboard                     guided setup: API keys + platforms\n"
            "    ctok setup                       install claude wrapper + profile\n"
            "    ctok setup-agy                  install/refresh agy wrapper API key\n"
            "    ctok setup-codex                 configure Codex CLI\n"
            "    ctok setup-aider                 configure Aider\n"
            "    ctok setup-continue              configure Continue\n"
            "    ctok setup-goose                 configure Goose\n"
            "    ctok setup-zed                   configure Zed\n"
            "    ctok setup-cline                 print VS Code settings for Cline / Roo Code\n"
            "    ctok setup-llm                   configure Datasette llm CLI\n"
            "    ctok setup-openwebui             print env vars for Open WebUI\n"
            "    ctok setup-env                   print shell env vars for Anthropic/OpenAI clients\n"
            "    ctok uninstall                   restore claude\n"
            "    ctok status                      show pool + proxy status\n"
            "    ctok log [N]                     live request feed (N = replay last N first)\n"
            "    ctok mcp [--port N]              run MCP stdio server\n"
            "                                   AI chat client for the proxy\n");
        if (pool_fresh() && is_tty())
            fprintf(stderr, "\nFirst run? Guided setup (API keys + platforms): ctok onboard\n");
        return 2;
    }
    const char *cmd = argv[1];
    if (!strcmp(cmd, "mcp")) return cmd_mcp(argc - 1, argv + 1);
    if (!strcmp(cmd, "import")) return cmd_import(argc - 1, argv + 1);
    if (!strcmp(cmd, "add-gemini")) return cmd_add_gemini(argc - 1, argv + 1);
    if (!strcmp(cmd, "add-agy")) return cmd_add_acp("agy", argc - 1, argv + 1);
    if (!strcmp(cmd, "add-devin")) return cmd_add_acp("devin", argc - 1, argv + 1);
    if (!strcmp(cmd, "add-oauth")) return cmd_add_oauth(argc - 1, argv + 1);
    if (!strcmp(cmd, "add-chatgpt")) return cmd_add_chatgpt(argc - 1, argv + 1);
    if (!strcmp(cmd, "add-gemini-web")) return cmd_add_gemini_web(argc - 1, argv + 1);
    if (!strcmp(cmd, "add-aimode")) return cmd_add_aimode(argc - 1, argv + 1);
    if (!strcmp(cmd, "add-openai")) return cmd_add_openai(argc - 1, argv + 1);
    if (!strcmp(cmd, "providers")) return cmd_providers(argc - 1, argv + 1);
    if (!strcmp(cmd, "remove") || !strcmp(cmd, "rm")) return cmd_remove(argc - 1, argv + 1);
    if (!strcmp(cmd, "refresh")) return cmd_refresh(argc - 1, argv + 1);
    if (!strcmp(cmd, "keygen")) return cmd_keygen(argc - 1, argv + 1);
    if (!strcmp(cmd, "keys")) return cmd_keys(argc - 1, argv + 1);
    if (!strcmp(cmd, "list")) return cmd_list(argc - 1, argv + 1);
    if (!strcmp(cmd, "models")) return cmd_models(argc - 1, argv + 1);
    if (!strcmp(cmd, "routes")) return cmd_routes(argc - 1, argv + 1);
    if (!strcmp(cmd, "unlock")) return cmd_unlock(argc - 1, argv + 1);
    if (!strcmp(cmd, "gui")) return cmd_gui(argc - 1, argv + 1);
    if (!strcmp(cmd, "lock")) return cmd_lock(argc - 1, argv + 1);
    if (!strcmp(cmd, "serve")) return cmd_serve(argc, argv);
    if (!strcmp(cmd, "setup")) return cmd_setup(argc - 1, argv + 1);
    if (!strcmp(cmd, "setup-agy")) return cmd_setup_agy(argc - 1, argv + 1);
    if (!strcmp(cmd, "setup-codex")) return cmd_setup_codex(argc - 1, argv + 1);
    if (!strcmp(cmd, "setup-aider")) return cmd_setup_aider(argc - 1, argv + 1);
    if (!strcmp(cmd, "setup-continue")) return cmd_setup_continue(argc - 1, argv + 1);
    if (!strcmp(cmd, "setup-goose")) return cmd_setup_goose(argc - 1, argv + 1);
    if (!strcmp(cmd, "setup-zed")) return cmd_setup_zed(argc - 1, argv + 1);
    if (!strcmp(cmd, "setup-cline")) return cmd_setup_cline(argc - 1, argv + 1);
    if (!strcmp(cmd, "setup-llm")) return cmd_setup_llm(argc - 1, argv + 1);
    if (!strcmp(cmd, "setup-openwebui")) return cmd_setup_openwebui(argc - 1, argv + 1);
    if (!strcmp(cmd, "setup-env")) return cmd_setup_env(argc - 1, argv + 1);
    if (!strcmp(cmd, "onboard")) return cmd_onboard(argc - 1, argv + 1);
    if (!strcmp(cmd, "uninstall")) return cmd_uninstall(argc - 1, argv + 1);
    if (!strcmp(cmd, "status")) return cmd_status(argc - 1, argv + 1);
    if (!strcmp(cmd, "log")) return cmd_log(argc - 1, argv + 1);
    fprintf(stderr, "unknown command: %s\n", cmd);
    return 2;
}
