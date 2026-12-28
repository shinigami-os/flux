#define _XOPEN_SOURCE 700

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../include/util.h"
#include "../include/parser.h"
#include "../include/alpine.h"
#include "../include/sha256.h"
#include "../include/history.h"
#include "../include/ui.h"
#include <time.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <pwd.h>
#include <signal.h>
#include <dirent.h>
#include <elf.h>
#include <limits.h>
#include <stdarg.h>

// --- Ctrl-C during a batch ----------------------------------------------------------------------------------------

static volatile sig_atomic_t g_stop = 0;
static int g_stop_ready = 0, g_stop_held = 0;
static struct sigaction g_old_int;

static void on_stop(int sig) {
    (void)sig;
    g_stop = 1;
}

void flux_stop_begin(void) {
    if (g_stop_ready) return;
    struct sigaction sa = {.sa_handler = on_stop};
    g_stop_ready = sigaction(SIGINT, &sa, &g_old_int) == 0;
    if (g_stop_ready && g_old_int.sa_handler == SIG_IGN) sigaction(SIGINT, &g_old_int, NULL); // started with it ignored
}

void flux_stop_end(void) {
    if (g_stop_ready) sigaction(SIGINT, &g_old_int, NULL);
    g_stop_ready = 0;
}

int flux_stopped(void) {
    sigset_t waiting;
    return g_stop || (sigpending(&waiting) == 0 && sigismember(&waiting, SIGINT) == 1);
}

static void mask_stop(int how) {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGINT);
    sigprocmask(how, &set, NULL);
}

void flux_stop_release(void) {
    g_stop_held = 0;
    mask_stop(SIG_UNBLOCK);
}

int flux_stop_hold(void) {
    if (!g_stop_ready) return 0;
    mask_stop(SIG_BLOCK);
    g_stop_held = 1;
    if (!g_stop) return 0;
    flux_stop_release();
    return 1;
}

int flux_system(const char *cmd) {
    if (!g_stop_ready) return system(cmd);
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        if (g_stop_held) signal(SIGINT, SIG_IGN); // a shell unblocks what it finds blocked, but keeps what is ignored
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    int status;
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR) return -1;
    return status;
}

void flux_usage_error(const char *usage){
    printf("usage: %s\n", usage);
}

void strip_newline(char *s) {
    size_t len = strlen(s);
    if (len > 0 && s[len - 1] == '\n')
        s[len - 1] = '\0';
}

char *trim_left(char *s) {
    while (*s == ' ' || *s == '\t') s++;
    return s;
}

void trim_right(char *s) {
    int len = (int)strlen(s) - 1;
    while (len >= 0 && (s[len] == ' ' || s[len] == '\t'))
        s[len--] = '\0';
}

