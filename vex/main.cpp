// ctok offline engine entry point for the VEX IQ (2nd gen) Brain.
// VEXcode IQ / VS Code VEX extension C++ project wrapper. See VEX.md for
// the source list, build flags and download steps.
//
// Output uses the IQ (2nd gen) Console `printf` (visible in VEXcode's
// Monitor/Console window once connected to the Console Serial Port, or in
// the VS Code terminal).
#include "vex.h"
#include <stdio.h>
#include <string.h>

extern "C" {
int ctok_vex_main(int argc, char **argv);
void ctok_vex_set_passphrase(const char *pass);
void ctok_vex_set_home(const char *dir);
void ctok_vex_set_time_ms(long ms);
}

using namespace vex;

brain Brain;

// Pool passphrase. Leave empty to pass it as a command argument instead,
// e.g. run_line("unlock mypassphrase") or run_line("import test.tok pass").
static const char *kPassphrase = "";

// Commands run once at boot, in order. Edit this list.
// Put pool.tok / your addon-exported .tok files in the SD card root (FAT32).
static const char *kCommands[] = {
    "status",          // shows pool.tok present + whether it unlocks
    "list",            // lists decrypted accounts
    "routes",          // shows provider order from order.json
    "serve",           // expected to fail: no network access on VEX IQ brain
};

static int run_line(const char *lineIn) {
    char line[160];
    strncpy(line, lineIn, sizeof line - 1);
    line[sizeof line - 1] = 0;
    char *argv[10];
    int argc = 0;
    for (char *p = strtok(line, " "); p && argc < 10; p = strtok(NULL, " ")) {
        argv[argc++] = p;
    }
    if (!argc) return 0;
    printf("\nctok> %s\n", lineIn);
    int rc = ctok_vex_main(argc, argv);
    printf("ctok> exit %d\n", rc);
    return rc;
}

int main() {
    // If your project template calls vexcodeInit(), keep that call here.
    // VS Code VEX extension projects do not define vexcodeInit().
    // vexcodeInit();

    printf("\033[2Jctok offline on VEX IQ (2nd gen)\n");
    printf("no network access on this brain\n");

    // Optional: point the pool at a directory name instead of the SD root.
    // ctok_vex_set_home("some_dir");

    ctok_vex_set_passphrase(kPassphrase);
    ctok_vex_set_time_ms(0);

    for (unsigned i = 0; i < sizeof kCommands / sizeof kCommands[0]; i++) {
        run_line(kCommands[i]);
    }

    printf("\nctok> done\n");
    while (true) { wait(1, seconds); }
}
