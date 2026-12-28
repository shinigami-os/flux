#define _XOPEN_SOURCE 700
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>
#include "../include/flux.h"
#include "../include/util.h"
#include "../include/history.h"

// /var/lib/flux/history/<id>/
//   command, date          what was asked, and when
//   before, after          one "name version" per line, written as each package is touched ("-": was not / is no longer
//                          installed), so a command cut short is still a whole record of what it did
//   undone                 there once it was reverted
//   undoes                 on an undo: the entry it reverted
//   saved/                 root only: files/, every file the command replaced or deleted, as it was before the command, and
//                          db/<pkg>/, the packages' database records. By file and not by package: one can change hands
//                          within a command
#define HISTORY_DIR "/var/lib/flux/history"
#define HISTORY_KEPT 100      // lines of 'flux history'
#define HISTORY_SAVED 3       // of which the last ones can still be undone
#define HISTORY_MIN_FREE_MB 3072

static char g_command[256];
static int g_id = 0;      // this command's entry, 0 until it touches something
static int g_undoing = 0; // the entry this command reverts

static void entry_path(char *out, size_t outlen, int id, const char *name) {
    snprintf(out, outlen, HISTORY_DIR "/%d%s%s", id, name[0] ? "/" : "", name);
}

static int compare_ids(const void *a, const void *b) {
    return *(const int *)b - *(const int *)a;
}

// newest first
static int list_ids(int *ids, int max) {
    DIR *d = opendir(HISTORY_DIR);
    if (!d) return 0;
    int count = 0;
    struct dirent *e;
    while (count < max && (e = readdir(d)) != NULL) {
        int id = atoi(e->d_name);
        if (id > 0) ids[count++] = id;
    }
    closedir(d);
    qsort(ids, count, sizeof(*ids), compare_ids);
    return count;
}

static int has(int id, const char *name) {
    char path[FLUX_MAX_PATH_LEN];
    struct stat st;
    entry_path(path, sizeof(path), id, name);
    return stat(path, &st) == 0;
}

static void read_line(int id, const char *name, char *out, size_t outlen) {
    char path[FLUX_MAX_PATH_LEN];
    entry_path(path, sizeof(path), id, name);
    out[0] = '\0';
    FILE *f = fopen(path, "r");
    if (!f) return;
    if (fgets(out, (int)outlen, f)) strip_newline(out);
    fclose(f);
}

static void write_line(int id, const char *name, const char *mode, const char *text) {
    char path[FLUX_MAX_PATH_LEN];
    entry_path(path, sizeof(path), id, name);
    FILE *f = fopen(path, mode);
    if (!f) return;
    fprintf(f, "%s\n", text);
    fclose(f);
}

static void delete_tree(int id, const char *name) {
    char path[FLUX_MAX_PATH_LEN], cmd[FLUX_MAX_PATH_LEN + 16];
    entry_path(path, sizeof(path), id, name);
    snprintf(cmd, sizeof(cmd), "rm -rf \"%s\"", path);
    flux_system(cmd);
}

void flux_history_command(int argc, char **argv) {
    size_t used = 0;
    for (int i = 0; i < argc && used < sizeof(g_command); i++)
        used += (size_t)snprintf(g_command + used, sizeof(g_command) - used, "%s%s", i ? " " : "flux ", argv[i]);
}

