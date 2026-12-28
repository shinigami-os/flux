#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include "../include/flux.h"
#include "../include/util.h"

static const char *strip_v(const char *tag) {
    return (tag[0] == 'v' || tag[0] == 'V') ? tag + 1 : tag;
}

static int read_base_version(const char *path, char *out, size_t outlen) {
    FILE *f = fopen(path, "r");
    if (!f) return FLUX_ERR_NOT_FOUND;

    char line[128];
    int found = 0;
    while (fgets(line, sizeof(line), f)) {
        strip_newline(line);
        if (strncmp(line, "KIRA_BASE_VERSION=", 18) == 0) {
            snprintf(out, outlen, "%s", line + 18);
            found = 1;
            break;
        }
    }
    fclose(f);
    return found ? FLUX_ERR_NONE : FLUX_ERR_NOT_FOUND;
}

static int download_signed(const char *base_url, const char *version, const char *filename, const char *dest_dir, const char *pub_path) {
    char dest[FLUX_MAX_PATH_LEN];
    snprintf(dest, sizeof(dest), "%s/%s", dest_dir, filename);

    char url[FLUX_MAX_URL_LEN + FLUX_MAX_PATH_LEN];
    char cmd[1024];

    snprintf(url, sizeof(url), "%s/kira-base/%s/%s", base_url, version, filename);
    if (flux_download(url, dest) != FLUX_ERR_NONE) return FLUX_ERR_NETWORK;

    snprintf(url, sizeof(url), "%s/kira-base/%s/%s.minisig", base_url, version, filename);
    char sig_dest[FLUX_MAX_PATH_LEN + 8];
    snprintf(sig_dest, sizeof(sig_dest), "%s.minisig", dest);
    snprintf(cmd, sizeof(cmd), "curl -fL --retry 3 --retry-all-errors --max-time 60 -o \"%s\" \"%s\"", sig_dest, url);
    if (system(cmd) != 0) return FLUX_ERR_NETWORK;

    return flux_cache_verify(dest, pub_path);
}

static int atomic_replace(const char *src, const char *dst) {
    char staged[FLUX_MAX_PATH_LEN + 8];
    snprintf(staged, sizeof(staged), "%s.new", dst);

    char cmd[1024];
    snprintf(cmd, sizeof(cmd), "cp -a \"%s\" \"%s\"", src, staged);
    if (system(cmd) != 0) return FLUX_ERR_GENERAL;

    if (rename(staged, dst) != 0) {
        remove(staged);
        return FLUX_ERR_GENERAL;
    }
    return FLUX_ERR_NONE;
}

#define FLUX_MAX_BASE_SERVICES 64
#define FLUX_BASE_SERVICES_RECORD "/var/lib/flux/kira-base-services"

// reconciles /etc/sv against kira-base's shipped services only, leaving flux-package-owned service dirs (dbus, networkmanager, etc.) untouched
static void sync_base_services(const char *rootfs_dir, char (*new_services)[FLUX_MAX_NAME_LEN], int new_count) {
    FILE *rf = fopen(FLUX_BASE_SERVICES_RECORD, "r");
    if (rf) {
        char line[FLUX_MAX_NAME_LEN];
        while (fgets(line, sizeof(line), rf)) {
            strip_newline(line);
            if (strlen(line) == 0) continue;

            int still_shipped = 0;
            for (int i = 0; i < new_count; i++) {
                if (strcmp(line, new_services[i]) == 0) { still_shipped = 1; break; }
            }
            if (!still_shipped) {
                flux_step("removing service no longer shipped by kira-base: %s", line);
                char cmd[FLUX_MAX_PATH_LEN + 64];
                snprintf(cmd, sizeof(cmd), "sv down /etc/sv/%s >/dev/null 2>&1; rm -rf /etc/sv/%s", line, line);
                system(cmd);
            }
        }
        fclose(rf);
    }

    for (int i = 0; i < new_count; i++) {
        char src[FLUX_MAX_PATH_LEN + 32];
        char dst[FLUX_MAX_PATH_LEN];
        snprintf(src, sizeof(src), "%s/etc/sv/%s", rootfs_dir, new_services[i]);
        snprintf(dst, sizeof(dst), "/etc/sv/%s", new_services[i]);

        struct stat st;
        if (stat(src, &st) != 0) continue;

        char cmd[(FLUX_MAX_PATH_LEN + 32) * 3];
        snprintf(cmd, sizeof(cmd), "rm -rf \"%s\" && cp -a \"%s\" \"%s\"", dst, src, dst);
        if (system(cmd) == 0) {
            flux_step("updated service /etc/sv/%s", new_services[i]);
            // greetd's %post-install disables getty-tty1 (they fight over tty1); redo that here since this restore just undid it
            if (strcmp(new_services[i], "getty-tty1") == 0) {
                struct stat greetd_st;
                if (stat("/etc/sv/greetd/run", &greetd_st) == 0)
                    system("touch /etc/sv/getty-tty1/down; sv down /etc/sv/getty-tty1 >/dev/null 2>&1");
            }
        }
    }

    mkdir("/var/lib/flux", 0755);
    FILE *wf = fopen(FLUX_BASE_SERVICES_RECORD, "w");
    if (wf) {
        for (int i = 0; i < new_count; i++)
            fprintf(wf, "%s\n", new_services[i]);
        fclose(wf);
    }
}

