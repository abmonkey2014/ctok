// vex_main — offline CLI engine for the VEX IQ (2nd gen) Brain port.
// Reuses ctok's pure-C core (JSON, CTK1, pool, order routing) with every
// network-capable module stubbed out (see vex_stubs.c). Commands that need
// the network fail cleanly with "no network access on VEX IQ brain";
// unlock / decrypt / import / list / routes / status / refresh / remove
// keep working offline.
#include "vex_platform.h"
#include "pool.h"
#include "tok.h"
#include "order.h"
#include "prov.h"
#include "claude.h"
#include "gemini.h"
#include "acp.h"
#include "oauth.h"
#include "chatgpt.h"
#include "aimode.h"
#include "openai.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NO_NET "no network access on VEX IQ brain"

static void pool_path(char *out, size_t cap, const char *name) {
    const char *h = pool_home();
    if (h && *h) snprintf(out, cap, "%s/%s", h, name);
    else snprintf(out, cap, "%s", name);
}

static void print_accounts(JVal *pool, int verbose) {
    JVal *accs = pool_accounts(pool);
    if (!accs->len) { printf("No accounts in pool.\n"); return; }
    long now = ctok_vex_now_ms();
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
        if (!ctok_prov_available(tp)) printf("  [offline: no translater]");
        if (cd && now > 0) {
            if (cd > now) printf("  [cooldown %ldm]", (cd - now) / 60000);
            else printf("  [ready]");
        }
        if (verbose) {
            const char *plan = jstr(jget(a, "plan"));
            const JVal *models = jget(a, "models");
            printf("  plan=%s models=%zu", plan && *plan ? plan : "?",
                   models && models->t == J_ARR ? models->len : 0);
        }
        printf("\n");
    }
}

static int ensure_unlocked(void) {
    if (pool_is_unlocked()) return 0;
    char pp[300];
    pool_path(pp, sizeof pp, POOL_TOK);
    if (!ctok_vex_file_exists(pp)) {
        printf("No pool yet. Run: ctok import <file.tok>\n");
        return -1;
    }
    char *pass = prompt_pass("Pool passphrase: ");
    if (!pass) { printf("cancelled\n"); return -1; }
    char err[256];
    int rc = pool_unlock(pass, err, sizeof err);
    memset(pass, 0, strlen(pass)); free(pass);
    if (rc) { printf("%s\n", err); return -1; }
    return 0;
}

static JVal *load_pool_or_err(void) {
    if (ensure_unlocked()) return NULL;
    char err[256];
    JVal *p = pool_load_cached(err, sizeof err);
    if (!p) printf("%s\n", err);
    return p;
}

static int cmd_import(int argc, char **argv) {
    if (argc < 2) { printf("usage: ctok import <file.tok> [passphrase]\n"); return 2; }
    char *pass = argc >= 3 ? strdup(argv[2]) : prompt_pass("Token file password: ");
    if (!pass) { printf("cancelled\n"); return 1; }
    char err[512];
    int rc = pool_import(argv[1], pass, err, sizeof err);
    memset(pass, 0, strlen(pass)); free(pass);
    if (rc) { printf("import failed: %s\n", err); return 1; }
    char pp[300];
    pool_path(pp, sizeof pp, POOL_TOK);
    printf("Pool ready at %s\n", pp);
    printf("note: serve/proxy is unavailable on VEX IQ brain (%s)\n", NO_NET);
    return 0;
}

static int cmd_unlock(int argc, char **argv) {
    char *pass = argc >= 2 ? strdup(argv[1]) : prompt_pass("Pool passphrase: ");
    if (!pass) { printf("cancelled\n"); return 1; }
    char err[256];
    int rc = pool_unlock(pass, err, sizeof err);
    memset(pass, 0, strlen(pass)); free(pass);
    if (rc) { printf("%s\n", err); return 1; }
    printf("Unlocked.\n");
    return 0;
}

static int cmd_lock(void) {
    pool_lock();
    printf("Locked (cached key removed).\n");
    return 0;
}

static int cmd_list(void) {
    JVal *p = load_pool_or_err();
    if (!p) return 1;
    print_accounts(p, 1);
    jfree(p);
    return 0;
}