static int start_entry(void) {
    // a flux started by a package's script writes in its parent's entry
    const char *parent = getenv("FLUX_HISTORY_ID");
    if (parent && atoi(parent) > 0) return g_id = atoi(parent);

    mkdir("/var/lib/flux", 0755);
    mkdir(HISTORY_DIR, 0755);
    int ids[1024];
    int count = list_ids(ids, 1024);
    int id = count > 0 ? ids[0] + 1 : 1;
    char path[FLUX_MAX_PATH_LEN];
    entry_path(path, sizeof(path), id, "");
    if (mkdir(path, 0755) != 0) return 0;

    char date[32];
    time_t now = time(NULL);
    strftime(date, sizeof(date), "%Y-%m-%d %H:%M", localtime(&now));
    write_line(id, "date", "w", date);
    write_line(id, "command", "w", g_command);

    char value[16];
    snprintf(value, sizeof(value), "%d", id);
    setenv("FLUX_HISTORY_ID", value, 1);
    if (g_undoing) {
        snprintf(value, sizeof(value), "%d", g_undoing);
        write_line(id, "undoes", "w", value);
        return g_id = id;
    }

    struct statvfs fs;
    int room = statvfs(HISTORY_DIR, &fs) == 0 && (double)fs.f_bavail * fs.f_frsize / 1048576 >= HISTORY_MIN_FREE_MB;
    int saved = 0;
    for (int i = 0; i < count; i++) {
        if (!has(ids[i], "saved")) continue;
        if (!room || ++saved >= HISTORY_SAVED) delete_tree(ids[i], "saved");
    }
    for (int i = HISTORY_KEPT - 1; i < count; i++) delete_tree(ids[i], "");
    if (room) {
        const char *const dirs[] = {"saved", "saved/files", "saved/db"};
        for (int i = 0; i < 3; i++) {
            entry_path(path, sizeof(path), id, dirs[i]);
            mkdir(path, 0700);
        }
    } else {
        flux_warn("less than %d GB free: the old versions are not kept, 'flux undo' won't be able to go back", HISTORY_MIN_FREE_MB / 1024);
    }
    return g_id = id;
}

static void copy_dir(const char *from, const char *to) {
    struct stat st;
    if (stat(from, &st) != 0 || mkdir(to, 0700) != 0) return;
    chown(to, st.st_uid, st.st_gid);
    chmod(to, st.st_mode & 07777);
}

static void save_parents(const char *root, char *path) {
    const char *live = path + strlen(root);
    for (char *p = path + strlen(root) + 1; (p = strchr(p, '/')) != NULL; p++) {
        *p = '\0';
        copy_dir(live, path);
        *p = '/';
    }
}

// not the folders with the files: one that is there keeps its owner and mode, or the link it is
static int put_back(const char *root, int only_missing) {
    char cmd[FLUX_MAX_PATH_LEN * 4], line[FLUX_MAX_PATH_LEN * 2], list_path[FLUX_MAX_PATH_LEN + 8];
    snprintf(cmd, sizeof(cmd), "find \"%s\" -mindepth 1 -type d", root);
    FILE *found = popen(cmd, "r");
    if (!found) return FLUX_ERR_GENERAL;
    while (fgets(line, sizeof(line), found)) {
        strip_newline(line);
        copy_dir(line, line + strlen(root));
    }
    pclose(found);

    snprintf(list_path, sizeof(list_path), "%s.list", root);
    snprintf(cmd, sizeof(cmd), "find \"%s\" ! -type d", root);
    FILE *list = fopen(list_path, "w");
    if (!list) return FLUX_ERR_GENERAL;
    found = popen(cmd, "r");
    int count = 0;
    while (found && fgets(line, sizeof(line), found)) {
        strip_newline(line);
        const char *live = line + strlen(root);
        struct stat st;
        if (only_missing && lstat(live, &st) == 0) continue;
        fprintf(list, "%s\n", live + 1);
        count++;
    }
    if (found) pclose(found);
    fclose(list);
    if (count == 0) return FLUX_ERR_NONE;
    snprintf(cmd, sizeof(cmd), "tar -C \"%s\" -cf - -T \"%s\" | tar -C / -xpf -", root, list_path);
    return flux_system(cmd) == 0 ? FLUX_ERR_NONE : FLUX_ERR_GENERAL;
}