int flux_load_config(flux_config_t *config) {
    FILE *f = fopen("/etc/flux/flux.conf", "r");
    if (!f) {
        flux_err("cannot open /etc/flux/flux.conf");
        return FLUX_ERR_GENERAL;
    }

    char line[512];
    while (fgets(line, sizeof(line), f)) {
        strip_newline(line);

        char *trimmed = trim_left(line);
        if (*trimmed == '\0' || *trimmed == '#') continue;

        char *eq = strchr(trimmed, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = trimmed;
        char *val = eq + 1;
        trim_right(key);
        val = trim_left(val);
        trim_right(val);

        if (strlen(key) == 0 || strlen(val) == 0) continue;

        if (strcmp(key, "local_repo_path") == 0) strncpy(config->local_repo_path, val, FLUX_MAX_PATH_LEN - 1);
        if (strcmp(key, "remote_repo_url") == 0) strncpy(config->remote_repo_url, val, FLUX_MAX_URL_LEN - 1);
        if (strcmp(key, "binary_cache_url") == 0) strncpy(config->binary_cache_url, val, FLUX_MAX_URL_LEN - 1); 
        if (strcmp(key, "default_build_flags")== 0) strncpy(config->default_build_flags,val, FLUX_MAX_CFLAGS_LEN - 1);
        if (strcmp(key, "flux_pub_path") == 0) strncpy(config->flux_pub_path, val, FLUX_MAX_PATH_LEN - 1);
        if (strcmp(key, "flux_secret_key_path") == 0) strncpy(config->flux_secret_key_path, val, FLUX_MAX_PATH_LEN - 1);
        if (strcmp(key, "cross_compile_prefix") == 0) strncpy(config->flux_cross_compile_prefix, val, FLUX_MAX_PATH_LEN - 1);
        if (strcmp(key, "cross_compile_sysroot") == 0) strncpy(config->flux_cross_compile_sysroot, val, FLUX_MAX_PATH_LEN - 1);
        if (strcmp(key, "cross_toolchain_path") == 0) strncpy(config->flux_cross_toolchain_path, val, FLUX_MAX_PATH_LEN - 1);
        if (strcmp(key, "cross_gcc_libpath") == 0) strncpy(config->flux_cross_gcc_libpath , val, FLUX_MAX_PATH_LEN - 1);
        if (strcmp(key, "package_target") == 0) strncpy(config->package_target, val, sizeof(config->package_target) - 1);
        if (strcmp(key, "alpine_mirror_url") == 0) strncpy(config->alpine_mirror_url, val, FLUX_MAX_URL_LEN - 1);
        if (strcmp(key, "alpine_branch") == 0) strncpy(config->alpine_branch, val, sizeof(config->alpine_branch) - 1);
    }

    fclose(f);

    if (config->alpine_mirror_url[0] == '\0')
        strncpy(config->alpine_mirror_url, "https://dl-cdn.alpinelinux.org/alpine", FLUX_MAX_URL_LEN - 1);
    if (config->alpine_branch[0] == '\0')
        strncpy(config->alpine_branch, "edge", sizeof(config->alpine_branch) - 1);

    return FLUX_ERR_NONE;
}


int flux_make_build_dir(void) {
    mkdir("/var/cache/flux", 0755);
    if (mkdir(FLUX_BUILD_DIR, 0700) != 0 && errno != EEXIST) {
        flux_err("can't create %s", FLUX_BUILD_DIR);
        return FLUX_ERR_GENERAL;
    }
    return FLUX_ERR_NONE;
}

int flux_read_command(const char *cmd, char *out, size_t outlen) {
    out[0] = '\0';
    FILE *f = popen(cmd, "r");
    if (!f) return FLUX_ERR_GENERAL;
    size_t n = fread(out, 1, outlen - 1, f);
    out[n] = '\0';
    strip_newline(out);
    return pclose(f) == 0 ? FLUX_ERR_NONE : FLUX_ERR_GENERAL;
}

// empty out on any failure (missing file, command failure) rather than a partial/stale read
// in-process (see sha256.c) - this used to shell out to sha256sum per file, which barely
// mattered for one package's own install but made flux_checksum_backfill and flux_diff
// (every file of every installed package) take minutes on a real system
static void sha256_of_file(const char *path, char *out, size_t outlen) {
    flux_sha256_file(path, out, outlen);
}

// the files the last flux_protect_conffiles kept: flux_db_register records the shipped copy's
// hash for them (the .apk-new), not the admin's, or the next upgrade would take the kept edit for
// an untouched file and overwrite it without a word
#define FLUX_MAX_KEPT_CONFFILES 64
static char g_kept_conffiles[FLUX_MAX_KEPT_CONFFILES][FLUX_MAX_PATH_LEN];
static int g_kept_conffile_count = 0;

static int is_kept_conffile(const char *path) {
    for (int i = 0; i < g_kept_conffile_count; i++)
        if (strcmp(g_kept_conffiles[i], path) == 0) return 1;
    return 0;
}

int flux_protect_conffiles(const char *pkg, const char *destdir, const char **paths, int path_count,
                            char protected_out[][FLUX_MAX_PATH_LEN], int max_protected, int *protected_count) {
    *protected_count = 0;
    g_kept_conffile_count = 0;
    if (!flux_db_is_installed(pkg)) return FLUX_ERR_NONE; // fresh install: nothing was ever shipped to protect

    char old_files_path[FLUX_MAX_PATH_LEN + 8], old_sums_path[FLUX_MAX_PATH_LEN + 16];
    snprintf(old_files_path, sizeof(old_files_path), "/var/lib/flux/installed/%s/files", pkg);
    snprintf(old_sums_path, sizeof(old_sums_path), "/var/lib/flux/installed/%s/checksums", pkg);

    FILE *ff = fopen(old_files_path, "r");
    FILE *sf = fopen(old_sums_path, "r");
    if (!ff || !sf) { // no recorded checksums (package predates this feature) - nothing to compare against
        if (ff) fclose(ff);
        if (sf) fclose(sf);
        return FLUX_ERR_NONE;
    }

    char fline[FLUX_MAX_PATH_LEN], sline[80];
    while (fgets(fline, sizeof(fline), ff) && fgets(sline, sizeof(sline), sf)) {
        strip_newline(fline);
        strip_newline(sline);
        if (fline[0] == '\0') continue;
        if (strncmp(fline, "/etc/", 5) != 0) continue; // only config is the admin's to keep, a stale /usr file just breaks the package

        int idx = -1;
        for (int i = 0; i < path_count; i++)
            if (strcmp(paths[i], fline) == 0) { idx = i; break; }
        if (idx < 0) continue; // not part of this install (file dropped in the new version, etc.)

        char live_hash[72];
        sha256_of_file(fline, live_hash, sizeof(live_hash));
        if (live_hash[0] == '\0' || strcmp(live_hash, sline) == 0) continue; // gone, or untouched since we shipped it

        char staged_path[FLUX_MAX_PATH_LEN * 2];
        snprintf(staged_path, sizeof(staged_path), "%s%s", destdir, fline);
        char staged_hash[72];
        sha256_of_file(staged_path, staged_hash, sizeof(staged_hash));
        if (staged_hash[0] == '\0' || strcmp(staged_hash, live_hash) == 0) continue; // already matches, nothing to do

        char new_path[FLUX_MAX_PATH_LEN * 2 + 8];
        snprintf(new_path, sizeof(new_path), "%s.apk-new", staged_path);
        if (rename(staged_path, new_path) == 0 && *protected_count < max_protected) {
            strncpy(protected_out[*protected_count], fline, FLUX_MAX_PATH_LEN - 1);
            (*protected_count)++;
            if (g_kept_conffile_count < FLUX_MAX_KEPT_CONFFILES)
                strncpy(g_kept_conffiles[g_kept_conffile_count++], fline, FLUX_MAX_PATH_LEN - 1);
        }
    }
    fclose(ff);
    fclose(sf);
    return FLUX_ERR_NONE;
}

// reads pkg's own recorded `files` list into *paths (heap, caller frees), returns the count
static int read_installed_files(const char *pkg, char (**paths)[FLUX_MAX_PATH_LEN]) {
    char files_path[FLUX_MAX_PATH_LEN + 8];
    snprintf(files_path, sizeof(files_path), "/var/lib/flux/installed/%s/files", pkg);
    FILE *f = fopen(files_path, "r");
    if (!f) { *paths = NULL; return 0; }

    *paths = malloc((size_t)FLUX_MAX_INSTALLED_FILES * FLUX_MAX_PATH_LEN);
    if (!*paths) { fclose(f); return 0; }

    int count = 0;
    char line[FLUX_MAX_PATH_LEN];
    while (count < FLUX_MAX_INSTALLED_FILES && fgets(line, sizeof(line), f)) {
        strip_newline(line);
        if (line[0] == '\0') continue;
        strncpy((*paths)[count], line, FLUX_MAX_PATH_LEN - 1);
        count++;
    }
    fclose(f);
    return count;
}

int flux_backfill_checksums(int *backfilled_count) {
    *backfilled_count = 0;
    char names[FLUX_MAX_INSTALL_QUEUE][FLUX_MAX_NAME_LEN];
    int n = 0;
    flux_db_list_installed(names, FLUX_MAX_INSTALL_QUEUE, &n);

    for (int i = 0; i < n; i++) {
        char (*paths)[FLUX_MAX_PATH_LEN] = NULL;
        int path_count = read_installed_files(names[i], &paths);
        if (path_count == 0) { free(paths); continue; } // meta-package, or files list missing entirely

        char sums_path[FLUX_MAX_PATH_LEN + 16];
        snprintf(sums_path, sizeof(sums_path), "/var/lib/flux/installed/%s/checksums", names[i]);

        int sum_lines = 0;
        FILE *sf = fopen(sums_path, "r");
        if (sf) {
            char sline[80];
            while (fgets(sline, sizeof(sline), sf)) sum_lines++;
            fclose(sf);
        }
        if (sum_lines >= path_count) { free(paths); continue; } // already fully covered

        FILE *out = fopen(sums_path, "w");
        if (out) {
            for (int j = 0; j < path_count; j++) {
                char hash[72];
                sha256_of_file(paths[j], hash, sizeof(hash));
                fprintf(out, "%s\n", hash);
            }
            fclose(out);
            (*backfilled_count)++;
        }
        free(paths);
    }
    return FLUX_ERR_NONE;
}

int flux_diff_modified_files(flux_modified_file_t *out, int max, int *count) {
    *count = 0;
    char names[FLUX_MAX_INSTALL_QUEUE][FLUX_MAX_NAME_LEN];
    int n = 0;
    flux_db_list_installed(names, FLUX_MAX_INSTALL_QUEUE, &n);

    for (int i = 0; i < n && *count < max; i++) {
        char files_path[FLUX_MAX_PATH_LEN + 8], sums_path[FLUX_MAX_PATH_LEN + 16];
        snprintf(files_path, sizeof(files_path), "/var/lib/flux/installed/%s/files", names[i]);
        snprintf(sums_path, sizeof(sums_path), "/var/lib/flux/installed/%s/checksums", names[i]);

        FILE *ff = fopen(files_path, "r");
        FILE *sf = fopen(sums_path, "r");
        if (!ff || !sf) { // no baseline recorded yet - nothing to compare against
            if (ff) fclose(ff);
            if (sf) fclose(sf);
            continue;
        }

        char fline[FLUX_MAX_PATH_LEN], sline[80];
        while (*count < max && fgets(fline, sizeof(fline), ff) && fgets(sline, sizeof(sline), sf)) {
            strip_newline(fline);
            strip_newline(sline);
            if (fline[0] == '\0') continue;

            char live_hash[72];
            sha256_of_file(fline, live_hash, sizeof(live_hash));
            if (live_hash[0] == '\0' || strcmp(live_hash, sline) == 0) continue; // gone, or untouched

            strncpy(out[*count].pkg, names[i], FLUX_MAX_NAME_LEN - 1);
            strncpy(out[*count].path, fline, FLUX_MAX_PATH_LEN - 1);
            (*count)++;
        }
        fclose(ff);
        fclose(sf);
    }
    return FLUX_ERR_NONE;
}

// Alpine rebuilds these indexes from its packages' triggers, which only fire for the package that carries them,
// at its own install: without this, files added by any later package are never indexed. `cache` also rebuilds an
// index that was never made, on a system installed before this existed
static struct {
    const char *prefix;
    const char *cache;
    const char *cmd;
    int dirty;
} g_triggers[] = {
    {"/usr/share/glib-2.0/schemas/", "/usr/share/glib-2.0/schemas/gschemas.compiled",
     "glib-compile-schemas /usr/share/glib-2.0/schemas", 0},
    {"/usr/lib/gio/modules/", "/usr/lib/gio/modules/giomodule.cache", "gio-querymodules /usr/lib/gio/modules", 0},
    {"/usr/share/mime/packages/", "/usr/share/mime/mime.cache", "update-mime-database /usr/share/mime", 0},
    {"/usr/share/applications/", "/usr/share/applications/mimeinfo.cache",
     "update-desktop-database -q /usr/share/applications", 0},
    {"/usr/share/icons/", "/usr/share/icons/hicolor/icon-theme.cache",
     "command -v gtk-update-icon-cache && for d in /usr/share/icons/*/; do "
     "[ ! -f \"$d/index.theme\" ] || gtk-update-icon-cache -q -t -f \"$d\"; done", 0},
    {"/usr/share/fonts/", NULL, "fc-cache -f", 0},
};

#define TRIGGER_COUNT (sizeof(g_triggers) / sizeof(g_triggers[0]))

static void note_changed_path(const char *path) {
    for (size_t i = 0; i < TRIGGER_COUNT; i++)
        if (strncmp(path, g_triggers[i].prefix, strlen(g_triggers[i].prefix)) == 0) g_triggers[i].dirty = 1;
}

void flux_run_triggers(void) {
    for (size_t i = 0; i < TRIGGER_COUNT; i++) {
        struct stat st;
        int missing = g_triggers[i].cache && stat(g_triggers[i].prefix, &st) == 0 && stat(g_triggers[i].cache, &st) != 0;
        if (!g_triggers[i].dirty && !missing) continue;
        g_triggers[i].dirty = 0;
        char cmd[512];
        // the tool may simply not be installed: nothing then reads the index either
        snprintf(cmd, sizeof(cmd), "{ %s; } >/dev/null 2>&1", g_triggers[i].cmd);
        flux_system(cmd);
    }
}

static int write_info(const flux_pkg_info_t *info) {
    char path[FLUX_MAX_PATH_LEN + 8];
    snprintf(path, sizeof(path), "/var/lib/flux/installed/%s/info", info->name);
    FILE *f = fopen(path, "w");
    if (!f) return FLUX_ERR_GENERAL;
    fprintf(f, "name = %s\n", info->name);
    fprintf(f, "version = %s\n", info->version);
    fprintf(f, "install_date = %s\n", info->install_date);
    fprintf(f, "auto_installed = %d\n", info->auto_installed);
    fprintf(f, "source = %s\n", info->source);
    if (info->git_commit[0] != '\0')
        fprintf(f, "git_commit = %s\n", info->git_commit);
    if (info->built_with[0] != '\0')
        fprintf(f, "built_with = %s\n", info->built_with);
    fclose(f);
    return FLUX_ERR_NONE;
}

// --- files a new version no longer ships -------------------------------------------------------------------------
// Qt's libraries and private headers are named after each version, so every upgrade left the old ones behind, and a build
// tree could still link them. A library only goes while its soname is still provided: what was built against a soname the
// new version dropped (a compositor built from source, say) keeps starting.

typedef struct {
    char path[FLUX_MAX_PATH_LEN];
    dev_t dev;
    ino_t ino;
    int keep;
} stale_t;

typedef struct {
    stale_t *items;
    int count, cap;
} stale_list_t;

static const char *base_name(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static void dir_name(const char *path, char *out, size_t outlen) {
    snprintf(out, outlen, "%.*s", (int)(base_name(path) - path - 1), path);
}

// "libfoo.so" or "libfoo.so.6.2": a shared library, by its name
static int is_library_name(const char *name) {
    for (const char *so = strstr(name, ".so"); so; so = strstr(so + 1, ".so"))
        if (so[3] == '\0' || so[3] == '.') return 1;
    return 0;
}

// the DT_SONAME of a 64-bit ELF shared object, "" for anything else
static void elf_soname(const char *path, char *out, size_t outlen) {
    out[0] = '\0';
    FILE *f = fopen(path, "rb");
    if (!f) return;

    Elf64_Ehdr eh;
    Elf64_Shdr dyn, str;
    if (fread(&eh, sizeof(eh), 1, f) != 1 || memcmp(eh.e_ident, ELFMAG, SELFMAG) != 0 || eh.e_ident[EI_CLASS] != ELFCLASS64) {
        fclose(f);
        return;
    }
    for (int i = 0; i < eh.e_shnum; i++) {
        if (fseek(f, (long)(eh.e_shoff + (Elf64_Off)i * eh.e_shentsize), SEEK_SET) != 0 || fread(&dyn, sizeof(dyn), 1, f) != 1) break;
        if (dyn.sh_type != SHT_DYNAMIC) continue;
        if (fseek(f, (long)(eh.e_shoff + (Elf64_Off)dyn.sh_link * eh.e_shentsize), SEEK_SET) != 0 || fread(&str, sizeof(str), 1, f) != 1) break;
        for (Elf64_Xword n = 0; n < dyn.sh_size / sizeof(Elf64_Dyn); n++) {
            Elf64_Dyn d;
            if (fseek(f, (long)(dyn.sh_offset + n * sizeof(d)), SEEK_SET) != 0 || fread(&d, sizeof(d), 1, f) != 1 || d.d_tag == DT_NULL) break;
            if (d.d_tag != DT_SONAME) continue;
            if (fseek(f, (long)(str.sh_offset + d.d_un.d_val), SEEK_SET) != 0 || !fgets(out, (int)outlen, f)) out[0] = '\0';
            break;
        }
        break;
    }
    fclose(f);
}

static int compare_paths(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static int ships(const char **sorted, int count, const char *path) {
    return bsearch(&path, sorted, count, sizeof(*sorted), compare_paths) != NULL;
}

static int compare_stale(const void *a, const void *b) {
    return strcmp(base_name(((const stale_t *)a)->path), base_name(((const stale_t *)b)->path));
}

static void add_stale(stale_list_t *list, const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0 || (!S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode))) return;
    if (list->count == list->cap) {
        int cap = list->cap ? list->cap * 2 : 64;
        stale_t *grown = realloc(list->items, (size_t)cap * sizeof(*grown));
        if (!grown) return;
        list->items = grown;
        list->cap = cap;
    }
    stale_t *s = &list->items[list->count++];
    snprintf(s->path, sizeof(s->path), "%s", path);
    s->dev = st.st_dev;
    s->ino = st.st_ino;
    s->keep = 0;
}

// older copies of the new libraries that no record lists any more: same folder, same soname, version in the name
static void add_orphan_libraries(stale_list_t *list, const char **sorted, int count) {
    for (int i = 0; i < count; i++) {
        struct stat st;
        char soname[256], dir[FLUX_MAX_PATH_LEN], prefix[260];
        if (!is_library_name(base_name(sorted[i])) || lstat(sorted[i], &st) != 0 || !S_ISREG(st.st_mode)) continue;
        elf_soname(sorted[i], soname, sizeof(soname));
        if (soname[0] == '\0') continue;
        dir_name(sorted[i], dir, sizeof(dir));
        snprintf(prefix, sizeof(prefix), "%s.", soname);

        DIR *d = opendir(dir);
        if (!d) continue;
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (strncmp(e->d_name, prefix, strlen(prefix)) != 0) continue;
            char path[FLUX_MAX_PATH_LEN * 2], other[256];
            snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
            if (strlen(path) >= FLUX_MAX_PATH_LEN || ships(sorted, count, path)) continue;
            elf_soname(path, other, sizeof(other));
            if (strcmp(other, soname) == 0) add_stale(list, path);
        }
        closedir(d);
    }
}

