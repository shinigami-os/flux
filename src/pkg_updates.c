#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "../include/flux.h"
#include "../include/util.h"
#include "../include/parser.h"
#include "../include/alpine.h"
#include "../include/ui.h"

static void print_found(const char *title, const flux_table_row_t *rows, int count) {
    int live = flux_ui_pause();
    printf("\n");
    flux_print_table(title, rows, count);
    if (live) flux_ui_resume();
}

static int get_git_head(const char *repo_path, char *out, size_t outlen) {
    char cmd[FLUX_MAX_PATH_LEN + 32];
    snprintf(cmd, sizeof(cmd), "git -C \"%s\" rev-parse HEAD", repo_path);
    if (flux_read_command(cmd, out, outlen) != FLUX_ERR_NONE) return FLUX_ERR_GENERAL;
    return strlen(out) > 0 ? FLUX_ERR_NONE : FLUX_ERR_GENERAL;
}

void flux_rebuild_stamp(const flux_recipe_t *recipe, const alpine_repos_t *repos, char *out, size_t outlen) {
    out[0] = '\0';
    for (int i = 0; i < FLUX_MAX_REBUILD_ON && recipe->rebuild_on[i][0] != '\0'; i++) {
        const char *name = recipe->rebuild_on[i];
        flux_pkg_info_t info;
        int installed = (flux_db_read_info(name, &info) == FLUX_ERR_NONE);
        const alpine_pkg_t *p = NULL;
        if (repos && (!installed || strcmp(info.source, "alpine") == 0))
            p = alpine_repos_find_by_name(repos, name, NULL);

        size_t used = strlen(out);
        snprintf(out + used, outlen - used, "%s%s=%s", used ? " " : "", name,
                 p ? p->version : installed ? info.version : "");
    }
}

int flux_recipe_cache_key(const flux_recipe_t *recipe, const alpine_repos_t *repos, const char *target, char *out, size_t outlen) {
    char stamp[FLUX_MAX_STAMP_LEN];
    flux_rebuild_stamp(recipe, repos, stamp, sizeof(stamp));
    char flags[FLUX_MAX_CFLAGS_LEN + FLUX_MAX_STAMP_LEN + 2];
    snprintf(flags, sizeof(flags), "%s%s%s", recipe->cflags, stamp[0] ? "|" : "", stamp);
    return flux_cache_key(recipe->name, recipe->version, flags, target, out, outlen);
}

// a package whose rebuild_on moved (Qt, say) is rebuilt even though its recipe did not change
// what this check found, with the version each one goes to: written to FLUX_UPDATES_PATH for 'flux upgrade'
static char g_found_names[FLUX_MAX_INSTALL_QUEUE][FLUX_MAX_NAME_LEN];
static char g_found_versions[FLUX_MAX_INSTALL_QUEUE][FLUX_MAX_VERSION_LEN];
static int g_found_count = 0;

static void note_update(const char *name, const char *version) {
    if (g_found_count >= FLUX_MAX_INSTALL_QUEUE) return;
    strncpy(g_found_names[g_found_count], name, FLUX_MAX_NAME_LEN - 1);
    strncpy(g_found_versions[g_found_count], version, FLUX_MAX_VERSION_LEN - 1);
    g_found_count++;
}

static void collect_rebuilds(const flux_config_t *config, const alpine_repos_t *repos,
                             char outdated[][FLUX_MAX_NAME_LEN], int max, int *count) {
    char names[FLUX_MAX_INSTALL_QUEUE][FLUX_MAX_NAME_LEN];
    int n = 0;
    if (flux_db_list_installed(names, FLUX_MAX_INSTALL_QUEUE, &n) != FLUX_ERR_NONE) return;

    flux_table_row_t rows[FLUX_MAX_INSTALL_QUEUE];
    int rows_count = 0;

    for (int i = 0; i < n && *count < max; i++) {
        flux_pkg_info_t info;
        if (flux_db_read_info(names[i], &info) != FLUX_ERR_NONE) continue;
        if (flux_is_held(names[i])) continue;
        if (strcmp(info.source, "kotodama") != 0) continue;

        char koto_path[FLUX_MAX_PATH_LEN * 2 + 16];
        snprintf(koto_path, sizeof(koto_path), "%s/%s/kotodama", config->local_repo_path, names[i]);
        flux_recipe_t recipe;
        memset(&recipe, 0, sizeof(recipe));
        if (parse_kotodama(&recipe, koto_path) != FLUX_ERR_NONE) continue;

        char stamp[FLUX_MAX_STAMP_LEN];
        flux_rebuild_stamp(&recipe, repos, stamp, sizeof(stamp));
        if (stamp[0] == '\0' || strcmp(stamp, info.built_with) == 0) continue;

        int already_listed = 0;
        for (int j = 0; j < *count; j++)
            if (strcmp(outdated[j], names[i]) == 0) { already_listed = 1; break; }
        if (already_listed) continue;

        strncpy(rows[rows_count].col1, names[i], FLUX_MAX_NAME_LEN - 1);
        snprintf(rows[rows_count].col2, sizeof(rows[rows_count].col2), "for %.96s", stamp);
        rows_count++;
        note_update(names[i], info.version);
        strncpy(outdated[*count], names[i], FLUX_MAX_NAME_LEN - 1);
        (*count)++;
    }

    if (rows_count > 0) {
        char title[64];
        snprintf(title, sizeof(title), "%d rebuild%s needed", rows_count, rows_count == 1 ? "" : "s");
        print_found(title, rows, rows_count);
    }
}

