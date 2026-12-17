#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "../include/flux.h"
#include "../include/util.h"

// flux hold [pkg...] / flux unhold <pkg...>: a held package is left exactly as it is. flux never installs, upgrades or
// removes it, not even as a dependency (a checkout linked where the package would install, a version kept on purpose).
// With no package, hold lists what is held.
int flux_hold(int argc, char **argv, const char *usage) {
    (void)usage;
    if (argc == 0) {
        char names[FLUX_MAX_INSTALL_QUEUE][FLUX_MAX_NAME_LEN];
        int count = 0;
        flux_held_list(names, FLUX_MAX_INSTALL_QUEUE, &count);
        if (count == 0) {
            flux_ok("no package is held");
            return FLUX_ERR_NONE;
        }
        for (int i = 0; i < count; i++)
            printf("%s%s\n", names[i], flux_db_is_installed(names[i]) ? "" : "  (not installed)");
        return FLUX_ERR_NONE;
    }
    if (geteuid() != 0) {
        flux_err("'flux hold' changes the system and needs root - run: sudo flux hold %s", argv[0]);
        return FLUX_ERR_PERMISSION;
    }
    for (int i = 0; i < argc; i++) {
        if (flux_held_set(argv[i], 1) != FLUX_ERR_NONE) return FLUX_ERR_GENERAL;
        flux_ok("%s is held: flux leaves it as it is", argv[i]);
    }
    return FLUX_ERR_NONE;
}

int flux_unhold(int argc, char **argv, const char *usage) {
    if (argc == 0) {
        flux_usage_error(usage);
        return FLUX_ERR_USAGE;
    }
    for (int i = 0; i < argc; i++) {
        if (!flux_is_held(argv[i])) {
            flux_warn("%s was not held", argv[i]);
            continue;
        }
        if (flux_held_set(argv[i], 0) != FLUX_ERR_NONE) return FLUX_ERR_GENERAL;
        flux_ok("%s is no longer held", argv[i]);
    }
    return FLUX_ERR_NONE;
}