// whether this candidate must stay whatever the package records say
static int must_keep(const stale_t *s, const char **sorted, int count) {
    if (strncmp(s->path, "/usr/", 5) != 0 && strncmp(s->path, "/lib/", 5) != 0 &&
        strncmp(s->path, "/bin/", 5) != 0 && strncmp(s->path, "/sbin/", 6) != 0) return 1;
    if (strncmp(s->path, "/usr/local/", 11) == 0) return 1;

    // never through a symlinked folder: it may lead anywhere, a developer's checkout included
    char dir[FLUX_MAX_PATH_LEN], real[PATH_MAX];
    dir_name(s->path, dir, sizeof(dir));
    if (!realpath(dir, real) || strcmp(real, dir) != 0) return 1;

    // library symlinks are only dropped once they point nowhere, after the rest
    struct stat st;
    if (!is_library_name(base_name(s->path)) || lstat(s->path, &st) != 0 || S_ISLNK(st.st_mode)) return 0;

    char soname[256], provided[FLUX_MAX_PATH_LEN * 2];
    elf_soname(s->path, soname, sizeof(soname));
    if (soname[0] == '\0') return 1;
    snprintf(provided, sizeof(provided), "%s/%s", dir, soname);
    if (!ships(sorted, count, provided)) return 1;
    return realpath(provided, real) != NULL && strcmp(real, s->path) == 0;
}

static void keep_owned_by_others(stale_list_t *list, const char *pkg) {
    DIR *d = opendir("/var/lib/flux/installed");
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.' || strcmp(e->d_name, pkg) == 0) continue;
        char files_path[FLUX_MAX_PATH_LEN + 8], line[FLUX_MAX_PATH_LEN];
        snprintf(files_path, sizeof(files_path), "/var/lib/flux/installed/%.200s/files", e->d_name);
        FILE *f = fopen(files_path, "r");
        if (!f) continue;
        while (fgets(line, sizeof(line), f)) {
            strip_newline(line);
            stale_t key;
            snprintf(key.path, sizeof(key.path), "%s", line);
            stale_t *hit = bsearch(&key, list->items, list->count, sizeof(key), compare_stale);
            if (!hit) continue;
            // every candidate of that name: the same file may be recorded under another folder's path
            while (hit > list->items && compare_stale(hit - 1, &key) == 0) hit--;
            struct stat st;
            int exists = (lstat(line, &st) == 0);
            for (; hit < list->items + list->count && compare_stale(hit, &key) == 0; hit++)
                if (strcmp(hit->path, line) == 0 || (exists && st.st_dev == hit->dev && st.st_ino == hit->ino)) hit->keep = 1;
        }
        fclose(f);
    }
    closedir(d);
}

static void remove_empty_parents(const char *path) {
    char dir[FLUX_MAX_PATH_LEN];
    dir_name(path, dir, sizeof(dir));
    // never the top two levels (/usr/lib, /usr/share)
    while (strchr(dir + 1, '/') && strchr(strchr(dir + 1, '/') + 1, '/') && rmdir(dir) == 0) {
        char up[FLUX_MAX_PATH_LEN];
        dir_name(dir, up, sizeof(up));
        snprintf(dir, sizeof(dir), "%s", up);
    }
}

static int remove_stale(stale_t *s) {
    if (s->keep || unlink(s->path) != 0) return 0;
    note_changed_path(s->path);
    remove_empty_parents(s->path);
    return 1;
}

// run between the copy of a new version and its record: `files` is what it ships, the old record is still on disk
static void remove_stale_files(const char *pkg, const char **files, int file_count) {
    char old_path[FLUX_MAX_PATH_LEN + 8];
    snprintf(old_path, sizeof(old_path), "/var/lib/flux/installed/%s/files", pkg);
    FILE *old = fopen(old_path, "r");
    if (!old) return; // a first install

    const char **sorted = malloc((size_t)file_count * sizeof(*sorted));
    ino_t *inodes = malloc((size_t)file_count * sizeof(*inodes));
    dev_t *devices = malloc((size_t)file_count * sizeof(*devices));
    stale_list_t list = {0};
    if (sorted && inodes && devices) {
        memcpy(sorted, files, (size_t)file_count * sizeof(*sorted));
        qsort(sorted, file_count, sizeof(*sorted), compare_paths);

        char line[FLUX_MAX_PATH_LEN];
        while (fgets(line, sizeof(line), old)) {
            strip_newline(line);
            if (line[0] == '/' && !ships(sorted, file_count, line)) add_stale(&list, line);
        }
        add_orphan_libraries(&list, sorted, file_count);

        for (int i = 0; i < file_count; i++) {
            struct stat st;
            int ok = (lstat(sorted[i], &st) == 0);
            inodes[i] = ok ? st.st_ino : 0;
            devices[i] = ok ? st.st_dev : 0;
        }
        for (int i = 0; i < list.count; i++) {
            stale_t *s = &list.items[i];
            for (int j = 0; j < file_count && !s->keep; j++)
                if (s->ino == inodes[j] && s->dev == devices[j]) s->keep = 1; // a new file under another path
            if (!s->keep) s->keep = must_keep(s, sorted, file_count);
        }
        if (list.count > 0) {
            qsort(list.items, list.count, sizeof(*list.items), compare_stale);
            keep_owned_by_others(&list, pkg);
        }

        int removed = 0;
        for (int pass = 0; pass < 2; pass++) {
            for (int i = 0; i < list.count; i++) {
                stale_t *s = &list.items[i];
                struct stat st, target;
                if (lstat(s->path, &st) != 0) continue;
                int library_link = S_ISLNK(st.st_mode) && is_library_name(base_name(s->path));
                if (library_link != pass) continue;
                if (library_link && stat(s->path, &target) == 0) continue;
                removed += remove_stale(s);
            }
        }
        if (removed > 0) flux_step("removed %d file(s) the new version no longer ships", removed);
    }
    free(list.items);
    free(sorted);
    free(inodes);
    free(devices);
    fclose(old);
}

int flux_db_register(const flux_pkg_info_t *info, const char **files, int file_count) {
    char dir[FLUX_MAX_PATH_LEN];
    snprintf(dir, sizeof(dir), "/var/lib/flux/installed/%s", info->name);

    mkdir("/var/lib/flux", 0755);
    mkdir("/var/lib/flux/installed", 0755);
    if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
        flux_err("failed to create package db entry for %s", info->name);
        return FLUX_ERR_GENERAL;
    }

    if (write_info(info) != FLUX_ERR_NONE) return FLUX_ERR_GENERAL;
    flux_history_after(info->name, info->version);

    // (a truncated list would make files still shipped look gone)
    if (files && file_count > 0 && file_count < FLUX_MAX_INSTALLED_FILES) remove_stale_files(info->name, files, file_count);

    char files_path[FLUX_MAX_PATH_LEN + 8];
    snprintf(files_path, sizeof(files_path), "%s/files", dir);
    FILE *f = fopen(files_path, "w");
    if (!f) return FLUX_ERR_GENERAL;
    for (int i = 0; i < file_count; i++) {
        fprintf(f, "%s\n", files[i]);
        note_changed_path(files[i]);
    }
    fclose(f);

    // one sha256 per line, same order as files above - read from the real path, which by now
    // (every caller registers after its own copy-to-root) holds exactly what got installed.
    // compared against on the next upgrade to tell a local edit apart from an untouched file -
    // see flux_protect_conffiles. A conffile that was kept holds the admin's edit, so what this
    // version shipped is its .apk-new
    char sums_path[FLUX_MAX_PATH_LEN + 16];
    snprintf(sums_path, sizeof(sums_path), "%s/checksums", dir);
    f = fopen(sums_path, "w");
    if (!f) return FLUX_ERR_GENERAL;
    for (int i = 0; i < file_count; i++) {
        char hash[72];
        if (is_kept_conffile(files[i])) {
            char shipped[FLUX_MAX_PATH_LEN + 16];
            snprintf(shipped, sizeof(shipped), "%s.apk-new", files[i]);
            sha256_of_file(shipped, hash, sizeof(hash));
        } else {
            sha256_of_file(files[i], hash, sizeof(hash));
        }
        fprintf(f, "%s\n", hash);
    }
    fclose(f);
    g_kept_conffile_count = 0;

    return FLUX_ERR_NONE;
}

