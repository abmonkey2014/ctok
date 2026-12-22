// guard.c — process hardening: anti-debug, anti-injection scanner,
// self-integrity, machine-id derivation for pool key binding.
#include "guard.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#ifdef __APPLE__
#include <sys/sysctl.h>
#include <sys/ptrace.h>
#include <mach-o/dyld.h>
#else
#include <sys/prctl.h>
#endif

// NOTE: __RESTRICT lives in main.c (the executable). Putting it in this
// file would land it in libctok_core.dylib and break @rpath expansion.

static pid_t g_pid;

#ifndef CTOK_CALM

static char g_exepath[4096];
static unsigned long long g_exehash;
static time_t g_exemtime;
static off_t g_exesize;

static const char *DENY[] = {
    "lldb", "gdb", "debugserver", "lldb-server", "lldb-mi", "lldb-vscode",
    "frida", "cycript", "insert_dylib", "optool", "class-dump", "dtrace",
    "vmmap", "sample ", "heap", "malloc_history", "spindump", "task_for_pid",
    "ptrace", "strace", "ltrace", "radare2", "r2 ", "cutter", "ghidra",
    "hopper", "ida64", "ida ", "windbg", "x64dbg", "ollydbg", "procmon",
    "procexp", "wireshark", "tcpdump", "mitmproxy", "burpsuite", "charles",
    "fiddler", "proxyman", NULL
};

static int deny_match(const char *s) {
    for (int i = 0; DENY[i]; i++)
        if (strstr(s, DENY[i])) return 1;
    return 0;
}

// does `line` reference our pid as a standalone token?
static int refs_our_pid(const char *line) {
    char pidbuf[16];
    snprintf(pidbuf, sizeof pidbuf, " %d ", (int)g_pid);
    char hay[8192];
    snprintf(hay, sizeof hay, " %s ", line);
    // normalize: ensure token boundaries around pid digits
    for (char *p = hay; (p = strstr(p, pidbuf)); p += strlen(pidbuf)) {
        // pidbuf already has spaces; strstr found " <pid> " inside " <line> "
        return 1;
    }
    // also match pid at end/start without trailing space handled above
    return 0;
}

static int foreign_image_found(void);

static void die_tampered(const char *why) {
    fprintf(stderr, "ctok: self-protection triggered (%s) — exiting\n", why);
    _exit(137);
}

// ---------- traced checks ----------
static int am_i_traced(void) {
#ifdef __APPLE__
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, (int)getpid() };
    struct kinfo_proc kp;
    size_t sz = sizeof kp;
    if (sysctl(mib, 4, &kp, &sz, NULL, 0) == 0)
        return (kp.kp_proc.p_flag & P_TRACED) != 0;
    return 0;
#else
    int fd = open("/proc/self/status", O_RDONLY);
    if (fd < 0) return 0;
    char b[2048]; ssize_t n = read(fd, b, sizeof b - 1); close(fd);
    if (n <= 0) return 0;
    b[n] = 0;
    char *t = strstr(b, "TracerPid:");
    if (!t) return 0;
    t += 10;
    while (*t == ' ' || *t == '\t') t++;
    return *t != '0';
#endif
}

// ---------- process scan ----------
// kill suspicious debugger/injector processes whose cmdline references our pid
static void scan_processes(void) {
    FILE *f;
#ifdef __APPLE__
    f = popen("ps -axo pid=,args=", "r");
#else
    f = popen("ps -eo pid=,args=", "r");
#endif
    if (!f) return;
    char line[8192];
    while (fgets(line, sizeof line, f)) {
        // skip our own lines and the ps itself
        if (strstr(line, "ps -axo") || strstr(line, "ps -eo")) continue;
        if (!deny_match(line)) continue;
        if (!refs_our_pid(line)) continue;
        // extract pid (first field)
        pid_t p = (pid_t)strtol(line, NULL, 10);
        if (p > 1 && p != g_pid) {
            fprintf(stderr, "ctok: killing suspicious process %d: %.120s\n", (int)p, line + strspn(line, " \t0123456789"));
            kill(p, SIGKILL);
        }
    }
    pclose(f);
}