// what the last base update or rollback replaced, laid out like a release: 'flux sys rollback base' applies it like one, and
// kira-base's initramfs copies it back by itself when booted with kira.base=previous
#define FLUX_BASE_PREVIOUS "/var/lib/flux/base-previous"

static int save_path(FILE *mf, const char *category, const char *target) {
    struct stat st;
    if (lstat(target, &st) != 0) {
        fprintf(mf, "absent %s\n", target);
        return FLUX_ERR_NONE;
    }

    char cmd[FLUX_MAX_PATH_LEN * 4];
    snprintf(cmd, sizeof(cmd), "dst=\"" FLUX_BASE_PREVIOUS ".new%s\"; mkdir -p \"${dst%%/*}\" && cp -a \"%s\" \"$dst\"%s", target, target,
             strcmp(category, "service") == 0 ? " && rm -rf \"$dst/supervise\" \"$dst/log/supervise\"" : "");
    if (system(cmd) != 0) return FLUX_ERR_GENERAL;
    fprintf(mf, "%s %s\n", category, target);
    return FLUX_ERR_NONE;
}

// saves the installed version of everything the release in rootfs_dir is about to replace
static int save_current_base(const char *rootfs_dir) {
    char path[FLUX_MAX_PATH_LEN + 32];
    snprintf(path, sizeof(path), "%s/etc/kira-update-manifest", rootfs_dir);
    FILE *in = fopen(path, "r");
    if (!in) {
        flux_err("kira-update-manifest missing from release");
        return FLUX_ERR_GENERAL;
    }
    system("rm -rf " FLUX_BASE_PREVIOUS ".new && mkdir -p " FLUX_BASE_PREVIOUS ".new/etc");
    FILE *mf = fopen(FLUX_BASE_PREVIOUS ".new/etc/kira-update-manifest", "w");
    if (!mf) {
        fclose(in);
        return FLUX_ERR_GENERAL;
    }

    int err = save_path(mf, "live", "/etc/kira-release");
    char services[FLUX_MAX_BASE_SERVICES * 2][FLUX_MAX_NAME_LEN];
    int service_count = 0;
    char line[300];
    while (err == FLUX_ERR_NONE && fgets(line, sizeof(line), in)) {
        strip_newline(line);
        char *target = strchr(line, ' ');
        if (!target) continue;
        *target++ = '\0';

        if (strcmp(line, "register") == 0) {
            target[strcspn(target, " ")] = '\0';
            flux_pkg_info_t info;
            memset(&info, 0, sizeof(info));
            if (flux_db_read_info(target, &info) != FLUX_ERR_NONE || strcmp(info.source, "base") != 0) continue;
            snprintf(path, sizeof(path), "/var/lib/flux/installed/%.64s/info", target);
            err = save_path(mf, "live", path);
        } else if (strncmp(target, "/etc/sv/", 8) == 0) { // "absent" ones too
            if (service_count < FLUX_MAX_BASE_SERVICES)
                snprintf(services[service_count++], FLUX_MAX_NAME_LEN, "%.63s", strrchr(target, '/') + 1);
        } else if (strcmp(target, "/etc/kira-release") != 0) {
            err = save_path(mf, strcmp(line, "absent") == 0 ? "live" : line, target);
        }
    }
    fclose(in);

    // and the services of the installed base that the release no longer has
    FILE *rf = fopen(FLUX_BASE_SERVICES_RECORD, "r");
    while (rf && service_count < FLUX_MAX_BASE_SERVICES * 2 && fgets(line, sizeof(line), rf)) {
        strip_newline(line);
        int known = line[0] == '\0';
        for (int i = 0; i < service_count && !known; i++) known = strcmp(services[i], line) == 0;
        if (!known) snprintf(services[service_count++], FLUX_MAX_NAME_LEN, "%.63s", line);
    }
    if (rf) fclose(rf);
    for (int i = 0; i < service_count && err == FLUX_ERR_NONE; i++) {
        snprintf(path, sizeof(path), "/etc/sv/%s", services[i]);
        err = save_path(mf, "service", path);
    }

    // the initramfs a release replaces is not in its manifest (see apply_initramfs)
    snprintf(path, sizeof(path), "%s/lib/modules", rootfs_dir);
    DIR *d = opendir(path);
    struct dirent *e;
    while (d && err == FLUX_ERR_NONE && (e = readdir(d)) != NULL) {
        snprintf(path, sizeof(path), "/boot/initrd.img-%.200s", e->d_name);
        if (e->d_name[0] != '.' && access(path, F_OK) == 0) err = save_path(mf, "boot", path);
    }
    if (d) closedir(d);

    if (fclose(mf) != 0) err = FLUX_ERR_GENERAL;
    if (err == FLUX_ERR_NONE &&
        system("rm -rf " FLUX_BASE_PREVIOUS " && mv " FLUX_BASE_PREVIOUS ".new " FLUX_BASE_PREVIOUS " && sync") == 0)
        return FLUX_ERR_NONE;
    system("rm -rf " FLUX_BASE_PREVIOUS ".new");
    flux_err("could not keep a copy of the installed base in " FLUX_BASE_PREVIOUS " (disk full?), nothing was changed");
    return FLUX_ERR_GENERAL;
}