// Kept as hard links: the new version takes their names, not their contents, so nothing is copied and they only take room
// once they are replaced. An /etc file can be edited in place, which a link would follow: copied. What is saved already is
// the older one.
static void save_file(const char *root, const char *path, FILE *copy, int *copies) {
    struct stat st;
    if (path[0] != '/' || lstat(path, &st) != 0 || S_ISDIR(st.st_mode)) return;
    char dest[FLUX_MAX_PATH_LEN * 2];
    snprintf(dest, sizeof(dest), "%s%s", root, path);
    if (lstat(dest, &st) == 0) return;
    save_parents(root, dest);
    if (strncmp(path, "/etc/", 5) == 0 || linkat(AT_FDCWD, path, AT_FDCWD, dest, 0) != 0) {
        fprintf(copy, "%s\n", path + 1);
        (*copies)++;
    }
}

// pkg's own files when it has some, and what is in the way of the ones coming
static int save_files(const char *pkg, const char **coming, int coming_count) {
    char root[FLUX_MAX_PATH_LEN], to_copy[FLUX_MAX_PATH_LEN], line[FLUX_MAX_PATH_LEN];
    entry_path(root, sizeof(root), g_id, "saved/files");
    entry_path(to_copy, sizeof(to_copy), g_id, "saved/copy");
    FILE *copy = fopen(to_copy, "w");
    if (!copy) return FLUX_ERR_GENERAL;
    int copies = 0;
    if (pkg) {
        snprintf(line, sizeof(line), "/var/lib/flux/installed/%s/files", pkg);
        FILE *own = fopen(line, "r"); // none: a meta-package
        while (own && fgets(line, sizeof(line), own)) {
            strip_newline(line);
            save_file(root, line, copy, &copies);
        }
        if (own) fclose(own);
    }
    for (int i = 0; i < coming_count; i++) save_file(root, coming[i], copy, &copies);
    fclose(copy);
    if (copies == 0) return FLUX_ERR_NONE;
    char cmd[FLUX_MAX_PATH_LEN * 3];
    snprintf(cmd, sizeof(cmd), "tar -C / -cf - -T \"%s\" | tar -C \"%s\" -xpf -", to_copy, root);
    return flux_system(cmd) == 0 ? FLUX_ERR_NONE : FLUX_ERR_GENERAL;
}

static int copy_file(const char *from, const char *to) {
    char cmd[FLUX_MAX_PATH_LEN * 4];
    snprintf(cmd, sizeof(cmd), "cp -p \"%s\" \"%s\"", from, to);
    return flux_system(cmd) == 0 ? FLUX_ERR_NONE : FLUX_ERR_GENERAL;
}

static const char *const g_record_files[] = {"info", "files", "checksums", NULL};

static void copy_record(const char *from, const char *to) {
    for (int i = 0; g_record_files[i]; i++) {
        char a[FLUX_MAX_PATH_LEN * 2], b[FLUX_MAX_PATH_LEN * 2];
        struct stat st;
        snprintf(a, sizeof(a), "%s/%s", from, g_record_files[i]);
        snprintf(b, sizeof(b), "%s/%s", to, g_record_files[i]);
        if (stat(a, &st) == 0) copy_file(a, b);
    }
}

// the version recorded for pkg in `before` or `after`: the first one there, or the last
static int find_version(int id, const char *name, const char *pkg, int last, char *out, size_t outlen) {
    char path[FLUX_MAX_PATH_LEN], line[FLUX_MAX_NAME_LEN + FLUX_MAX_VERSION_LEN + 4];
    entry_path(path, sizeof(path), id, name);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    int found = 0;
    while ((last || !found) && fgets(line, sizeof(line), f)) {
        strip_newline(line);
        char *space = strchr(line, ' ');
        if (!space) continue;
        *space = '\0';
        if (strcmp(line, pkg) != 0) continue;
        snprintf(out, outlen, "%s", space + 1);
        found = 1;
    }
    fclose(f);
    return found;
}

static void record(const char *name, const char *pkg, const char *version) {
    char text[FLUX_MAX_NAME_LEN + FLUX_MAX_VERSION_LEN + 4];
    snprintf(text, sizeof(text), "%s %s", pkg, version[0] ? version : "?");
    write_line(g_id, name, "a", text);
}