// compares each installed kotodama package's recorded version against its recipe - looking at the installed set rather than at what the last sync changed means an update is still reported when the recipe repo was already pulled by an earlier run
static int collect_kotodama_updates(const flux_config_t *config, char outdated[][FLUX_MAX_NAME_LEN], int max, int *count) {
    char names[FLUX_MAX_INSTALL_QUEUE][FLUX_MAX_NAME_LEN];
    int n = 0;
    if (flux_db_list_installed(names, FLUX_MAX_INSTALL_QUEUE, &n) != FLUX_ERR_NONE) return FLUX_ERR_GENERAL;

    flux_table_row_t rows[FLUX_MAX_INSTALL_QUEUE];
    for (int i = 0; i < n && *count < max; i++) {
        flux_pkg_info_t info;
        if (flux_db_read_info(names[i], &info) != FLUX_ERR_NONE) continue;
        if (flux_is_held(names[i])) continue;
        if (strcmp(info.source, "kotodama") != 0) continue;

        char koto_path[FLUX_MAX_PATH_LEN * 2 + 16];
        snprintf(koto_path, sizeof(koto_path), "%s/%s/kotodama", config->local_repo_path, names[i]);
        flux_recipe_t recipe;
        memset(&recipe, 0, sizeof(recipe));
        if (parse_kotodama(&recipe, koto_path) != FLUX_ERR_NONE) continue;

        if (recipe.version[0] == '\0' || strcmp(info.version, recipe.version) == 0) continue;

        strncpy(rows[*count].col1, names[i], FLUX_MAX_NAME_LEN - 1);
        snprintf(rows[*count].col2, sizeof(rows[*count].col2), "%s -> %s", info.version, recipe.version);
        note_update(names[i], recipe.version);
        strncpy(outdated[*count], names[i], FLUX_MAX_NAME_LEN - 1);
        (*count)++;
    }

    if (*count > 0) {
        char title[64];
        snprintf(title, sizeof(title), "%d update%s available", *count, *count == 1 ? "" : "s");
        print_found(title, rows, *count);
    }
    return FLUX_ERR_NONE;
}

// compares each installed alpine-sourced package's recorded version against the just-synced index - "update available" should only mean something for packages on this system
static void collect_alpine_updates(const alpine_repos_t *repos, char outdated[][FLUX_MAX_NAME_LEN], int max, int *count) {
    char names[FLUX_MAX_INSTALL_QUEUE][FLUX_MAX_NAME_LEN];
    int n = 0;
    if (flux_db_list_installed(names, FLUX_MAX_INSTALL_QUEUE, &n) != FLUX_ERR_NONE) return;

    flux_table_row_t rows[FLUX_MAX_INSTALL_QUEUE];
    int rows_count = 0;

    for (int i = 0; i < n && *count < max; i++) {
        flux_pkg_info_t info;
        if (flux_db_read_info(names[i], &info) != FLUX_ERR_NONE) continue;
        if (flux_is_held(names[i])) continue;
        if (strcmp(info.source, "alpine") != 0) continue; // empty/"kotodama" handled by the git-diff based check above

        const alpine_pkg_t *p = alpine_repos_find_by_name(repos, names[i], NULL);
        if (!p || strcmp(info.version, p->version) == 0) continue;

        strncpy(rows[rows_count].col1, names[i], FLUX_MAX_NAME_LEN - 1);
        snprintf(rows[rows_count].col2, sizeof(rows[rows_count].col2), "%s -> %s", info.version, p->version);
        rows_count++;
        note_update(names[i], p->version);
        strncpy(outdated[*count], names[i], FLUX_MAX_NAME_LEN - 1);
        (*count)++;
    }

    if (rows_count > 0) {
        char title[64];
        snprintf(title, sizeof(title), "%d Alpine update%s available", rows_count, rows_count == 1 ? "" : "s");
        print_found(title, rows, rows_count);
    }
}