// the info file, not the directory: older removals left the directory behind
int flux_db_is_installed(const char *name) {
    char path[FLUX_MAX_PATH_LEN];
    snprintf(path, sizeof(path), "/var/lib/flux/installed/%s/info", name);
    struct stat st;
    return stat(path, &st) == 0;
}

int flux_db_remove(const char *name) {
    char dir[FLUX_MAX_PATH_LEN];
    char info_path[FLUX_MAX_PATH_LEN + 8];
    char files_path[FLUX_MAX_PATH_LEN + 8];

    snprintf(dir, sizeof(dir), "/var/lib/flux/installed/%s", name);
    snprintf(info_path, sizeof(info_path), "/var/lib/flux/installed/%s/info", name);
    snprintf(files_path, sizeof(files_path), "/var/lib/flux/installed/%s/files", name);
    flux_history_before(name, NULL, 0);

    // gcc and libgcc both ship usr/lib/libgcc_s.so: removing one must not take it from the other
    stale_list_t list = {0};
    FILE *f = fopen(files_path, "r");
    if (f) {
        char line[FLUX_MAX_PATH_LEN];
        while (fgets(line, sizeof(line), f)) {
            strip_newline(line);
            if (line[0] == '/') add_stale(&list, line);
        }
        fclose(f);
    }
    if (list.count > 0) {
        qsort(list.items, list.count, sizeof(*list.items), compare_stale);
        keep_owned_by_others(&list, name);
    }
    for (int i = 0; i < list.count; i++)
        if (!list.items[i].keep && unlink(list.items[i].path) == 0) note_changed_path(list.items[i].path);
    free(list.items);

    char sums_path[FLUX_MAX_PATH_LEN + 16];
    snprintf(sums_path, sizeof(sums_path), "%s/checksums", dir);

    remove(info_path);
    remove(files_path);
    remove(sums_path);
    rmdir(dir);
    flux_history_after(name, "-");
    return FLUX_ERR_NONE;
}


int flux_native_target(char *out, size_t outlen) {
    FILE *f = popen("gcc -dumpmachine 2>/dev/null", "r");
    if (!f) return FLUX_ERR_GENERAL;
    if (fgets(out, outlen, f) == NULL) {
        pclose(f);
        return FLUX_ERR_GENERAL;
    }
    pclose(f);
    strip_newline(out);
    trim_right(out);
    if (out[0] == '\0') return FLUX_ERR_GENERAL;
    return FLUX_ERR_NONE;
}

int flux_is_archive_name(const char *name) {
    static const char *exts[] = {
        ".tar.gz", ".tgz", ".tar.xz", ".txz", ".tar.bz2", ".tbz2",
        ".tar.zst", ".tzst", ".tar", ".zip", NULL
    };
    size_t len = strlen(name);
    for (int i = 0; exts[i]; i++) {
        size_t elen = strlen(exts[i]);
        if (len > elen && strcmp(name + len - elen, exts[i]) == 0) return 1;
    }
    return 0;
}

static int flux_is_zip_name(const char *name) {
    size_t len = strlen(name);
    return len > 4 && strcmp(name + len - 4, ".zip") == 0;
}

// single-file sources (e.g. a bare .ttf) aren't archives, so they're just copied into dest under their original name instead of extracted
int flux_extract_source(const char *fetched_path, const char *dest) {
    char cmd[896];
    if (!flux_is_archive_name(fetched_path)) {
        const char *base = strrchr(fetched_path, '/');
        base = base ? base + 1 : fetched_path;
        snprintf(cmd, sizeof(cmd), "rm -rf \"%s\" && mkdir -p \"%s\" && cp \"%s\" \"%s/%s\"",
                 dest, dest, fetched_path, dest, base);
        return flux_system(cmd);
    }
    if (flux_is_zip_name(fetched_path)) {
        // unzip has no --strip-components equivalent, so extract to a scratch dir and move the top-level directory's contents up into dest
        snprintf(cmd, sizeof(cmd),
            "rm -rf \"%s\" \"" FLUX_BUILD_DIR "/zip_extract\" && mkdir -p \"" FLUX_BUILD_DIR "/zip_extract\" \"%s\""
            " && unzip -q \"%s\" -d \"" FLUX_BUILD_DIR "/zip_extract\""
            " && mv " FLUX_BUILD_DIR "/zip_extract/*/* \"%s\"/ 2>/dev/null"
            "; mv " FLUX_BUILD_DIR "/zip_extract/*/.[!.]* \"%s\"/ 2>/dev/null"
            "; rm -rf \"" FLUX_BUILD_DIR "/zip_extract\"",
            dest, dest, fetched_path, dest, dest);
        return flux_system(cmd);
    }
    snprintf(cmd, sizeof(cmd), "rm -rf \"%s\" && mkdir -p \"%s\" && tar -xf \"%s\" -C \"%s\" --strip-components=1",
             dest, dest, fetched_path, dest);
    return flux_system(cmd);
}

int flux_cache_key(const char *name, const char *version, const char *cflags, const char *target, char *out, size_t outlen) {
    // hash cflags alone for native builds to preserve existing cache keys; append |target only for cross builds
    char input[FLUX_MAX_CFLAGS_LEN + FLUX_MAX_STAMP_LEN + 64];
    if (target && target[0] != '\0')
        snprintf(input, sizeof(input), "%s|%s", cflags, target);
    else
        snprintf(input, sizeof(input), "%s", cflags);
    char full_hash[65];
    flux_sha256_string(input, full_hash, sizeof(full_hash));
    if (full_hash[0] == '\0') return FLUX_ERR_GENERAL;

    char hash[8];
    snprintf(hash, sizeof(hash), "%.6s", full_hash);

    snprintf(out, outlen, "%s_%s-%s", name, version, hash);
    return FLUX_ERR_NONE;
}

int flux_cache_lookup_local(const char *key, char *path_out, size_t path_outlen) {
    snprintf(path_out, path_outlen, "/var/cache/flux/%s.tar.zst", key);
    struct stat st;
    if (stat(path_out, &st) == 0) return FLUX_ERR_NONE;
    return FLUX_ERR_NOT_FOUND;
}

int flux_cache_url(const char *key, char *out, size_t outlen) {
    flux_config_t config;
    memset(&config, 0, sizeof(config));
    if (flux_load_config(&config) != FLUX_ERR_NONE || config.binary_cache_url[0] == '\0') return FLUX_ERR_NOT_FOUND;
    snprintf(out, outlen, "%s/packages/%s.tar.zst", config.binary_cache_url, key);
    return FLUX_ERR_NONE;
}

int flux_cache_has(const char *key, long *size) {
    char path[FLUX_MAX_PATH_LEN], url[FLUX_MAX_URL_LEN];
    *size = 0;
    if (flux_cache_lookup_local(key, path, sizeof(path)) == FLUX_ERR_NONE) return 1;
    if (flux_cache_url(key, url, sizeof(url)) != FLUX_ERR_NONE) return 0;

    // this runs once per from-source package during collection, all in quick succession - a bare,
    // un-retried HEAD request treats one transient hiccup as a hard cache miss, which then pulls in
    // that package's whole build-dep chain even though the later real install finds the cache fine
    // (35, 52, 56: a connection that was cut, which --retry leaves out)
    char cmd[FLUX_MAX_URL_LEN + 256], length[32];
    snprintf(cmd, sizeof(cmd),
             "for n in 1 2 3; do curl -sL -o /dev/null -f --head --retry 3 --retry-delay 1 --connect-timeout 5 "
             "-w '%%header{content-length}' \"%s\"; r=$?; case $r in 35|52|56) sleep 1;; *) break;; esac; done; exit $r", url);
    if (flux_read_command(cmd, length, sizeof(length)) != FLUX_ERR_NONE) return 0;
    *size = strtol(length, NULL, 10);
    return 1;
}

int flux_cache_lookup(const char *key, char *path_out, size_t path_outlen) {
    if (flux_cache_lookup_local(key, path_out, path_outlen) == FLUX_ERR_NONE) return FLUX_ERR_NONE;
    long size;
    char url[FLUX_MAX_URL_LEN];
    if (!flux_cache_has(key, &size) || flux_cache_url(key, url, sizeof(url)) != FLUX_ERR_NONE) return FLUX_ERR_NOT_FOUND;

    flux_step("remote cache hit, downloading...");
    mkdir("/var/cache/flux", 0755);
    flux_download_item_t items[2];
    flux_cache_items(key, url, size, items);
    if (flux_download_batch(items, 2) == FLUX_ERR_NONE) return FLUX_ERR_NONE;
    remove(items[0].dest);
    remove(items[1].dest);
    return FLUX_ERR_NOT_FOUND;
}

// the archive and its signature, the only two files of a cached package
void flux_cache_items(const char *key, const char *url, long size, flux_download_item_t items[2]) {
    memset(items, 0, 2 * sizeof(*items));
    snprintf(items[0].url, sizeof(items[0].url), "%s", url);
    snprintf(items[0].dest, sizeof(items[0].dest), "/var/cache/flux/%s.tar.zst", key);
    items[0].known_size = size;
    snprintf(items[1].url, sizeof(items[1].url), "%s.minisig", url);
    snprintf(items[1].dest, sizeof(items[1].dest), "%s.minisig", items[0].dest);
    items[1].known_size = 300; // a signature is about that long, close enough for the progress
}

// Neither debug symbols nor static archives are ever needed on an installed
// system - only while building or linking other software from source - so
// every from-source package pays for them permanently for no runtime benefit.
// --strip-unneeded is the safe choice: it drops debug info and local symbols
// but keeps the dynamic symbol table, so nothing else linking against these
// binaries/libraries at build time or runtime is affected.
static void flux_strip_and_prune(const char *destdir) {
    char cmd[FLUX_MAX_PATH_LEN + 128];

    snprintf(cmd, sizeof(cmd),
        "find \"%s\" -type f \\( -perm -u+x -o -name '*.so*' \\) "
        "-exec strip --strip-unneeded {} + 2>/dev/null", destdir);
    flux_system(cmd);

    snprintf(cmd, sizeof(cmd), "find \"%s\" -type f -name '*.a' -delete", destdir);
    flux_system(cmd);
}