void flux_history_before(const char *pkg, const char **coming, int coming_count) {
    char version[FLUX_MAX_VERSION_LEN];
    if (!g_id && !start_entry()) return;
    // touched twice: its first state is the one to go back to
    int known = find_version(g_id, "before", pkg, 0, version, sizeof(version));
    flux_pkg_info_t info;
    int installed = !known && flux_db_read_info(pkg, &info) == FLUX_ERR_NONE;

    if (has(g_id, "saved")) {
        if (installed) {
            char dir[FLUX_MAX_PATH_LEN], record_dir[FLUX_MAX_PATH_LEN];
            snprintf(dir, sizeof(dir), HISTORY_DIR "/%d/saved/db/%s", g_id, pkg);
            snprintf(record_dir, sizeof(record_dir), "/var/lib/flux/installed/%s", pkg);
            mkdir(dir, 0700);
            copy_record(record_dir, dir);
        }
        if (save_files(installed ? pkg : NULL, coming, coming_count) != FLUX_ERR_NONE) {
            flux_warn("could not keep the files %s replaces: this command can't be undone", pkg);
            delete_tree(g_id, "saved");
        }
    }
    if (!known) record("before", pkg, installed ? info.version : "-");
}

void flux_history_after(const char *pkg, const char *version) {
    if (g_id) record("after", pkg, version);
}

typedef struct {
    char name[FLUX_MAX_NAME_LEN];
    char before[FLUX_MAX_VERSION_LEN];
    char after[FLUX_MAX_VERSION_LEN];
} change_t;

// what the command changed in the end: a tool installed for a build and removed after it is not there
static int read_changes(int id, change_t **out) {
    *out = NULL;
    char path[FLUX_MAX_PATH_LEN], line[FLUX_MAX_NAME_LEN + FLUX_MAX_VERSION_LEN + 4];
    entry_path(path, sizeof(path), id, "before");
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    change_t *list = calloc(FLUX_MAX_INSTALL_QUEUE, sizeof(*list));
    int count = 0;
    while (list && count < FLUX_MAX_INSTALL_QUEUE && fgets(line, sizeof(line), f)) {
        strip_newline(line);
        char *space = strchr(line, ' ');
        if (!space) continue;
        *space = '\0';
        change_t *c = &list[count];
        snprintf(c->name, sizeof(c->name), "%s", line);
        snprintf(c->before, sizeof(c->before), "%s", space + 1);
        if (!find_version(id, "after", c->name, 1, c->after, sizeof(c->after)))
            snprintf(c->after, sizeof(c->after), "?"); // cut short in the middle of this one
        if (strcmp(c->before, "-") == 0 && strcmp(c->after, "-") == 0) continue;
        count++;
    }
    fclose(f);
    *out = list;
    return count;
}

static void summary(const change_t *list, int count, char *out, size_t outlen) {
    int updated = 0, installed = 0, removed = 0;
    for (int i = 0; i < count; i++) {
        if (strcmp(list[i].before, "-") == 0) installed++;
        else if (strcmp(list[i].after, "-") == 0) removed++;
        else updated++;
    }
    const struct { int n; const char *what; } parts[] = {{updated, "updated"}, {installed, "installed"}, {removed, "removed"}};
    size_t used = 0;
    out[0] = '\0';
    for (int i = 0; i < 3; i++)
        if (parts[i].n > 0 && used < outlen)
            used += (size_t)snprintf(out + used, outlen - used, "%s%d %s", used ? ", " : "", parts[i].n, parts[i].what);
    if (!used) snprintf(out, outlen, "nothing");
}

// the last command not undone yet; undos themselves are not stepped over again, so two undos go two commands back
static int next_to_undo(void) {
    int ids[1024];
    int count = list_ids(ids, 1024);
    for (int i = 0; i < count; i++)
        if (!has(ids[i], "undone") && !has(ids[i], "undoes")) return ids[i];
    return 0;
}