// a floating git+URL#branch source (no sha256 pin) never gets its own kotodama version
// bumped just because upstream moved, so the git-diff based check above never sees it -
// this is the only place that actually notices a rolling source like Sleex has moved on
static void collect_floating_git_updates(const flux_config_t *config,
                                          char outdated[][FLUX_MAX_NAME_LEN], int max, int *count) {
    char names[FLUX_MAX_INSTALL_QUEUE][FLUX_MAX_NAME_LEN];
    int n = 0;
    if (flux_db_list_installed(names, FLUX_MAX_INSTALL_QUEUE, &n) != FLUX_ERR_NONE) return;

    flux_table_row_t rows[FLUX_MAX_INSTALL_QUEUE];
    int rows_count = 0;
    flux_fetch_remote_heads(config);

    for (int i = 0; i < n && *count < max; i++) {
        flux_pkg_info_t info;
        if (flux_db_read_info(names[i], &info) != FLUX_ERR_NONE) continue;
        if (flux_is_held(names[i])) continue;
        if (strcmp(info.source, "kotodama") != 0) continue;

        char koto_path[FLUX_MAX_PATH_LEN * 2 + 16];
        snprintf(koto_path, sizeof(koto_path), "%s/%s/kotodama", config->local_repo_path, names[i]);
        flux_recipe_t recipe;
        memset(&recipe, 0, sizeof(recipe));
        if (parse_kotodama(&recipe, koto_path) != FLUX_ERR_NONE) continue;
        if (strncmp(recipe.url, "git+", 4) != 0 || strlen(recipe.sha256) > 0) continue;

        char git_url[512], git_ref[256], remote_head[65] = {0};
        flux_split_git_source(recipe.url, git_url, sizeof(git_url), git_ref, sizeof(git_ref));
        if (flux_resolve_git_remote_head(git_url, git_ref, remote_head, sizeof(remote_head)) != 0) continue;
        if (strcmp(remote_head, info.git_commit) == 0) continue;

        int already_listed = 0;
        for (int j = 0; j < *count; j++)
            if (strcmp(outdated[j], names[i]) == 0) { already_listed = 1; break; }
        if (already_listed) continue;

        strncpy(rows[rows_count].col1, names[i], FLUX_MAX_NAME_LEN - 1);
        snprintf(rows[rows_count].col2, sizeof(rows[rows_count].col2), "%.8s -> %.8s", info.git_commit, remote_head);
        rows_count++;
        char short_head[9];
        snprintf(short_head, sizeof(short_head), "%.7s", remote_head);
        note_update(names[i], short_head);
        strncpy(outdated[*count], names[i], FLUX_MAX_NAME_LEN - 1);
        (*count)++;
    }

    if (rows_count > 0) {
        char title[64];
        snprintf(title, sizeof(title), "%d rolling update%s available", rows_count, rows_count == 1 ? "" : "s");
        print_found(title, rows, rows_count);
    }
}

// whether a recipe's runtime dependency is there, a name another package provides ("ninja" is samurai) included. What no
// index knows can't be installed either: not reported
static int is_there(const char *dep, const alpine_repos_t *repos, const char **version) {
    if (flux_db_is_installed(dep) || flux_is_held(dep)) return 1;
    if (flux_is_kira_pkg(dep)) return 0;
    const alpine_pkg_t *p = repos ? alpine_repos_find_by_name(repos, dep, NULL) : NULL;
    if (!p && repos) p = alpine_repos_find_provider(repos, dep, NULL);
    if (!p || flux_db_is_installed(p->name) || flux_is_from_base(p->name)) return 1;
    *version = p->version;
    return 0;
}