// parent-process check: refuse to run under a debugger/injector.
// Only the parent's executable NAME is inspected — its argv legitimately
// contains user text (e.g. a shell script that mentions "lldb").
static int parent_is_bad(void) {
    pid_t pp = getppid();
    if (pp <= 1) return 0;
#ifdef __APPLE__
    char cmd[64], b[512] = {0};
    snprintf(cmd, sizeof cmd, "ps -o comm= -p %d", (int)pp);
    FILE *f = popen(cmd, "r");
    if (!f) return 0;
    if (fgets(b, sizeof b, f)) { }
    pclose(f);
    // comm may be a full path; keep basename + whole string for matching
    return deny_match(b);
#else
    char path[64], b[256];
    snprintf(path, sizeof path, "/proc/%d/comm", (int)pp);
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        snprintf(path, sizeof path, "/proc/%d/exe", (int)pp);
        fd = open(path, O_RDONLY);
        if (fd < 0) return 0;
        ssize_t n = readlink(path, b, sizeof b - 1);
        close(fd);
        if (n <= 0) return 0;
        b[n] = 0;
        char *s = strrchr(b, '/');
        return deny_match(s ? s + 1 : b);
    }
    ssize_t n = read(fd, b, sizeof b - 1); close(fd);
    if (n <= 0) return 0;
    b[n] = 0;
    return deny_match(b);
#endif
}

// ---------- self integrity ----------
static unsigned long long fnv1a(const unsigned char *p, size_t n) {
    unsigned long long h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ULL; }
    return h;
}

static void self_path(char *out, size_t cap) {
#ifdef __APPLE__
    uint32_t sz = (uint32_t)cap;
    if (_NSGetExecutablePath(out, &sz) != 0) { out[0] = 0; return; }
#else
    ssize_t n = readlink("/proc/self/exe", out, cap - 1);
    if (n < 0) { out[0] = 0; return; }
    out[n] = 0;
#endif
}

static int self_integrity_ok(void) {
    if (!g_exepath[0] || !g_exehash) return 1;
    struct stat st;
    if (stat(g_exepath, &st) != 0) return 0;
    if (st.st_size != g_exesize || st.st_mtime != g_exemtime) return 0;
    int fd = open(g_exepath, O_RDONLY);
    if (fd < 0) return 0;
    unsigned char *b = malloc(st.st_size ? st.st_size : 1);
    if (!b) { close(fd); return 1; }
    size_t got = 0;
    while (got < (size_t)st.st_size) {
        ssize_t r = read(fd, b + got, (size_t)st.st_size - got);
        if (r <= 0) break;
        got += (size_t)r;
    }
    close(fd);
    int ok = (got == (size_t)st.st_size) && fnv1a(b, got) == g_exehash;
    free(b);
    return ok;
}

static void integrity_init(void) {
    self_path(g_exepath, sizeof g_exepath);
    if (!g_exepath[0]) return;
    struct stat st;
    if (stat(g_exepath, &st) != 0) return;
    int fd = open(g_exepath, O_RDONLY);
    if (fd < 0) return;
    unsigned char *b = malloc(st.st_size ? st.st_size : 1);
    if (!b) { close(fd); return; }
    size_t got = 0;
    while (got < (size_t)st.st_size) {
        ssize_t r = read(fd, b + got, (size_t)st.st_size - got);
        if (r <= 0) break;
        got += (size_t)r;
    }
    close(fd);
    g_exehash = fnv1a(b, got);
    g_exesize = st.st_size;
    g_exemtime = st.st_mtime;
    free(b);
}

// ---------- watchdog ----------
static void *watchdog(void *arg) {
    (void)arg;
    int tick = 0;
    for (;;) {
        sleep(2);
        tick++;
        if (am_i_traced()) die_tampered("ptrace/debugger attached");
        if ((tick % 2) == 0) scan_processes();       // every ~4s
        if ((tick % 15) == 0) {
            if (!self_integrity_ok()) die_tampered("binary modified on disk");
            if (foreign_image_found()) die_tampered("foreign dylib injected");
        }
    }
    return NULL;
}

