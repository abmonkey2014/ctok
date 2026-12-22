// CtOk.app launcher — CFBundleExecutable. Finds the real `ctok` binary
// next to itself inside the bundle and execs `ctok gui`, which dlopens
// libctok_gui.dylib (also in Contents/MacOS). Falls back to the deployed
// copy at ~/.claude-pool/bin/ctok.
#include <mach-o/dyld.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(void) {
    char self[4096];
    uint32_t sz = (uint32_t)sizeof self;
    if (_NSGetExecutablePath(self, &sz) != 0) return 1;
    char *sl = strrchr(self, '/');
    if (sl) *sl = 0;

    char ctok[4400];
    snprintf(ctok, sizeof ctok, "%s/ctok", self);
    if (access(ctok, X_OK) == 0) {
        execl(ctok, "ctok", "gui", (char *)NULL);
    }

    const char *home = getenv("HOME");
    if (home) {
        snprintf(ctok, sizeof ctok, "%s/.claude-pool/bin/ctok", home);
        if (access(ctok, X_OK) == 0) {
            execl(ctok, "ctok", "gui", (char *)NULL);
        }
    }

    fprintf(stderr, "CtOk: ctok binary not found (looked next to launcher and ~/.claude-pool/bin)\n");
    return 1;
}
