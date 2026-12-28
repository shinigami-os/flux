#define _POSIX_C_SOURCE 200809L
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/file.h>
#include "../include/flux.h"
#include "../include/util.h"
#include "../include/history.h"


int flux_install(int argc, char **argv, const char *usage);
int flux_search(int argc, char **argv, const char *usage);
int flux_build(int argc, char **argv, const char *usage);
int flux_remove(int argc, char **argv, const char *usage);
int flux_check(int argc, char **argv, const char *usage);
int flux_upgrade(int argc, char **argv, const char *usage);
int flux_info(int argc, char **argv, const char *usage);
int flux_list(int argc, char **argv, const char *usage);
int flux_cache(int argc, char **argv, const char *usage);
int flux_autoremove(int argc, char **argv, const char *usage);
int flux_version(int argc, char **argv, const char *usage);
int flux_sys(int argc, char **argv, const char *usage);
int flux_why(int argc, char **argv, const char *usage);
int flux_checksum_backfill(int argc, char **argv, const char *usage);
int flux_hold(int argc, char **argv, const char *usage);
int flux_unhold(int argc, char **argv, const char *usage);
int flux_history(int argc, char **argv, const char *usage);
int flux_undo(int argc, char **argv, const char *usage);

flux_cmd_t commands[] = {
    {"install", flux_install, "Install one or more packages (from cache or compile)", "flux install [-y] [-f] [-v] [--keep-build-deps] <pkgs>"},
    {"search", flux_search, "Search available recipes", "flux search <query>"},
    {"build", flux_build, "Cross-compile a kotodama recipe into the bootstrap sysroot", "flux build --cross <pkg>"},
    {"remove", flux_remove, "Remove a package, optionally its orphaned deps", "flux remove [-a] <pkg>"},
    {"autoremove", flux_autoremove, "Remove all orphaned auto-installed dependencies", "flux autoremove [-n|--dry-run]"},
    {"why", flux_why, "Trace the dependency chain(s) keeping a package installed", "flux why <pkg>"},
    {"check", flux_check, "Check for package updates (read-only; add --files to also check for local modifications)", "flux check [--files]"},
    {"upgrade", flux_upgrade, "Install what the last 'flux check' found (it does not check again)", "flux upgrade"},
    {"history", flux_history, "List what flux installed, updated and removed, or one command's packages", "flux history [<number>]"},
    {"undo", flux_undo, "Revert the last command: the old versions come back, what it installed goes", "flux undo [-y]"},
    {"checksum-backfill", flux_checksum_backfill, "Record checksums for installed packages that predate conffile protection", "flux checksum-backfill"},
    {"hold", flux_hold, "Keep packages as they are: never installed, upgraded or removed (none: list them)", "flux hold [<pkgs>]"},
    {"unhold", flux_unhold, "Let flux manage held packages again", "flux unhold <pkgs>"},
    {"info", flux_info, "Show package details, dependencies, recipes", "flux info <pkg>"},
    {"list", flux_list, "List installed packages", "flux list [-a]"},
    {"cache", flux_cache, "Manage binary cache", "flux cache clean [--all|--unused] [-y]"},
    {"version", flux_version, "Show the installed flux version", "flux version"},
    {"sys", flux_sys, "Check/upgrade flux itself, kira-base, the kernel - or clean up old kernels", "flux sys check | flux sys upgrade [flux|base|kernel] | flux sys rollback base | flux sys clean kernel [--keep N]"},
    {NULL, NULL, NULL, NULL}
};

static int needs_root(const char *name) {
    static const char *const names[] = {"install", "remove", "autoremove", "upgrade", "check", "checksum-backfill", "build", "cache", "unhold", "undo", NULL};
    for (int i = 0; names[i]; i++)
        if (strcmp(name, names[i]) == 0) return 1;
    return 0;
}

// one command at a time changes the system: the desktop looks for updates by itself, maybe while the user installs something.
// The kernel drops the lock when flux exits, however it does. A flux started by a package's script runs under its parent's
static void take_lock(void) {
    if (getenv("FLUX_LOCKED")) return;
    int fd = open("/run/flux.lock", O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return;
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        flux_warn("another flux command is running, waiting for it to finish");
        flock(fd, LOCK_EX);
    }
    setenv("FLUX_LOCKED", "1", 1);
}

void flux_usage() {
    const char *bright = flux_color(FLUX_BRIGHT), *accent = flux_color(FLUX_ACCENT);
    const char *muted = flux_color(FLUX_MUTED), *reset = flux_color(FLUX_RESET);

    printf("\n%sflux%s - the %sKira Linux%s package manager\n", accent, reset, bright, reset);
    printf("%sby OxoGhost%s\n\n", muted, reset);

    printf("%sUSAGE%s\n", bright, reset);
    printf("  flux %s<command>%s [arguments]\n\n", accent, reset);

    printf("%sCOMMANDS%s\n", bright, reset);
    for (int i = 0; commands[i].handler != NULL; i++)
        printf("  %s%-30s%s%s%s%s\n", accent, commands[i].usage, reset, muted, commands[i].desc, reset);

    printf("\n%sRun 'flux help <command>' for more information on a command.%s\n\n", muted, reset);
}

int main(int argc, char **argv) {
    if(argc < 2){
        flux_usage();
        return FLUX_ERR_USAGE;
    }
    // a private or missing git source must be skipped, never ask for a GitHub login in the middle of a command
    setenv("GIT_TERMINAL_PROMPT", "0", 1);
    // git waits forever on a connection that died without a word: after a minute of nothing it gives up, and flux tries again
    setenv("GIT_HTTP_LOW_SPEED_LIMIT", "1", 0);
    setenv("GIT_HTTP_LOW_SPEED_TIME", "60", 0);
    char *command = argv[1];
    if (strcmp(command, "--version") == 0 || strcmp(command, "-v") == 0)
        command = "version";
    for(int i = 0; commands[i].handler != NULL; i++){
        if(strcmp(command, commands[i].name) == 0){
            int changes_system = needs_root(command) || (strcmp(command, "sys") == 0 && argc > 2 && strcmp(argv[2], "check") != 0);
            if (changes_system && geteuid() != 0) {
                const char *sub = strcmp(command, "sys") == 0 ? argv[2] : "";
                flux_err("'flux %s%s%s' changes the system and needs root - run it with sudo", command, sub[0] ? " " : "", sub);
                return FLUX_ERR_PERMISSION;
            }
            if (changes_system) {
                take_lock();
                flux_history_command(argc - 1, argv + 1);
            }
            if (geteuid() == 0)
                atexit(flux_run_triggers);
            return commands[i].handler(argc - 2, argv + 2, commands[i].usage);
        }
    }
    flux_err("unknown command: %s", command);
    if (strcmp(command, "update") == 0)
        printf("'sudo flux check' looks for updates, 'sudo flux upgrade' installs them\n");
    return FLUX_ERR_USAGE;
}
