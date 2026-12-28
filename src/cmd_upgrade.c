#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "../include/flux.h"
#include "../include/util.h"

int flux_install(int argc, char **argv, const char *usage);

// installs what the last 'flux check' found, without checking again (same split as 'apk update'/'apk upgrade')
int flux_upgrade(int argc, char **argv, const char *usage) {
    (void)argv;
    if (argc != 0) {
        flux_usage_error(usage);
        return FLUX_ERR_USAGE;
    }

    char found[FLUX_MAX_INSTALL_QUEUE][FLUX_MAX_NAME_LEN];
    int found_count = flux_read_found_updates(found, NULL, FLUX_MAX_INSTALL_QUEUE);
    if (found_count < 0) {
        flux_err("no check to act on yet - run 'sudo flux check' first");
        return FLUX_ERR_GENERAL;
    }

    // held since that check: left alone
    char *install_argv[FLUX_MAX_INSTALL_QUEUE + 1];
    int n = 0;
    install_argv[n++] = "-y";
    for (int i = 0; i < found_count; i++)
        if (!flux_is_held(found[i])) install_argv[n++] = found[i];
    if (n == 1) {
        flux_ok("the last check found no updates - 'sudo flux check' looks again");
        return FLUX_ERR_NONE;
    }

    flux_action("Installing %d update%s found by the last check", n - 1, n == 2 ? "" : "s");
    // one batched call, same as "flux install pkg1 pkg2 ..." by hand - a plain install already reinstalls whenever the
    // version moved on, -f is only for forcing a rebuild of a package already at the latest version
    flux_install_keep_reasons();
    int err = flux_install(n, install_argv, "flux install [-y] [-f] <pkg>");
    if (err == FLUX_ERR_STOPPED) {
        flux_step("'sudo flux upgrade' installs the rest");
        return err;
    }
    if (err != FLUX_ERR_NONE) {
        flux_err("failed to install one or more updates (run 'sudo flux upgrade' again to retry them)");
        return err;
    }
    unlink(FLUX_UPDATES_PATH);
    return FLUX_ERR_NONE;
}