// ---------- dyld image audit ----------
// Any image loaded outside the expected set means a dylib was injected
// (DYLD_INSERT_LIBRARIES, dlopen from a hook, etc). Kill on sight.
#ifdef __APPLE__
static int image_path_ok(const char *p) {
    if (!p) return 1;
    static const char *ok[] = {
        "/usr/lib/", "/System/", "/usr/local/lib/", "/opt/homebrew/",
        "/Library/Apple/", "/AppleInternal/", NULL
    };
    for (int i = 0; ok[i]; i++)
        if (!strncmp(p, ok[i], strlen(ok[i]))) return 1;
    // our own install locations: repo src/, deployed bin/, and anything
    // under the user's home that is part of the ctok install
    const char *home = getenv("HOME");
    if (home) {
        char pref[4200];
        snprintf(pref, sizeof pref, "%s/.claude-pool/", home);
        if (!strncmp(p, pref, strlen(pref))) return 1;
        snprintf(pref, sizeof pref, "%s/.ctok/", home);
        if (!strncmp(p, pref, strlen(pref))) return 1;
    }
    // the main executable itself, its own directory (app bundles keep
    // their dylibs next to the exe), and its repo dir
    if (g_exepath[0] && !strncmp(p, g_exepath, strlen(g_exepath))) return 1;
    if (g_exepath[0]) {
        char dir[4096];
        snprintf(dir, sizeof dir, "%s", g_exepath);
        char *sl = strrchr(dir, '/');
        if (sl) {
            *sl = 0;
            size_t dl = strlen(dir);
            if (dl && !strncmp(p, dir, dl) && p[dl] == '/') return 1;
        }
    }
    return 0;
}
#endif // __APPLE__

static int foreign_image_found(void) {
#ifdef __APPLE__
    uint32_t n = _dyld_image_count();
    for (uint32_t i = 0; i < n; i++) {
        const char *name = _dyld_get_image_name(i);
        if (!image_path_ok(name)) {
            fprintf(stderr, "ctok: foreign dylib loaded: %s\n", name ? name : "?");
            return 1;
        }
    }
#endif
    return 0;
}

#endif // CTOK_CALM

// ---------- machine id ----------
int guard_machine_id(char *out, size_t cap) {
    out[0] = 0;
#ifdef __APPLE__
    // host UUID — stable per machine, no privileges needed
    char buf[256] = {0};
    size_t sz = sizeof buf;
    if (sysctlbyname("kern.uuid", buf, &sz, NULL, 0) == 0 && buf[0]) {
        snprintf(out, cap, "%s", buf);
        return 0;
    }
#else
    const char *paths[] = { "/etc/machine-id", "/var/lib/dbus/machine-id", NULL };
    for (int i = 0; paths[i]; i++) {
        int fd = open(paths[i], O_RDONLY);
        if (fd < 0) continue;
        char b[128]; ssize_t n = read(fd, b, sizeof b - 1); close(fd);
        if (n <= 0) continue;
        b[n] = 0;
        // trim whitespace
        char *e = b + strlen(b);
        while (e > b && (e[-1] == '\n' || e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r')) *--e = 0;
        if (b[0]) { snprintf(out, cap, "%s", b); return 0; }
    }
    // fallback: dmi product uuid
    int fd = open("/sys/class/dmi/id/product_uuid", O_RDONLY);
    if (fd >= 0) {
        char b[128]; ssize_t n = read(fd, b, sizeof b - 1); close(fd);
        if (n > 0) { b[n] = 0; char *e = b + strlen(b); while (e > b && (e[-1]=='\n'||e[-1]==' ')) *--e=0; if (b[0]) { snprintf(out, cap, "%s", b); return 0; } }
    }
#endif
    if (!out[0]) snprintf(out, cap, "unknown");
    return 0;
}

// watchdog thread does not survive fork() — (re)start it explicitly
static void spawn_watchdog(void) {
#ifndef CTOK_CALM
    pthread_t th;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &at, watchdog, NULL) == 0)
        pthread_attr_destroy(&at);
#endif
}

void guard_reset_pid(void) {
    g_pid = getpid();
    spawn_watchdog();   // fork() dropped the parent's watchdog thread
}

void guard_init(void) {
    g_pid = getpid();
#ifndef CTOK_CALM

    // strip injection-prone env vars (children + any late dyld reads)
#ifdef __APPLE__
    ptrace(PT_DENY_ATTACH, 0, 0, 0);
    extern char **environ;
    for (char **e = environ; e && *e; e++) {
        if (!strncmp(*e, "DYLD_", 5)) {
            char *eq = strchr(*e, '=');
            if (eq) memset(*e, 0, (size_t)(eq - *e));   // blank the name
        }
    }
#else
    prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
    unsetenv("LD_PRELOAD");
    unsetenv("LD_AUDIT");
    unsetenv("LD_PROFILE");
    unsetenv("LD_DEBUG");
#endif

    if (parent_is_bad()) {
        fprintf(stderr, "ctok: refusing to run under a debugger/injector parent\n");
        _exit(137);
    }
    if (am_i_traced()) die_tampered("already traced at startup");
    integrity_init();
    if (foreign_image_found()) die_tampered("foreign dylib at startup");

    spawn_watchdog();
#endif // CTOK_CALM
}