int flux_cache_store(const char *key, const char *destdir, const char *secret_key_path) {
    char archive[FLUX_MAX_PATH_LEN];
    snprintf(archive, sizeof(archive), "/var/cache/flux/%s.tar.zst", key);

    flux_system("mkdir -p /var/cache/flux");
    flux_strip_and_prune(destdir);

    char cmd[1024];
    snprintf(cmd, sizeof(cmd), "tar -C \"%s\" -cf - . | zstd -o \"%s\"", destdir, archive);
    if (flux_system(cmd) != 0) {
        flux_err("failed to create cache archive");
        return FLUX_ERR_CACHE;
    }

    // no signing key on this machine: leave the raw archive for manual transfer/signing elsewhere
    if (access(secret_key_path, R_OK) != 0) {
        flux_ok("cached locally (unsigned, no signing key on this machine): %s", archive);
        return FLUX_ERR_NONE;
    }

    snprintf(cmd, sizeof(cmd), "minisign -Sm \"%s\" -s \"%s\" -W", archive, secret_key_path);
    if (flux_system(cmd) != 0) {
        flux_err("failed to sign cache archive");
        return FLUX_ERR_CACHE;
    }

    // give ownership back to the calling user if running under sudo
    const char *sudo_user = getenv("SUDO_USER");
    if (sudo_user && strlen(sudo_user) > 0) {
        char chown_cmd[FLUX_MAX_PATH_LEN + 512];
        snprintf(chown_cmd, sizeof(chown_cmd), "chown %s:%s \"%s\" \"%s.minisig\"", sudo_user, sudo_user, archive, archive);
        flux_system(chown_cmd);
    }

    flux_ok("cached: %s", archive);
    return FLUX_ERR_NONE;
}

int flux_cache_verify(const char *path, const char *pub_path) {
    char cmd[1024];
    snprintf(cmd, sizeof(cmd), "minisign -Vm \"%s\" -p \"%s\"", path, pub_path);
    if (flux_system(cmd) != 0) {
        flux_err("cache signature verification failed");
        return FLUX_ERR_CACHE;
    }
    return FLUX_ERR_NONE;
}

int flux_db_read_info(const char *name, flux_pkg_info_t *info) {
    char path[FLUX_MAX_PATH_LEN + 8];
    snprintf(path, sizeof(path), "/var/lib/flux/installed/%s/info", name);

    FILE *f = fopen(path, "r");
    if (!f) return FLUX_ERR_NOT_FOUND;

    memset(info, 0, sizeof(*info));
    char line[FLUX_MAX_STAMP_LEN + 32];
    while (fgets(line, sizeof(line), f)) {
        strip_newline(line);
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = line;
        char *val = eq + 1;
        trim_right(key);
        val = trim_left(val);

        if (strcmp(key, "built_with") == 0) strncpy(info->built_with, val, sizeof(info->built_with) - 1);
        if (strcmp(key, "name") == 0) strncpy(info->name, val, FLUX_MAX_NAME_LEN - 1);
        if (strcmp(key, "version") == 0) strncpy(info->version, val, FLUX_MAX_VERSION_LEN - 1);
        if (strcmp(key, "install_date") == 0) strncpy(info->install_date, val, sizeof(info->install_date) - 1);
        if (strcmp(key, "auto_installed") == 0) info->auto_installed = atoi(val);
        if (strcmp(key, "source") == 0) strncpy(info->source, val, sizeof(info->source) - 1);
        if (strcmp(key, "git_commit") == 0) strncpy(info->git_commit, val, sizeof(info->git_commit) - 1);
    }
    fclose(f);
    if (info->source[0] == '\0') strncpy(info->source, "kotodama", sizeof(info->source) - 1);
    return FLUX_ERR_NONE;
}

int flux_db_set_auto_installed(const char *name, int auto_installed) {
    flux_pkg_info_t info;
    if (flux_db_read_info(name, &info) != FLUX_ERR_NONE) return FLUX_ERR_NOT_FOUND;
    if (info.auto_installed == auto_installed) return FLUX_ERR_NONE;
    info.auto_installed = auto_installed;
    return write_info(&info);
}

// the base ships some tools itself (curl, xz, tar, the init, ...): they are recorded as source "base" so flux counts
// them as installed and never upgrades or replaces them from Alpine - only a base update changes them. An entry that
// came from Alpine (flux installed Alpine's copy over the base's) is taken over and keeps its file list.
int flux_db_register_base(const char *name, const char *version) {
    flux_pkg_info_t info;
    memset(&info, 0, sizeof(info));
    int known = flux_db_read_info(name, &info) == FLUX_ERR_NONE;
    if (known && strcmp(info.source, "alpine") != 0 && strcmp(info.source, "base") != 0) return FLUX_ERR_NONE; // a kira-* package of the same name keeps its entry

    char dir[FLUX_MAX_PATH_LEN];
    snprintf(dir, sizeof(dir), "/var/lib/flux/installed/%s", name);
    mkdir("/var/lib/flux", 0755);
    mkdir("/var/lib/flux/installed", 0755);
    if (mkdir(dir, 0755) != 0 && errno != EEXIST) return FLUX_ERR_GENERAL;

    char path[FLUX_MAX_PATH_LEN + 16];
    snprintf(path, sizeof(path), "%s/info", dir);
    FILE *f = fopen(path, "w");
    if (!f) return FLUX_ERR_GENERAL;
    if (!known) {
        time_t now = time(NULL);
        strftime(info.install_date, sizeof(info.install_date), "%Y-%m-%d %H:%M:%S", localtime(&now));
    }
    fprintf(f, "name = %s\n", name);
    fprintf(f, "version = %s\n", version);
    fprintf(f, "install_date = %s\n", info.install_date);
    fprintf(f, "auto_installed = 0\n");
    fprintf(f, "source = base\n");
    fclose(f);

    if (!known) {
        snprintf(path, sizeof(path), "%s/files", dir);
        f = fopen(path, "w");
        if (f) fclose(f);
        snprintf(path, sizeof(path), "%s/checksums", dir);
        f = fopen(path, "w");
        if (f) fclose(f);
    }
    return FLUX_ERR_NONE;
}

// splits a git+URL#ref source into its URL and ref parts - ref is left empty if the
// source has no #ref at all
void flux_split_git_source(const char *url, char *out_url, size_t out_url_len,
                            char *out_ref, size_t out_ref_len) {
    const char *git_url_start = url + 4; // past "git+"
    const char *hash = strchr(git_url_start, '#');
    out_ref[0] = '\0';
    if (hash) {
        size_t len = (size_t)(hash - git_url_start);
        if (len >= out_url_len) len = out_url_len - 1;
        strncpy(out_url, git_url_start, len);
        out_url[len] = '\0';
        strncpy(out_ref, hash + 1, out_ref_len - 1);
    } else {
        strncpy(out_url, git_url_start, out_url_len - 1);
        out_url[out_url_len - 1] = '\0';
    }
}

typedef struct {
    char url[512], ref[256], head[65]; // head: empty when it could not be had
} remote_head_t;
static remote_head_t *g_heads = NULL;
static int g_head_count = 0;

static FILE *ask_remote_head(const remote_head_t *h) {
    char cmd[1024];
    snprintf(cmd, sizeof(cmd), "git ls-remote \"%s\" \"%s\" 2>/dev/null | cut -f1 | tr -d '\\n'", h->url, h->ref[0] ? h->ref : "HEAD");
    return popen(cmd, "r");
}

static void read_remote_head(remote_head_t *h, FILE *f) {
    if (!f) return;
    size_t n = fread(h->head, 1, sizeof(h->head) - 1, f);
    h->head[n] = '\0';
    if (pclose(f) != 0 || n != 40) h->head[0] = '\0';
}

void flux_fetch_remote_heads(const flux_config_t *config) {
    if (g_heads) return;
    char (*names)[FLUX_MAX_NAME_LEN] = malloc((size_t)FLUX_MAX_INSTALL_QUEUE * FLUX_MAX_NAME_LEN);
    int name_count = 0;
    if (names) flux_db_list_installed(names, FLUX_MAX_INSTALL_QUEUE, &name_count);
    g_heads = calloc((size_t)name_count + 1, sizeof(*g_heads));
    for (int i = 0; g_heads && i < name_count; i++) {
        if (!flux_is_kira_pkg(names[i])) continue;
        char koto_path[FLUX_MAX_PATH_LEN * 2 + 16];
        snprintf(koto_path, sizeof(koto_path), "%s/%s/kotodama", config->local_repo_path, names[i]);
        flux_recipe_t recipe;
        memset(&recipe, 0, sizeof(recipe));
        if (access(koto_path, R_OK) != 0 || parse_kotodama(&recipe, koto_path) != FLUX_ERR_NONE) continue;
        if (strncmp(recipe.url, "git+", 4) != 0 || recipe.sha256[0]) continue;
        remote_head_t *h = &g_heads[g_head_count++];
        flux_split_git_source(recipe.url, h->url, sizeof(h->url), h->ref, sizeof(h->ref));
    }
    free(names);

    enum { AT_ONCE = 8 };
    FILE *asked[AT_ONCE];
    for (int i = 0; i < g_head_count + AT_ONCE; i++) {
        if (i >= AT_ONCE && i - AT_ONCE < g_head_count) read_remote_head(&g_heads[i - AT_ONCE], asked[i % AT_ONCE]);
        if (i < g_head_count) asked[i % AT_ONCE] = ask_remote_head(&g_heads[i]);
    }
}