static int cmd_refresh(void) {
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
    if (rc) { printf("failed to save pool state\n"); return 1; }
    printf("Refreshed %d account(s) locally. Proxy/network refresh unavailable on VEX IQ brain.\n", n);
    return 0;
}

static int cmd_remove(int argc, char **argv) {
    if (argc < 2) { printf("usage: ctok remove <index|id|email>\n"); return 2; }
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
        printf("account not found: %s\n", target);
        jfree(p);
        return 1;
    }
    jfree(accs->items[rmIdx]);
    memmove(accs->items + rmIdx, accs->items + rmIdx + 1,
            (accs->len - rmIdx - 1) * sizeof(JVal *));
    accs->len--;
    int rc = pool_save_current(p);
    jfree(p);
    if (rc) { printf("failed to save pool\n"); return 1; }
    printf("Removed account.\n");
    return 0;
}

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

static int cmd_models(int argc, char **argv) {
    if (argc < 2) { printf("usage: ctok models <idx|id>\n"); return 2; }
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
    if (!a) { printf("account not found\n"); jfree(p); return 1; }
    const char *id = jstr(jget(a, "id"));
    const char *tp = acctj_type(a);
    char err[512] = {0};
    int inv = 0, rc = -1;
    if (!strcmp(tp, "gemini")) rc = gemini_refresh_models(a, &inv, err, sizeof err);
    else if (!strcmp(tp, "chatgpt")) rc = chatgpt_refresh_models(a, err, sizeof err);
    else if (!strcmp(tp, "aimode")) rc = aimode_refresh_models(a, err, sizeof err);
    else if (!strcmp(tp, "agy") || !strcmp(tp, "devin")) rc = acp_refresh_models(a, err, sizeof err);
    else if (!strcmp(tp, "openai")) rc = openai_refresh_models(a, err, sizeof err);
    else if (!strcmp(tp, "oauth")) rc = oauth_refresh_models(a, err, sizeof err);
    else { printf("no model refresh for type %s\n", tp); jfree(p); return 1; }
    if (rc) { printf("%s refresh failed: %s\n", id ? id : "?", err); jfree(p); return 1; }
    const JVal *ms = jget(a, "models");
    printf("%s (%s): %zu models\n", id ? id : "?", tp,
           ms && ms->t == J_ARR ? ms->len : 0);
    pool_save_current(p);
    jfree(p);
    return 0;
}

static int cmd_status(void) {
    const char *h = pool_home();
    printf("pool dir: %s\n", (h && *h) ? h : "(SD card root)");
    printf("unlocked: %s\n", pool_is_unlocked() ? "yes" : "no");
    char pp[300];
    pool_path(pp, sizeof pp, POOL_TOK);
    printf("pool.tok: %s (%s)\n", pp, ctok_vex_file_exists(pp) ? "present" : "missing");
    printf("network : unavailable (%s)\n", NO_NET);
    printf("proxy   : not running (serve needs sockets)\n");
    JVal *pool = load_pool_or_err();
    if (pool) { print_accounts(pool, 0); jfree(pool); }
    return 0;
}

static int cmd_serve(void) {
    printf("serve failed: %s (the proxy needs TCP sockets)\n", NO_NET);
    return 1;
}

static int cmd_offline_only(const char *what) {
    printf("%s failed: %s\n", what, NO_NET);
    return 1;
}

static int cmd_add_gemini(int argc, char **argv) {
    if (argc < 2) { printf("usage: ctok add-gemini <api-key> [...] [--name <label>]\n"); return 2; }
    const char *name = NULL;
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--name") && i + 1 < argc) name = argv[i + 1];
    JVal *p = load_pool_or_err();
    if (!p) return 1;
    int added = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--name")) { i++; continue; }
        char err[256] = {0};
        if (pool_upsert_gemini(p, argv[i], name, err, sizeof err)) {
            printf("add-gemini failed: %s\n", err);
            continue;
        }
        added++;
    }
    if (!added) { jfree(p); return 1; }
    int rc = pool_save_current(p);
    jfree(p);
    if (rc) { printf("failed to save pool\n"); return 1; }
    printf("Added/updated %d Gemini key(s).\n", added);
    return 0;
}