int flux_history(int argc, char **argv, const char *usage) {
    if (argc > 1 || (argc == 1 && atoi(argv[0]) <= 0)) {
        flux_usage_error(usage);
        return FLUX_ERR_USAGE;
    }
    change_t *list = NULL;
    char date[32], command[256], text[96];
    if (argc == 1) {
        int id = atoi(argv[0]);
        if (!has(id, "date")) {
            flux_err("no command %d in the history", id);
            return FLUX_ERR_NOT_FOUND;
        }
        read_line(id, "date", date, sizeof(date));
        read_line(id, "command", command, sizeof(command));
        flux_action("%s  %s", date, command);
        int count = read_changes(id, &list);
        for (int i = 0; i < count; i++) {
            if (strcmp(list[i].before, "-") == 0) printf("  %s %s  installed\n", list[i].name, list[i].after);
            else if (strcmp(list[i].after, "-") == 0) printf("  %s %s  removed\n", list[i].name, list[i].before);
            else if (strcmp(list[i].before, list[i].after) == 0) printf("  %s %s  installed again\n", list[i].name, list[i].after);
            else printf("  %s %s -> %s\n", list[i].name, list[i].before, list[i].after);
        }
        free(list);
        return FLUX_ERR_NONE;
    }

    int ids[1024];
    int count = list_ids(ids, 1024), next = next_to_undo();
    if (count == 0) {
        flux_ok("nothing installed, updated or removed since flux keeps a history");
        return FLUX_ERR_NONE;
    }
    for (int i = (count > 20 ? 20 : count) - 1; i >= 0; i--) {
        read_line(ids[i], "date", date, sizeof(date));
        read_line(ids[i], "command", command, sizeof(command));
        int changes = read_changes(ids[i], &list);
        summary(list, changes, text, sizeof(text));
        free(list);
        printf("%5d  %s  %-40.60s  %s%s\n", ids[i], date, command, text,
               has(ids[i], "undone") ? "  (undone)" : ids[i] == next && has(ids[i], "saved") ? "  ('flux undo' reverts it)" : "");
    }
    return FLUX_ERR_NONE;
}

static int saved_files(int id, const char *pkg, char files[][FLUX_MAX_PATH_LEN], const char **ptrs) {
    char path[FLUX_MAX_PATH_LEN];
    snprintf(path, sizeof(path), HISTORY_DIR "/%d/saved/db/%s/files", id, pkg);
    FILE *f = fopen(path, "r");
    int count = 0;
    while (f && count < FLUX_MAX_INSTALLED_FILES && fgets(files[count], FLUX_MAX_PATH_LEN, f)) {
        strip_newline(files[count]);
        ptrs[count] = files[count];
        count++;
    }
    if (f) fclose(f);
    return count;
}