static void apply_manifest(const char *rootfs_dir, int *boot_pending) {
    char manifest_path[FLUX_MAX_PATH_LEN + 32];
    snprintf(manifest_path, sizeof(manifest_path), "%s/etc/kira-update-manifest", rootfs_dir);

    FILE *mf = fopen(manifest_path, "r");
    if (!mf) {
        flux_err("kira-update-manifest missing from release, nothing applied");
        return;
    }

    char base_services[FLUX_MAX_BASE_SERVICES][FLUX_MAX_NAME_LEN];
    int base_service_count = 0;

    char line[300];
    while (fgets(line, sizeof(line), mf)) {
        strip_newline(line);
        if (strlen(line) == 0) continue;

        char *sp = strchr(line, ' ');
        if (!sp) continue;
        *sp = '\0';
        const char *category = line;
        const char *target = sp + 1;

        if (strcmp(category, "register") == 0) {
            // "register <package> <version>": a tool the base ships, recorded so Alpine never replaces it
            char *ver = strchr(target, ' ');
            if (ver) {
                *ver++ = '\0';
                if (flux_db_register_base(target, ver) == FLUX_ERR_NONE)
                    flux_step("registered %s %s as part of the base", target, ver);
            }
            continue;
        }

        if (strcmp(category, "absent") == 0) {
            if (remove(target) == 0) flux_step("removed %s", target);
            continue;
        }

        char src[FLUX_MAX_PATH_LEN + 16];
        snprintf(src, sizeof(src), "%s%s", rootfs_dir, target);

        struct stat st;
        if (stat(src, &st) != 0) {
            flux_warn("%s missing from release, skipping", target);
            continue;
        }

        if (strcmp(category, "live") == 0) {
            if (atomic_replace(src, target) == FLUX_ERR_NONE && strncmp(target, "/var/lib/flux/", 14) != 0)
                flux_step("updated %s", target);
        } else if (strncmp(category, "restart:", 8) == 0) {
            if (atomic_replace(src, target) == FLUX_ERR_NONE) {
                flux_step("updated %s", target);
                char svc_cmd[256];
                snprintf(svc_cmd, sizeof(svc_cmd), "sv restart /etc/sv/%s", category + 8);
                system(svc_cmd);
            }
        } else if (strcmp(category, "boot") == 0) {
            if (atomic_replace(src, target) == FLUX_ERR_NONE) {
                flux_step("staged %s (applies on next boot)", target);
                *boot_pending = 1;
            }
        } else if (strcmp(category, "service") == 0) {
            if (base_service_count < FLUX_MAX_BASE_SERVICES) {
                const char *name = strrchr(target, '/');
                name = name ? name + 1 : target;
                strncpy(base_services[base_service_count], name, FLUX_MAX_NAME_LEN - 1);
                base_services[base_service_count][FLUX_MAX_NAME_LEN - 1] = '\0';
                base_service_count++;
            }
        }
    }
    fclose(mf);

    sync_base_services(rootfs_dir, base_services, base_service_count);
}