// a cheap remote lookup (no clone) for what HEAD of a branch currently points to -
// used to detect a floating git source drifting ahead of what's actually installed
int flux_resolve_git_remote_head(const char *url, const char *ref, char *out, size_t outlen) {
    remote_head_t h = {0};
    int known = 0;
    for (int i = 0; i < g_head_count && !known; i++) {
        known = strcmp(g_heads[i].url, url) == 0 && strcmp(g_heads[i].ref, ref) == 0;
        if (known) h = g_heads[i];
    }
    if (!known) {
        snprintf(h.url, sizeof(h.url), "%s", url);
        snprintf(h.ref, sizeof(h.ref), "%s", ref);
        read_remote_head(&h, ask_remote_head(&h));
    }
    snprintf(out, outlen, "%s", h.head);
    return h.head[0] ? 0 : -1;
}

int flux_db_list_installed(char names[][FLUX_MAX_NAME_LEN], int max, int *count) {
    *count = 0;
    DIR *d = opendir("/var/lib/flux/installed");
    if (!d) return FLUX_ERR_NONE;

    struct dirent *e;
    while ((e = readdir(d)) != NULL && *count < max) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        if (!flux_db_is_installed(e->d_name)) continue;
        strncpy(names[*count], e->d_name, FLUX_MAX_NAME_LEN - 1);
        (*count)++;
    }
    closedir(d);
    return FLUX_ERR_NONE;
}

static int files_are_identical(const char *a, const char *b) {
    char cmd[FLUX_MAX_PATH_LEN * 2 + 32];
    snprintf(cmd, sizeof(cmd), "cmp -s \"%s\" \"%s\"", a, b);
    return flux_system(cmd) == 0;
}

int flux_check_file_conflicts(const char *pkg, const char **paths, int path_count, const char *staged_destdir,
                               const char direct_deps[][ALPINE_MAX_NAME_LEN], int direct_dep_count,
                               char *owner_out, size_t owner_outlen,
                               char *colliding_path_out, size_t path_outlen) {
    char names[FLUX_MAX_INSTALL_QUEUE][FLUX_MAX_NAME_LEN];
    int name_count = 0;
    flux_db_list_installed(names, FLUX_MAX_INSTALL_QUEUE, &name_count);

    const char **sorted = malloc((size_t)(path_count + 1) * sizeof(*sorted));
    if (!sorted) return FLUX_ERR_GENERAL;
    memcpy(sorted, paths, (size_t)path_count * sizeof(*sorted));
    qsort(sorted, path_count, sizeof(*sorted), compare_paths);

    for (int i = 0; i < name_count; i++) {
        if (strcmp(names[i], pkg) == 0) continue; // own prior files, an upgrade reuses them

        int is_direct_dep = 0;
        for (int d = 0; d < direct_dep_count; d++)
            if (strcmp(names[i], direct_deps[d]) == 0) { is_direct_dep = 1; break; }
        if (is_direct_dep) continue; // pkg's own file legitimately supersedes its dependency's copy

        // a kotodama package can stand in for one Alpine also ships (kira-elogind for elogind/libelogind): between the
        // two, the build Kira chose to ship is no conflict, whichever comes second. Two of the same kind are
        flux_pkg_info_t owner_info;
        if (flux_db_read_info(names[i], &owner_info) == FLUX_ERR_NONE &&
            (strcmp(owner_info.source, "alpine") != 0) != flux_is_kira_pkg(pkg)) continue;

        char files_path[FLUX_MAX_PATH_LEN + 8];
        snprintf(files_path, sizeof(files_path), "/var/lib/flux/installed/%s/files", names[i]);
        FILE *f = fopen(files_path, "r");
        if (!f) continue;

        char line[FLUX_MAX_PATH_LEN];
        while (fgets(line, sizeof(line), f)) {
            strip_newline(line);
            if (!ships(sorted, path_count, line)) continue;
            char staged_path[FLUX_MAX_PATH_LEN * 2];
            snprintf(staged_path, sizeof(staged_path), "%s%s", staged_destdir, line);
            if (files_are_identical(line, staged_path)) continue;
            fclose(f);
            free(sorted);
            strncpy(owner_out, names[i], owner_outlen - 1);
            strncpy(colliding_path_out, line, path_outlen - 1);
            return FLUX_ERR_GENERAL;
        }
        fclose(f);
    }
    free(sorted);
    return FLUX_ERR_NONE;
}

// Tools flux's own C code shells out to for its core operations (fetching,
// signature verification, packaging) - these aren't a "dependency" of any
// installed package from apk/kotodama's point of view, since flux invokes
// them directly rather than linking against them, so the dependency-graph
// walk above can never protect them on its own. Removing curl broke every
// future flux check/install outright (no way to fetch anything); openssl
// verifies every Alpine package signature and minisign every kira-* one.
static int flux_pkg_is_protected(const char *name) {
    static const char *protected_pkgs[] = {
        "curl", "openssl", "minisign", "tar", "git", NULL
    };
    for (int i = 0; protected_pkgs[i]; i++)
        if (strcmp(name, protected_pkgs[i]) == 0) return 1;
    return 0;
}

// the parsed form of one package's own declared runtime deps - either a kotodama recipe's rdeps,
// or an Alpine package's tokenized D: line. Building this is the expensive part (a disk read and
// a full parse_kotodama for a kira-* package, a tokenize pass for an Alpine one) - caching it once
// per package per pass instead of once per *comparison* is what turns autoremove's old O(n^2) pile
// of re-parses (with real installed counts in the hundreds, compounded by up to 50 passes) into O(n)
// (pkg_dep_cache_t itself, and its own doc comment, now live in util.h - flux_why reuses
// both this and cached_depends_on below instead of re-implementing the same matching rules)

// Only checks runtime deps, not build deps - a package's build deps are a
// one-time need already satisfied by the time it's sitting installed, not
// an ongoing reason to keep anything else around. Treating build= as equally
// permanent was the original reason gcc/cmake/ninja/every -dev package a
// from-source kira-* build pulls in never got cleaned up: the consuming
// package's own recipe always lists them, so the old check considered them
// "needed" forever.
//
// pkg_name can be either a kira-* package (checked against its local
// kotodama runtime= list) or a plain Alpine-resolved package, which has no
// local kotodama file at all - those are checked against the real D: line
// from the cached Alpine index instead. Conflating the two (or silently
// treating "no kotodama file" as "no dependencies") is what caused
// autoremove to remove real runtime dependencies of ordinary Alpine
// packages: nothing being a local recipe was reporting them as needed.
void build_dep_cache(const char *pkg_name, const flux_config_t *config, const alpine_repos_t *repos,
                      pkg_dep_cache_t *out) {
    memset(out, 0, sizeof(*out));
    if (flux_is_kira_pkg(pkg_name)) {
        out->is_kira = 1;
        char koto_path[FLUX_MAX_PATH_LEN * 2 + 16];
        snprintf(koto_path, sizeof(koto_path), "%s/%s/kotodama", config->local_repo_path, pkg_name);
        flux_recipe_t recipe;
        memset(&recipe, 0, sizeof(recipe));
        if (parse_kotodama(&recipe, koto_path) != FLUX_ERR_NONE) return;
        memcpy(out->rdeps, recipe.rdeps, sizeof(out->rdeps));
        out->valid = 1;
        return;
    }
    const alpine_pkg_t *pkg = alpine_repos_find_by_name(repos, pkg_name, NULL);
    if (!pkg) return;
    alpine_parse_dep_line(pkg->depends_raw, out->tokens, ALPINE_MAX_TOKENS_PER_LINE, &out->token_count);
    out->valid = 1;
}

// same matching rules as the old per-pair flux_pkg_runtime_depends_on, just reading from an
// already-built cache instead of re-parsing/re-tokenizing pkg_cache's own source on every call
int cached_depends_on(const pkg_dep_cache_t *pkg_cache, const char *dep_name, const alpine_repos_t *repos) {
    if (!pkg_cache->valid) return 0;
    if (pkg_cache->is_kira) {
        for (int i = 0; i < FLUX_MAX_RDEPS; i++)
            if (strcmp(pkg_cache->rdeps[i], dep_name) == 0) return 1;
        return 0;
    }
    const alpine_pkg_t *dep_pkg = alpine_repos_find_by_name(repos, dep_name, NULL);
    for (int i = 0; i < pkg_cache->token_count; i++) {
        if (pkg_cache->tokens[i].token[0] == '!') continue;
        char bare[ALPINE_MAX_DEP_TOKEN_LEN];
        alpine_strip_constraint(pkg_cache->tokens[i].token, bare, sizeof(bare));
        if (strcmp(bare, dep_name) == 0) return 1;
        if (dep_pkg && alpine_provides_matches(dep_pkg->provides_raw, bare)) return 1;
    }
    return 0;
}