// the files go back the way a new version comes: edits made to /etc since are kept, and what only the newer one had goes
static int revert(int id, const change_t *list, int count) {
    char root[FLUX_MAX_PATH_LEN], dir[FLUX_MAX_PATH_LEN], installed[FLUX_MAX_PATH_LEN];
    entry_path(root, sizeof(root), id, "saved/files");
    char (*files)[FLUX_MAX_PATH_LEN] = malloc((size_t)FLUX_MAX_INSTALLED_FILES * FLUX_MAX_PATH_LEN);
    const char **ptrs = malloc((size_t)FLUX_MAX_INSTALLED_FILES * sizeof(char *));
    int err = files && ptrs ? FLUX_ERR_NONE : FLUX_ERR_GENERAL;

    for (int i = 0; i < count && err == FLUX_ERR_NONE; i++) {
        flux_history_before(list[i].name, NULL, 0);
        if (strcmp(list[i].before, "-") == 0) continue;
        char kept[64][FLUX_MAX_PATH_LEN];
        int kept_count = 0;
        flux_protect_conffiles(list[i].name, root, ptrs, saved_files(id, list[i].name, files, ptrs), kept, 64, &kept_count);
        for (int k = 0; k < kept_count; k++)
            flux_warn("%s: kept your changes to %s, the older version is saved as %s.apk-new", list[i].name, kept[k], kept[k]);
    }
    if (err == FLUX_ERR_NONE) err = put_back(root, 0);

    for (int i = 0; i < count && err == FLUX_ERR_NONE; i++) {
        if (strcmp(list[i].before, "-") == 0) continue;
        flux_pkg_info_t info;
        memset(&info, 0, sizeof(info));
        snprintf(info.name, sizeof(info.name), "%s", list[i].name);
        snprintf(info.version, sizeof(info.version), "%s", list[i].before);
        err = flux_db_register(&info, ptrs, saved_files(id, list[i].name, files, ptrs));
        // its own record, not one made from the files as they are: one edited before the command must still count as edited
        snprintf(dir, sizeof(dir), HISTORY_DIR "/%d/saved/db/%s", id, list[i].name);
        snprintf(installed, sizeof(installed), "/var/lib/flux/installed/%s", list[i].name);
        copy_record(dir, installed);
    }
    for (int i = 0; i < count && err == FLUX_ERR_NONE; i++)
        if (strcmp(list[i].before, "-") == 0 && flux_db_is_installed(list[i].name)) flux_db_remove(list[i].name);
    // a file that changed hands went with the package that had it last
    if (err == FLUX_ERR_NONE) err = put_back(root, 1);
    free(files);
    free(ptrs);
    return err;
}

int flux_undo(int argc, char **argv, const char *usage) {
    int yes = argc == 1 && strcmp(argv[0], "-y") == 0;
    if (argc > 1 || (argc == 1 && !yes)) {
        flux_usage_error(usage);
        return FLUX_ERR_USAGE;
    }
    int id = next_to_undo();
    if (!id) {
        flux_ok("nothing to undo");
        return FLUX_ERR_NONE;
    }
    char date[32], command[256], text[96];
    read_line(id, "date", date, sizeof(date));
    read_line(id, "command", command, sizeof(command));
    if (!has(id, "saved")) {
        flux_err("'%s' (%s) can't be undone: the versions it replaced were not kept (the last %d are)", command, date, HISTORY_SAVED);
        return FLUX_ERR_NOT_FOUND;
    }
    change_t *list = NULL;
    int count = read_changes(id, &list);
    summary(list, count, text, sizeof(text));
    flux_action("Undoing '%s' (%s): %s", command, date, text);
    for (int i = 0; i < count; i++) {
        if (flux_is_held(list[i].name)) {
            flux_err("%s is held - run 'sudo flux unhold %s' first", list[i].name, list[i].name);
            free(list);
            return FLUX_ERR_DEPENDENCY;
        }
        if (strcmp(list[i].before, "-") == 0) printf("  %s %s  will be removed\n", list[i].name, list[i].after);
        else if (strcmp(list[i].after, "-") == 0) printf("  %s %s  comes back\n", list[i].name, list[i].before);
        else printf("  %s %s -> %s\n", list[i].name, list[i].after, list[i].before);
    }
    if (!yes) {
        printf("\nProceed? [Y/n] ");
        fflush(stdout);
        char answer[8] = {0};
        if (!fgets(answer, sizeof(answer), stdin) || answer[0] == 'n' || answer[0] == 'N') {
            printf("Aborted.\n");
            free(list);
            return FLUX_ERR_NONE;
        }
    }

    g_undoing = id;
    int err = revert(id, list, count);
    free(list);
    if (err != FLUX_ERR_NONE) {
        flux_err("could not put everything back - 'sudo flux undo' tries again");
        return err;
    }
    write_line(id, "undone", "w", "");
    delete_tree(id, "saved");
    flux_ok("undone");
    return FLUX_ERR_NONE;
}