static int cmd_add_openai(int argc, char **argv) {
    if (argc < 2) { printf("usage: ctok add-openai <provider-id> [key] [--account-id ID] [--base-url URL] [--name NAME]\n"); return 2; }
    const char *pid = argv[1];
    const OpenProvider *prov = openai_provider(pid);
    if (!prov) { printf("add-openai failed: %s\n", NO_NET); return 1; }
    const char *key = (argc > 2 && argv[2][0] != '-') ? argv[2] : NULL;
    if (!key && prov->authEnv) key = getenv(prov->authEnv);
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
        printf("add-openai failed: %s\n", err);
        jfree(pool);
        return 1;
    }
    if (pool_save_current(pool)) { printf("failed to save pool\n"); jfree(pool); return 1; }
    jfree(pool);
    printf("Added %s.\n", pid);
    return 0;
}

static int cmd_add_acp(const char *type, int argc, char **argv) {
    const char *name = (argc >= 2 && strcmp(argv[1], "--name") == 0 && argc >= 3) ? argv[2] : type;
    JVal *p = load_pool_or_err();
    if (!p) return 1;
    char err[256] = {0};
    if (pool_upsert_acp(p, type, name, err, sizeof err)) {
        printf("add-%s failed: %s\n", type, err);
        jfree(p);
        return 1;
    }
    int rc = pool_save_current(p);
    jfree(p);
    if (rc) { printf("failed to save pool\n"); return 1; }
    printf("Added/updated %s CLI backend.\n", type);
    return 0;
}

static int cmd_add_oauth(int argc, char **argv) {
    if (argc < 2) { printf("usage: ctok add-oauth <token> [<token> ...] [--name <label>]\n"); return 2; }
    const char *name = NULL;
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--name") && i + 1 < argc) name = argv[++i];
    JVal *p = load_pool_or_err();
    if (!p) return 1;
    int added = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--name")) { i++; continue; }
        char err[256] = {0};
        if (pool_upsert_oauth(p, argv[i], name, err, sizeof err)) {
            printf("add-oauth warning: %s\n", err);
        }
        added++;
    }
    int rc = pool_save_current(p);
    jfree(p);
    if (rc) { printf("failed to save pool\n"); return 1; }
    printf("Added/updated %d OAuth token(s) (stored offline; requests will fail: %s).\n", added, NO_NET);
    return 0;
}

static int cmd_add_chatgpt(int argc, char **argv) {
    if (argc < 2) { printf("usage: ctok add-chatgpt <cookie-header|accessToken> [--name <label>] [--email <addr>]\n"); return 2; }
    const char *name = NULL, *email = NULL;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--name") && i + 1 < argc) name = argv[++i];
        else if (!strcmp(argv[i], "--email") && i + 1 < argc) email = argv[++i];
    }
    JVal *p = load_pool_or_err();
    if (!p) return 1;
    char err[256] = {0};
    if (pool_upsert_chatgpt(p, argv[1], email, name, err, sizeof err)) {
        printf("add-chatgpt failed: %s\n", err);
        jfree(p);
        return 1;
    }
    int rc = pool_save_current(p);
    jfree(p);
    if (rc) { printf("failed to save pool\n"); return 1; }
    printf("Added/updated ChatGPT account (stored offline; requests will fail: %s).\n", NO_NET);
    return 0;
}

static int cmd_add_gemini_web(int argc, char **argv) {
    if (argc < 2) { printf("usage: ctok add-gemini-web <cookie-header> [--name <label>] [--email <addr>]\n"); return 2; }
    const char *name = NULL, *email = NULL;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--name") && i + 1 < argc) name = argv[++i];
        else if (!strcmp(argv[i], "--email") && i + 1 < argc) email = argv[++i];
    }
    JVal *p = load_pool_or_err();
    if (!p) return 1;
    char err[256] = {0};
    if (pool_upsert_gemini_web(p, argv[1], email, name, err, sizeof err)) {
        printf("add-gemini-web failed: %s\n", err);
        jfree(p);
        return 1;
    }
    int rc = pool_save_current(p);
    jfree(p);
    if (rc) { printf("failed to save pool\n"); return 1; }
    printf("Added/updated Gemini web account (stored offline; requests will fail: %s).\n", NO_NET);
    return 0;
}