// a dependency that failed (a download cut in the middle) while the package that wants it went in: that one is current, so
// nothing else here would ever bring the missing one back
static void collect_missing_deps(const flux_config_t *config, const alpine_repos_t *repos,
                                 char outdated[][FLUX_MAX_NAME_LEN], int max, int *count) {
    char names[FLUX_MAX_INSTALL_QUEUE][FLUX_MAX_NAME_LEN];
    int n = 0;
    if (flux_db_list_installed(names, FLUX_MAX_INSTALL_QUEUE, &n) != FLUX_ERR_NONE) return;

    flux_table_row_t rows[FLUX_MAX_INSTALL_QUEUE];
    int rows_count = 0;

    for (int i = 0; i < n; i++) {
        if (!flux_is_kira_pkg(names[i]) || flux_is_held(names[i])) continue;
        char koto_path[FLUX_MAX_PATH_LEN * 2 + 16];
        snprintf(koto_path, sizeof(koto_path), "%s/%s/kotodama", config->local_repo_path, names[i]);
        flux_recipe_t recipe;
        memset(&recipe, 0, sizeof(recipe));
        if (parse_kotodama(&recipe, koto_path) != FLUX_ERR_NONE) continue;

        for (int d = 0; d < FLUX_MAX_RDEPS && *count < max; d++) {
            const char *dep = recipe.rdeps[d];
            const char *version = "";
            if (dep[0] == '\0' || is_there(dep, repos, &version)) continue;
            int already_listed = 0;
            for (int j = 0; j < *count; j++)
                if (strcmp(outdated[j], dep) == 0) { already_listed = 1; break; }
            if (already_listed) continue;

            flux_recipe_t missing;
            if (flux_is_kira_pkg(dep)) {
                snprintf(koto_path, sizeof(koto_path), "%s/%s/kotodama", config->local_repo_path, dep);
                memset(&missing, 0, sizeof(missing));
                if (parse_kotodama(&missing, koto_path) != FLUX_ERR_NONE) continue;
                version = missing.version[0] ? missing.version : "latest";
            }
            snprintf(rows[rows_count].col1, sizeof(rows[rows_count].col1), "%s", dep);
            snprintf(rows[rows_count].col2, sizeof(rows[rows_count].col2), "%s, wanted by %s", version, names[i]);
            rows_count++;
            note_update(dep, version);
            strncpy(outdated[*count], dep, FLUX_MAX_NAME_LEN - 1);
            (*count)++;
        }
    }

    if (rows_count > 0) {
        char title[64];
        snprintf(title, sizeof(title), "%d missing dependenc%s", rows_count, rows_count == 1 ? "y" : "ies");
        print_found(title, rows, rows_count);
    }
}