int flux_autoremove_orphans(int *removed_count, int dry_run) {
    *removed_count = 0;

    flux_config_t config;
    memset(&config, 0, sizeof(config));
    if (flux_load_config(&config) != FLUX_ERR_NONE) return FLUX_ERR_GENERAL;

    // loaded once for the whole walk (no network - whatever `flux check` last cached), since most
    // installed packages are plain Alpine ones now checked against their real D: line, not a kotodama file
    char arch[ALPINE_MAX_ARCH_LEN];
    alpine_repos_t repos;
    memset(&repos, 0, sizeof(repos));
    if (alpine_arch_from_target(config.package_target, arch, sizeof(arch)) == FLUX_ERR_NONE)
        alpine_repos_load(&config, arch, &repos);

    // in dry-run nothing is actually removed, so flux_db_list_installed would keep re-listing (and
    // re-reporting) the same orphans on every pass forever - track what's already been decided on
    // instead, and treat it as gone for both re-listing and "is i still needed" purposes, the same
    // way a real removal would make it disappear from the next pass's flux_db_list_installed
    char removed_names[FLUX_MAX_INSTALL_QUEUE][FLUX_MAX_NAME_LEN];
    int removed_names_count = 0;

    // heap, not stack: each entry is ~35KB (ALPINE_MAX_TOKENS_PER_LINE is a generous upper bound,
    // not a typical count) - FLUX_MAX_INSTALL_QUEUE of them is tens of MB, far past a sane stack frame
    pkg_dep_cache_t *cache = malloc((size_t)FLUX_MAX_INSTALL_QUEUE * sizeof(pkg_dep_cache_t));
    if (!cache) {
        alpine_repos_free(&repos);
        return FLUX_ERR_GENERAL;
    }

    // repeat until a pass removes nothing, so a chain of newly-orphaned deps gets cleaned up in one call
    for (int pass = 0; pass < 50; pass++) {
        char names[FLUX_MAX_INSTALL_QUEUE][FLUX_MAX_NAME_LEN];
        int count = 0;
        flux_db_list_installed(names, FLUX_MAX_INSTALL_QUEUE, &count);

        // built once per pass (declared deps don't change mid-pass), not once per comparison
        for (int j = 0; j < count; j++)
            build_dep_cache(names[j], &config, &repos, &cache[j]);

        int removed_this_pass = 0;
        for (int i = 0; i < count; i++) {
            int i_already_decided = 0;
            for (int k = 0; k < removed_names_count; k++)
                if (strcmp(removed_names[k], names[i]) == 0) { i_already_decided = 1; break; }
            if (i_already_decided) continue;

            flux_pkg_info_t info;
            if (flux_db_read_info(names[i], &info) != FLUX_ERR_NONE) continue;
            if (!info.auto_installed) continue;
            if (flux_pkg_is_protected(names[i])) continue;
            if (flux_is_held(names[i])) continue;

            int needed = 0;
            for (int j = 0; j < count; j++) {
                if (j == i) continue;
                int j_already_decided = 0;
                for (int k = 0; k < removed_names_count; k++)
                    if (strcmp(removed_names[k], names[j]) == 0) { j_already_decided = 1; break; }
                if (j_already_decided) continue; // already decided to remove j, can't be a reason to keep i
                if (cached_depends_on(&cache[j], names[i], &repos)) { needed = 1; break; }
            }
            if (needed) continue;

            if (dry_run) {
                flux_step("would remove orphaned dependency: %s", names[i]);
            } else {
                flux_step("removing orphaned dependency: %s", names[i]);
                flux_db_remove(names[i]);
            }
            if (removed_names_count < FLUX_MAX_INSTALL_QUEUE)
                strncpy(removed_names[removed_names_count++], names[i], FLUX_MAX_NAME_LEN - 1);
            (*removed_count)++;
            removed_this_pass++;
        }
        if (removed_this_pass == 0) break;
    }
    free(cache);
    alpine_repos_free(&repos);
    return FLUX_ERR_NONE;
}

int flux_is_kira_pkg(const char *name) {
    return strncmp(name, "kira-", 5) == 0;
}

int flux_is_from_base(const char *name) {
    return strcmp(name, "musl") == 0 || strcmp(name, "busybox") == 0 || strcmp(name, "kmod-libs") == 0;
}

int flux_run_script(const char *body, const char *env_prefix, int strict_errors) {
    if (!body || strlen(body) == 0) return 0;

    if (flux_make_build_dir() != FLUX_ERR_NONE) return FLUX_ERR_GENERAL;
    const char *script_path = FLUX_BUILD_DIR "/.flux_script.sh";
    FILE *f = fopen(script_path, "w");
    if (!f) return FLUX_ERR_GENERAL;
    fprintf(f, "#!/bin/sh\n%s%s%s\n", strict_errors ? "set -e\n" : "", env_prefix ? env_prefix : "", body);
    fclose(f);
    chmod(script_path, 0755);

    char cmd[512];
    snprintf(cmd, sizeof(cmd), "sh \"%s\"", script_path);
    int ret = flux_system(cmd);
    remove(script_path);
    return ret;
}

int flux_update_grub(void) {
    const char *cmd = NULL;
    if (system("command -v grub-mkconfig >/dev/null 2>&1") == 0) cmd = "grub-mkconfig -o /boot/grub/grub.cfg";
    else if (system("command -v update-grub >/dev/null 2>&1") == 0) cmd = "update-grub";
    if (!cmd) return FLUX_ERR_NOT_FOUND;
    flux_step("updating grub...");
    system(cmd);
    return FLUX_ERR_NONE;
}

void flux_sys_update_done(const char *name) {
    FILE *in = fopen(FLUX_SYS_UPDATES_PATH, "r");
    if (!in) return;
    FILE *out = fopen(FLUX_SYS_UPDATES_PATH ".new", "w");
    char line[512];
    size_t len = strlen(name);
    while (out && fgets(line, sizeof(line), in))
        if (strncmp(line, name, len) != 0 || line[len] != '\t') fputs(line, out);
    fclose(in);
    if (out && fclose(out) == 0) rename(FLUX_SYS_UPDATES_PATH ".new", FLUX_SYS_UPDATES_PATH);
}

void flux_restart_needed(const char *name) {
    // bases before 26.12-6 let everybody write in /run: a link planted there is not followed
    int fd = open(FLUX_RESTART_PATH, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0644);
    if (fd < 0) return;
    dprintf(fd, "%s\n", name);
    close(fd);
}

// whether a process has code mapped from a file that was replaced since it started
static int runs_old_files(const char *pid) {
    char path[64], line[PATH_MAX + 128];
    snprintf(path, sizeof(path), "/proc/%s/maps", pid);
    FILE *f = fopen(path, "r");
    int old = 0;
    while (f && !old && fgets(line, sizeof(line), f)) {
        char perms[8] = "", file[8] = "";
        if (sscanf(line, "%*s %7s %*s %*s %*s %7s", perms, file) != 2 || perms[2] != 'x' || !strstr(line, " (deleted)\n")) continue;
        old = strncmp(file, "/usr/", 5) == 0 || strncmp(file, "/lib/", 5) == 0 || strncmp(file, "/bin/", 5) == 0 || strncmp(file, "/sbin/", 6) == 0;
    }
    if (f) fclose(f);
    return old;
}

static void read_comm(const char *pid, char *out, size_t outlen) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%s/comm", pid);
    FILE *f = fopen(path, "r");
    out[0] = '\0';
    if (f && fgets(out, (int)outlen, f)) strip_newline(out);
    if (f) fclose(f);
}

// The program's own name, not that of one of its processes ("Web Content" is firefox); a script's is in comm. `lasts`: only
// a restart of the computer ends it (a service, the compositor), closing a window does not
static void name_program(const char *pid, char *out, size_t outlen, int *lasts) {
    char path[64], exe[PATH_MAX], line[256], parent[16] = "", parent_comm[32];
    snprintf(path, sizeof(path), "/proc/%s/exe", pid);
    ssize_t n = readlink(path, exe, sizeof(exe) - 1);
    exe[n > 0 ? n : 0] = '\0';
    char *deleted = strstr(exe, " (deleted)");
    if (deleted) *deleted = '\0';
    const char *name = base_name(exe);
    if (!name[0] || strncmp(name, "python", 6) == 0) read_comm(pid, out, outlen);
    else snprintf(out, outlen, "%s", name);

    int uid = 0;
    snprintf(path, sizeof(path), "/proc/%s/status", pid);
    FILE *f = fopen(path, "r");
    while (f && fgets(line, sizeof(line), f)) {
        sscanf(line, "PPid: %15s", parent);
        sscanf(line, "Uid: %d", &uid);
    }
    if (f) fclose(f);
    read_comm(parent, parent_comm, sizeof(parent_comm));
    *lasts = uid < 1000 || strcmp(parent_comm, "runsv") == 0 || strcmp(out, "Hyprland") == 0;
}

#define NAMES_SHOWN 5

void flux_print_restart(void) {
    if (!isatty(STDOUT_FILENO)) return;
    enum { MAX_NAMES = 64 };
    char names[2][MAX_NAMES][64]; // 1: until the computer restarts, 0: until it is closed
    int counts[2] = {0, 0};

    FILE *f = fopen(FLUX_RESTART_PATH, "r");
    char line[64];
    while (f && counts[1] < MAX_NAMES && fgets(line, sizeof(line), f)) {
        strip_newline(line);
        int seen = 0;
        for (int i = 0; i < counts[1]; i++) seen |= strcmp(names[1][i], line) == 0;
        if (!seen && line[0]) snprintf(names[1][counts[1]++], sizeof(names[0][0]), "%s", line);
    }
    if (f) fclose(f);

    char own_space[64] = "", space[64], path[288];
    ssize_t own_len = readlink("/proc/self/ns/mnt", own_space, sizeof(own_space));
    DIR *d = opendir("/proc");
    struct dirent *e;
    while (d && (e = readdir(d)) != NULL) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9' || atoi(e->d_name) == getpid()) continue;
        // a Flatpak app has files of its own under the same paths
        snprintf(path, sizeof(path), "/proc/%s/ns/mnt", e->d_name);
        if (readlink(path, space, sizeof(space)) != own_len || memcmp(space, own_space, (size_t)own_len) != 0) continue;
        if (!runs_old_files(e->d_name)) continue;
        char name[64];
        int lasts, seen = 0;
        name_program(e->d_name, name, sizeof(name), &lasts);
        if (!name[0] || strcmp(name, "sudo") == 0) continue;
        for (int k = 0; k < 2; k++)
            for (int i = 0; i < counts[k]; i++) seen |= strcmp(names[k][i], name) == 0;
        if (!seen && counts[lasts] < MAX_NAMES) snprintf(names[lasts][counts[lasts]++], sizeof(names[0][0]), "%s", name);
    }
    if (d) closedir(d);

    int total = counts[0] + counts[1], shown = 0;
    if (total == 0) return;
    char list[NAMES_SHOWN * 66 + 32] = "";
    size_t used = 0;
    for (int k = 1; k >= 0; k--)
        for (int i = 0; i < counts[k] && shown < NAMES_SHOWN; i++, shown++)
            used += (size_t)snprintf(list + used, sizeof(list) - used, "%s%s", shown ? ", " : "", names[k][i]);
    if (total > shown) snprintf(list + used, sizeof(list) - used, " and %d more", total - shown);
    flux_warn("%s to finish: %s still %s old version", counts[1] ? "restart the computer" : "close and open again", list,
              total == 1 ? "runs its" : "run their");
}

int flux_fetch_latest_git_tag(const char *repo_url, char *out, size_t outlen) {
    char cmd[512];
    snprintf(cmd, sizeof(cmd),
             "tags=$(git ls-remote --tags --refs \"%s\" 2>/dev/null) || exit 1;"
             " echo \"$tags\" | sed 's#.*refs/tags/##' | sort -V | tail -n 1", repo_url);
    if (flux_read_command(cmd, out, outlen) != FLUX_ERR_NONE) return FLUX_ERR_NETWORK;
    return out[0] != '\0' ? FLUX_ERR_NONE : FLUX_ERR_NOT_FOUND;
}