static int cmd_add_aimode(int argc, char **argv) {
    if (argc < 2) { printf("usage: ctok add-aimode <cookie-header> [--name <label>] [--email <addr>] [--bridge B]\n"); return 2; }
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
        printf("add-aimode failed: %s\n", err);
        jfree(p);
        return 1;
    }
    int rc = pool_save_current(p);
    jfree(p);
    if (rc) { printf("failed to save pool\n"); return 1; }
    printf("Added/updated AI Mode account (stored offline; requests will fail: %s).\n", NO_NET);
    return 0;
}

static void print_help(void) {
    printf("ctok offline on VEX IQ (2nd gen) — %s\n\n", NO_NET);
    printf("usage: ctok <command> [args]\n\n");
    printf("works offline:\n");
    printf("  import <file.tok> [pass]   decrypt CTK1 .tok and build pool.tok\n");
    printf("  unlock [passphrase]        decrypt pool.tok, cache the key\n");
    printf("  lock                       remove the cached key\n");
    printf("  list                       show pooled accounts\n");
    printf("  routes [model...]          show provider order from order.json\n");
    printf("  refresh                    reset cooldowns/status locally\n");
    printf("  remove <idx|id|email>      remove an account from the pool\n");
    printf("  status                     pool + offline status\n");
    printf("  add-oauth/add-chatgpt/add-gemini-web/add-aimode  store credentials offline\n");
    printf("  help                       this text\n\n");
    printf("fails cleanly (needs network):\n");
    printf("  serve, mcp, models, add-gemini, add-openai, add-agy, add-devin,\n");
    printf("  providers, setup*, onboard, keygen, keys, log, uninstall\n");
}

int ctok_vex_main(int argc, char **argv) {
    if (argc < 2) { print_help(); return 2; }
    const char *cmd = argv[1];
    if (!strcmp(cmd, "help") || !strcmp(cmd, "--help") || !strcmp(cmd, "-h")) { print_help(); return 0; }
    if (!strcmp(cmd, "import")) return cmd_import(argc - 1, argv + 1);
    if (!strcmp(cmd, "unlock")) return cmd_unlock(argc - 1, argv + 1);
    if (!strcmp(cmd, "lock")) return cmd_lock();
    if (!strcmp(cmd, "list")) return cmd_list();
    if (!strcmp(cmd, "routes")) return cmd_routes(argc - 1, argv + 1);
    if (!strcmp(cmd, "refresh")) return cmd_refresh();
    if (!strcmp(cmd, "remove") || !strcmp(cmd, "rm")) return cmd_remove(argc - 1, argv + 1);
    if (!strcmp(cmd, "models")) return cmd_models(argc - 1, argv + 1);
    if (!strcmp(cmd, "status")) return cmd_status();
    if (!strcmp(cmd, "serve")) return cmd_serve();
    if (!strcmp(cmd, "add-gemini")) return cmd_add_gemini(argc - 1, argv + 1);
    if (!strcmp(cmd, "add-openai")) return cmd_add_openai(argc - 1, argv + 1);
    if (!strcmp(cmd, "add-agy")) return cmd_add_acp("agy", argc - 1, argv + 1);
    if (!strcmp(cmd, "add-devin")) return cmd_add_acp("devin", argc - 1, argv + 1);
    if (!strcmp(cmd, "add-oauth")) return cmd_add_oauth(argc - 1, argv + 1);
    if (!strcmp(cmd, "add-chatgpt")) return cmd_add_chatgpt(argc - 1, argv + 1);
    if (!strcmp(cmd, "add-gemini-web")) return cmd_add_gemini_web(argc - 1, argv + 1);
    if (!strcmp(cmd, "add-aimode")) return cmd_add_aimode(argc - 1, argv + 1);
    if (!strcmp(cmd, "providers")) return cmd_offline_only("providers");
    if (!strcmp(cmd, "mcp")) return cmd_offline_only("mcp");
    if (!strcmp(cmd, "onboard")) return cmd_offline_only("onboard");
    if (!strcmp(cmd, "keygen") || !strcmp(cmd, "keys")) return cmd_offline_only(cmd);
    if (!strcmp(cmd, "log")) return cmd_offline_only("log");
    if (!strcmp(cmd, "uninstall")) return cmd_offline_only("uninstall");
    if (!strncmp(cmd, "setup", 5)) return cmd_offline_only(cmd);
    printf("unknown command: %s\n", cmd);
    return 2;
}

#ifndef CTOK_VEX_DEVICE
int main(int argc, char **argv) {
    return ctok_vex_main(argc, argv);
}
#endif