// the initramfs holds the modules of the kernel this base was built with: it is only written over that kernel's, if it is
// installed. Over any other (the running one, before a kernel upgrade) it would leave a kernel that cannot load the
// drivers its root disk needs; the kernel upgrade brings its own initramfs anyway
static void apply_initramfs(const char *scratch, const char *rootfs_dir, int *boot_pending) {
    char modules[FLUX_MAX_PATH_LEN];
    snprintf(modules, sizeof(modules), "%s/lib/modules", rootfs_dir);
    DIR *d = opendir(modules);
    if (!d) return;

    char new_initramfs[FLUX_MAX_PATH_LEN];
    snprintf(new_initramfs, sizeof(new_initramfs), "%s/initramfs.cpio.gz", scratch);

    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        char vmlinuz[FLUX_MAX_PATH_LEN], initrd_path[FLUX_MAX_PATH_LEN];
        snprintf(vmlinuz, sizeof(vmlinuz), "/boot/vmlinuz-%.200s", e->d_name);
        snprintf(initrd_path, sizeof(initrd_path), "/boot/initrd.img-%.200s", e->d_name);
        struct stat st;
        if (stat(vmlinuz, &st) != 0) {
            flux_step("kernel %s is not installed, its initramfs comes with 'flux sys upgrade kernel'", e->d_name);
            continue;
        }
        if (atomic_replace(new_initramfs, initrd_path) == FLUX_ERR_NONE) {
            flux_step("staged %s (applies on next boot)", initrd_path);
            *boot_pending = 1;
        } else {
            flux_warn("failed to stage new initramfs at %s", initrd_path);
        }
    }
    closedir(d);
}