// "#RRGGBB" of The Line's config.json. The file is the user's and flux is root: only a plain file is read, and only a color taken
static int read_accent(int rgb[3]) {
    const char *user = getenv("SUDO_USER");
    struct passwd *pw = geteuid() == 0 && user ? getpwnam(user) : getpwuid(getuid());
    char path[PATH_MAX], text[16384];
    if (!pw || snprintf(path, sizeof(path), "%s/.config/the-line/config.json", pw->pw_dir) >= (int)sizeof(path)) return 0;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    struct stat st;
    ssize_t n = fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode) ? read(fd, text, sizeof(text) - 1) : 0;
    if (fd >= 0) close(fd);
    if (n <= 0) return 0;
    text[n] = '\0';
    const char *key = strstr(text, "\"accent\"");
    return key && sscanf(key + 8, " : \"#%2x%2x%2x\"", (unsigned *)&rgb[0], (unsigned *)&rgb[1], (unsigned *)&rgb[2]) == 3;
}

static char g_accent[32], g_line_red[32];

static void set_accent(void) {
    int rgb[3];
    if (!read_accent(rgb)) memcpy(rgb, (int[]){154, 92, 255}, sizeof(rgb));
    snprintf(g_accent, sizeof(g_accent), "\033[38;2;%d;%d;%dm", rgb[0], rgb[1], rgb[2]);
    int away = abs(rgb[0] - 239) + abs(rgb[1] - 122) + abs(rgb[2] - 94);
    snprintf(g_line_red, sizeof(g_line_red), "%s", away < 150 ? "\033[38;2;255;45;45m" : FLUX_RED);
}

const char *flux_accent(void) {
    if (!g_accent[0]) set_accent();
    return g_accent;
}

const char *flux_line_red(void) {
    if (!g_accent[0]) set_accent();
    return g_line_red;
}

int flux_colors_enabled(void) {
    static int checked = 0;
    static int enabled = 0;
    if (flux_ui_on() && flux_ui_log_path()[0]) return 0; // stdout is the log
    if (!checked) {
        enabled = isatty(STDOUT_FILENO) && getenv("NO_COLOR") == NULL;
        checked = 1;
    }
    return enabled;
}

const char *flux_color(const char *color) {
    return flux_colors_enabled() ? color : "";
}

static int g_quiet = 0;
void flux_set_quiet(int on) { g_quiet = on; }

static void say(FILE *stream, const char *color, const char *glyph, const char *text) {
    fprintf(stream, "%s%s%s %s\n", flux_color(color), glyph, flux_color(FLUX_RESET), text);
}

#define FORMAT(text, fmt) \
    char text[1024]; \
    va_list ap; \
    va_start(ap, fmt); \
    vsnprintf(text, sizeof(text), fmt, ap); \
    va_end(ap)

void flux_ok(const char *fmt, ...) {
    if (g_quiet) return;
    FORMAT(text, fmt);
    flux_ui_note_ok(text);
    say(stdout, FLUX_GREEN, "\xe2\x9c\x93", text); // ✓
}

void flux_note(const char *fmt, ...) {
    FORMAT(text, fmt);
    say(stdout, FLUX_AMBER, "!", text);
}

void flux_warn(const char *fmt, ...) {
    FORMAT(text, fmt);
    flux_ui_say(FLUX_AMBER, "!", text);
    say(stdout, FLUX_AMBER, "!", text);
}

void flux_err(const char *fmt, ...) {
    FORMAT(text, fmt);
    flux_ui_note_error(text);
    if (!flux_ui_in_item()) flux_ui_say(FLUX_RED, "\xe2\x9c\x97", text);
    say(stderr, FLUX_RED, "\xe2\x9c\x97", text); // ✗
}

void flux_action(const char *fmt, ...) {
    if (g_quiet) return;
    FORMAT(text, fmt);
    printf("%s%s%s\n", flux_color(FLUX_BRIGHT), text, flux_color(FLUX_RESET));
}

void flux_step(const char *fmt, ...) {
    if (g_quiet) return;
    FORMAT(text, fmt);
    if (flux_colors_enabled()) printf("  %s\xe2\x80\xa2%s %s\n", FLUX_ACCENT, FLUX_RESET, text); // •
    else printf("  * %s\n", text);
}

int flux_term_width(void) {
    struct winsize w;
    if (isatty(STDOUT_FILENO) && ioctl(STDOUT_FILENO, TIOCGWINSZ, &w) == 0 && w.ws_col > 0)
        return w.ws_col;
    return 72;
}

void flux_rule(void) {
    int width = flux_term_width(), accent = width / 12;
    fputs(flux_color(FLUX_ACCENT), stdout);
    for (int i = 0; i < width; i++) {
        if (i == accent) fputs(flux_color(FLUX_GREY), stdout);
        fputs("\xe2\x94\x80", stdout); // ─
    }
    printf("%s\n", flux_color(FLUX_RESET));
}

// "old -> new", padded to `width`: from the first part that differs (after the last '.', '-', '+', '_', '~' or ':' both
// share), the old version in red and the new one in green, so what changed stands out (like nala)
static void print_version_cell(const char *s, int width) {
    int len = (int)strlen(s);
    const char *arrow = strstr(s, " -> ");
    if (!arrow || !flux_colors_enabled()) {
        printf("%-*s", width, s);
        return;
    }
    size_t old_len = (size_t)(arrow - s);
    const char *next = arrow + 4;
    size_t d = 0;
    while (d < old_len && next[d] && s[d] == next[d]) d++;
    while (d > 0 && !strchr(".-+_~:", s[d - 1])) d--;
    printf("%.*s" FLUX_RED "%.*s" FLUX_RESET " -> %.*s" FLUX_GREEN "%s" FLUX_RESET, (int)d, s, (int)(old_len - d), s + d, (int)d, next, next + d);
    if (width > len) printf("%*s", width - len, "");
}

void flux_print_table(const char *title, const flux_table_row_t *rows, int count) {
    size_t w1 = 0, w2 = 0;
    for (int i = 0; i < count; i++) {
        size_t l1 = strlen(rows[i].col1), l2 = strlen(rows[i].col2);
        if (l1 > w1) w1 = l1;
        if (l2 > w2) w2 = l2;
    }
    if (title) {
        printf("%s%s%s\n", flux_color(FLUX_BRIGHT), title, flux_color(FLUX_RESET));
    }
    flux_rule();
    for (int i = 0; i < count; i++) {
        printf("  %-*s  ", (int)w1, rows[i].col1);
        print_version_cell(rows[i].col2, (int)w2);
        printf("\n");
    }
    flux_rule();
}

void flux_print_grid(const char *title, const flux_grid_item_t *items, int count, const char *footer) {
    size_t cellw = 28; // enough for a typical "name  version" pair
    for (int i = 0; i < count; i++) {
        size_t w = strlen(items[i].col1) + 2 + strlen(items[i].col2);
        if (w > cellw) cellw = w;
    }

    int cols = (flux_term_width() - 2) / ((int)cellw + 2);
    if (cols < 1) cols = 1;
    if (cols > 3) cols = 3;
    int rows = (count + cols - 1) / cols;

    if (title) {
        printf("%s%s%s\n", flux_color(FLUX_BRIGHT), title, flux_color(FLUX_RESET));
    }
    flux_rule();
    for (int r = 0; r < rows; r++) {
        printf("  ");
        for (int c = 0; c < cols; c++) {
            int idx = c * rows + r;
            if (idx >= count) continue;
            printf("%s  ", items[idx].col1);
            print_version_cell(items[idx].col2, (int)cellw - (int)strlen(items[idx].col1));
        }
        printf("\n");
    }
    flux_rule();
    if (footer) printf("%s\n", footer);
}

double flux_now_seconds(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

#define FLUX_HELD_PATH "/var/lib/flux/held"

int flux_held_list(char names[][FLUX_MAX_NAME_LEN], int max, int *count) {
    *count = 0;
    FILE *f = fopen(FLUX_HELD_PATH, "r");
    if (!f) return FLUX_ERR_NONE;
    char line[256];
    while (*count < max && fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (line[0] == '\0' || strlen(line) >= FLUX_MAX_NAME_LEN) continue;
        strncpy(names[*count], line, FLUX_MAX_NAME_LEN - 1);
        names[*count][FLUX_MAX_NAME_LEN - 1] = '\0';
        (*count)++;
    }
    fclose(f);
    return FLUX_ERR_NONE;
}

int flux_is_held(const char *name) {
    char names[FLUX_MAX_INSTALL_QUEUE][FLUX_MAX_NAME_LEN];
    int count = 0;
    flux_held_list(names, FLUX_MAX_INSTALL_QUEUE, &count);
    for (int i = 0; i < count; i++)
        if (strcmp(names[i], name) == 0) return 1;
    return 0;
}

// rewritten whole through a temporary file, then renamed: a crash never leaves half a list
int flux_held_set(const char *name, int held) {
    if (name[0] == '\0' || strlen(name) >= FLUX_MAX_NAME_LEN || strpbrk(name, "/\n ")) {
        flux_err("'%s' is not a package name", name);
        return FLUX_ERR_USAGE;
    }
    char names[FLUX_MAX_INSTALL_QUEUE][FLUX_MAX_NAME_LEN];
    int count = 0;
    flux_held_list(names, FLUX_MAX_INSTALL_QUEUE, &count);
    mkdir("/var/lib/flux", 0755);
    FILE *f = fopen(FLUX_HELD_PATH ".new", "w");
    if (!f) {
        flux_err("cannot write " FLUX_HELD_PATH);
        return FLUX_ERR_GENERAL;
    }
    int listed = 0;
    for (int i = 0; i < count; i++) {
        if (strcmp(names[i], name) == 0) {
            listed = 1;
            if (!held) continue;
        }
        fprintf(f, "%s\n", names[i]);
    }
    if (held && !listed) fprintf(f, "%s\n", name);
    if (fclose(f) != 0 || rename(FLUX_HELD_PATH ".new", FLUX_HELD_PATH) != 0) {
        flux_err("cannot write " FLUX_HELD_PATH);
        return FLUX_ERR_GENERAL;
    }
    return FLUX_ERR_NONE;
}