int flux_sync_recipe_repo(flux_config_t *config, char *old_head_out, size_t old_head_len, int *have_old_head_out) {
    char git_dir[FLUX_MAX_PATH_LEN + 8];
    snprintf(git_dir, sizeof(git_dir), "%s/.git", config->local_repo_path);
    struct stat st;

    if (stat(git_dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        // self-heals a leftover tarball checkout from before git existed
        if (system("command -v git >/dev/null 2>&1") == 0) {
            flux_step("cloning recipe repo...");

            char cmd[FLUX_MAX_PATH_LEN * 2 + FLUX_MAX_URL_LEN + 64];
            snprintf(cmd, sizeof(cmd),
                    "rm -rf \"%s\" && git clone --depth 1 \"%s\" \"%s\"",
                    config->local_repo_path, FLUX_RECIPES_REPO_URL, config->local_repo_path);
            if (system(cmd) != 0) {
                flux_err("failed to clone recipe repo");
                return FLUX_ERR_NETWORK;
            }
        } else {
            flux_step("downloading recipe repo...");

            char tmp_tar[FLUX_MAX_PATH_LEN];
            if (flux_make_build_dir() != FLUX_ERR_NONE) return FLUX_ERR_GENERAL;
            snprintf(tmp_tar, sizeof(tmp_tar), FLUX_BUILD_DIR "/flux-recipes.tar.gz");

            char archive_url[FLUX_MAX_URL_LEN + 32];
            snprintf(archive_url, sizeof(archive_url), "%s/archive/refs/heads/%s.tar.gz", FLUX_RECIPES_REPO_URL, FLUX_RECIPES_BRANCH);
            if (flux_download(archive_url, tmp_tar) != FLUX_ERR_NONE) {
                flux_err("failed to download recipe repo");
                return FLUX_ERR_NETWORK;
            }

            char cmd[FLUX_MAX_PATH_LEN * 2 + FLUX_MAX_URL_LEN + 64];
            snprintf(cmd, sizeof(cmd),
                    "mkdir -p \"%s\" && tar -xf \"%s\" -C \"%s\" --strip-components=1",
                    config->local_repo_path, tmp_tar, config->local_repo_path);
            if (system(cmd) != 0) {
                flux_err("failed to extract recipe repo");
                remove(tmp_tar);
                return FLUX_ERR_GENERAL;
            }

            remove(tmp_tar);
        }
    } else {
        *have_old_head_out = (get_git_head(config->local_repo_path, old_head_out, old_head_len) == FLUX_ERR_NONE);

        flux_step("syncing recipe repo...");

        char cmd[FLUX_MAX_PATH_LEN + 32];
        snprintf(cmd, sizeof(cmd), "git -C \"%s\" pull", config->local_repo_path);

        if (system(cmd) != 0) {
            flux_err("failed to sync recipe repo");
            return FLUX_ERR_NETWORK;
        }
    }
    flux_ok("recipe repo up to date");
    return FLUX_ERR_NONE;
}

int flux_collect_package_updates(flux_config_t *config, char outdated[][FLUX_MAX_NAME_LEN], int max, int *count) {
    *count = 0;
    g_found_count = 0;

    flux_ui_phase("looking for new recipes", 0);
    char old_head[64] = {0};
    int have_old_head = 0;
    if (flux_sync_recipe_repo(config, old_head, sizeof(old_head), &have_old_head) != FLUX_ERR_NONE)
        return FLUX_ERR_NETWORK;

    collect_kotodama_updates(config, outdated, max, count);

    char arch[ALPINE_MAX_ARCH_LEN];
    alpine_repos_t alpine_repos;
    int have_alpine_repos = 0;
    if (alpine_arch_from_target(config->package_target, arch, sizeof(arch)) == FLUX_ERR_NONE) {
        flux_ui_phase("fetching the Alpine index", 0);
        flux_step("syncing Alpine package index...");
        if (alpine_repos_sync(config, arch, &alpine_repos) == FLUX_ERR_NONE) {
            have_alpine_repos = 1;
            flux_ok("Alpine package index up to date");
            collect_alpine_updates(&alpine_repos, outdated, max, count);
        } else {
            flux_warn("failed to sync Alpine package index");
        }
    }

    flux_ui_phase("asking the rolling sources", 0);
    flux_step("checking rolling git sources...");
    collect_floating_git_updates(config, outdated, max, count);
    collect_rebuilds(config, have_alpine_repos ? &alpine_repos : NULL, outdated, max, count);
    collect_missing_deps(config, have_alpine_repos ? &alpine_repos : NULL, outdated, max, count);

    if (have_alpine_repos) alpine_repos_free(&alpine_repos);

    char held[FLUX_MAX_INSTALL_QUEUE][FLUX_MAX_NAME_LEN];
    int held_count = 0;
    flux_held_list(held, FLUX_MAX_INSTALL_QUEUE, &held_count);
    int live = held_count > 0 && flux_ui_pause();
    for (int i = 0; i < held_count; i++)
        flux_step("%s is held: not checked ('sudo flux unhold %s' to let flux update it)", held[i], held[i]);

    if (live) flux_ui_resume();

    // what 'flux upgrade' installs, without checking again
    FILE *f = fopen(FLUX_UPDATES_PATH ".new", "w");
    if (f) {
        for (int i = 0; i < g_found_count; i++)
            fprintf(f, "%s\t%s\n", g_found_names[i], g_found_versions[i]);
        if (fclose(f) != 0 || rename(FLUX_UPDATES_PATH ".new", FLUX_UPDATES_PATH) != 0)
            flux_warn("could not save the updates for 'flux upgrade'");
    }
    return FLUX_ERR_NONE;
}

// the last check's findings (FLUX_UPDATES_PATH): -1 when no check was saved
int flux_read_found_updates(char names[][FLUX_MAX_NAME_LEN], char versions[][FLUX_MAX_VERSION_LEN], int max) {
    FILE *f = fopen(FLUX_UPDATES_PATH, "r");
    if (!f) return -1;
    int count = 0;
    char line[FLUX_MAX_NAME_LEN + FLUX_MAX_VERSION_LEN + 8];
    while (count < max && fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';
        char *tab = strchr(line, '\t');
        if (!tab || tab == line) continue;
        *tab = '\0';
        snprintf(names[count], FLUX_MAX_NAME_LEN, "%s", line);
        if (versions) snprintf(versions[count], FLUX_MAX_VERSION_LEN, "%s", tab + 1);
        count++;
    }
    fclose(f);
    return count;
}

// the version the last check found for `name`, "" if none
void flux_found_update_version(const char *name, char *out, size_t outlen) {
    out[0] = '\0';
    char names[FLUX_MAX_INSTALL_QUEUE][FLUX_MAX_NAME_LEN];
    char versions[FLUX_MAX_INSTALL_QUEUE][FLUX_MAX_VERSION_LEN];
    int n = flux_read_found_updates(names, versions, FLUX_MAX_INSTALL_QUEUE);
    for (int i = 0; i < n; i++)
        if (strcmp(names[i], name) == 0) { snprintf(out, outlen, "%s", versions[i]); return; }
}