int flux_base_update(int argc, char **argv, const char *usage) {
    int force = 0;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-f") == 0 || strcmp(argv[i], "--force") == 0)
            force = 1;
        else {
            flux_usage_error(usage);
            return FLUX_ERR_USAGE;
        }
    }

    char current[64];
    if (read_base_version("/etc/kira-release", current, sizeof(current)) != FLUX_ERR_NONE) {
        flux_err("/etc/kira-release not found, is this a Kira system?");
        return FLUX_ERR_NOT_FOUND;
    }

    flux_action("Checking for a newer kira-base release");
    char tag[64];
    int fetch_err = flux_fetch_latest_git_tag(KIRA_BASE_REPO_URL, tag, sizeof(tag));
    if (fetch_err == FLUX_ERR_NOT_FOUND) {
        flux_warn("no release tags found at %s", KIRA_BASE_REPO_URL);
        return FLUX_ERR_NOT_FOUND;
    }
    if (fetch_err != FLUX_ERR_NONE) {
        flux_err("could not reach %s to check for updates", KIRA_BASE_REPO_URL);
        return FLUX_ERR_NETWORK;
    }

    const char *version = strip_v(tag);
    if (strcmp(version, current) == 0 && !force) {
        flux_ok("kira-base already up to date (%s)", current);
        return FLUX_ERR_NONE;
    }

    flux_action("Updating kira-base %s -> %s", current, version);

    flux_config_t config;
    memset(&config, 0, sizeof(config));
    if (flux_load_config(&config) != FLUX_ERR_NONE) return FLUX_ERR_GENERAL;
    if (strlen(config.binary_cache_url) == 0) {
        flux_err("binary_cache_url not set in flux.conf");
        return FLUX_ERR_GENERAL;
    }

    if (flux_make_build_dir() != FLUX_ERR_NONE) return FLUX_ERR_GENERAL;
    const char *scratch = FLUX_BUILD_DIR "/base-update";
    char cmd[1024];
    snprintf(cmd, sizeof(cmd), "rm -rf \"%s\" && mkdir -p \"%s\"", scratch, scratch);
    system(cmd);

    flux_step("downloading rootfs.tar.xz...");
    if (download_signed(config.binary_cache_url, version, "rootfs.tar.xz", scratch, config.flux_pub_path) != FLUX_ERR_NONE) {
        flux_err("failed to fetch or verify rootfs.tar.xz");
        return FLUX_ERR_NETWORK;
    }

    flux_step("downloading initramfs.cpio.gz...");
    if (download_signed(config.binary_cache_url, version, "initramfs.cpio.gz", scratch, config.flux_pub_path) != FLUX_ERR_NONE) {
        flux_err("failed to fetch or verify initramfs.cpio.gz");
        return FLUX_ERR_NETWORK;
    }

    char rootfs_dir[FLUX_MAX_PATH_LEN];
    snprintf(rootfs_dir, sizeof(rootfs_dir), "%s/rootfs", scratch);
    snprintf(cmd, sizeof(cmd), "mkdir -p \"%s\" && tar -xJf \"%s/rootfs.tar.xz\" -C \"%s\"", rootfs_dir, scratch, rootfs_dir);
    if (system(cmd) != 0) {
        flux_err("failed to extract rootfs.tar.xz");
        return FLUX_ERR_GENERAL;
    }

    // not when the same version is put back with -f: the copy would be of a half-applied or identical base
    if (strcmp(version, current) != 0 && save_current_base(rootfs_dir) != FLUX_ERR_NONE) {
        snprintf(cmd, sizeof(cmd), "rm -rf \"%s\"", scratch);
        system(cmd);
        return FLUX_ERR_GENERAL;
    }

    int boot_pending = 0;
    apply_manifest(rootfs_dir, &boot_pending);
    apply_initramfs(scratch, rootfs_dir, &boot_pending);

    snprintf(cmd, sizeof(cmd), "rm -rf \"%s\"", scratch);
    system(cmd);

    FILE *rf = fopen("/etc/kira-release", "w");
    if (rf) {
        fprintf(rf, "KIRA_BASE_VERSION=%s\n", version);
        fclose(rf);
    }

    flux_sys_update_done("base");
    flux_update_grub();

    flux_ok("kira-base updated to %s ('flux sys rollback base' brings %s back)", version, current);
    if (boot_pending) {
        flux_restart_needed("base");
        flux_warn("reboot required to apply the new init/runit binaries and initramfs");
    }

    return FLUX_ERR_NONE;
}

int flux_base_rollback(void) {
    char current[64] = "unknown", previous[64];
    read_base_version("/etc/kira-release", current, sizeof(current));
    if (read_base_version(FLUX_BASE_PREVIOUS "/etc/kira-release", previous, sizeof(previous)) != FLUX_ERR_NONE) {
        flux_err("no previous kira-base is kept on this system: 'flux sys upgrade base' keeps the one it replaces");
        return FLUX_ERR_NOT_FOUND;
    }

    flux_action("Going back from kira-base %s to %s", current, previous);
    if (flux_make_build_dir() != FLUX_ERR_NONE) return FLUX_ERR_GENERAL;
    const char *scratch = FLUX_BUILD_DIR "/base-rollback";
    if (system("rm -rf " FLUX_BUILD_DIR "/base-rollback && cp -a " FLUX_BASE_PREVIOUS " " FLUX_BUILD_DIR "/base-rollback") != 0) {
        flux_err("could not read the previous base");
        return FLUX_ERR_GENERAL;
    }
    if (save_current_base(scratch) != FLUX_ERR_NONE) return FLUX_ERR_GENERAL;

    int boot_pending = 0;
    apply_manifest(scratch, &boot_pending);
    system("rm -rf " FLUX_BUILD_DIR "/base-rollback");
    flux_update_grub();

    flux_ok("kira-base is %s again (the same command returns to %s)", previous, current);
    if (boot_pending) {
        flux_restart_needed("base");
        flux_warn("reboot required to finish");
    }
    return FLUX_ERR_NONE;
}
