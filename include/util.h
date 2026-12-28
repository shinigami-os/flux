#ifndef UTIL_H
#define UTIL_H

#include "flux.h"
#include "alpine.h"
#include <stddef.h>

void flux_usage_error(const char *usage);

int flux_load_config(flux_config_t *config);

// sources, packages and builds, all handled as root: never under /tmp, where another user could make the folder first and
// swap a file between its check and its use
#define FLUX_BUILD_DIR "/var/cache/flux/build"
int flux_make_build_dir(void);
// everything cmd prints, without the final newline; fails when cmd does
int flux_read_command(const char *cmd, char *out, size_t outlen);
void strip_newline(char *s);
char *trim_left(char *s);
void trim_right(char *s);

int flux_db_register(const flux_pkg_info_t *info, const char **files, int file_count);
int flux_db_is_installed(const char *name);
int flux_db_register_base(const char *name, const char *version);
int flux_db_remove(const char *name);
void flux_run_triggers(void);
int flux_db_read_info(const char *name, flux_pkg_info_t *info);
int flux_db_set_auto_installed(const char *name, int auto_installed);
int flux_db_list_installed(char names[][FLUX_MAX_NAME_LEN], int max, int *count);
// held packages (flux hold): one name per line in /var/lib/flux/held
int flux_is_held(const char *name);
int flux_held_list(char names[][FLUX_MAX_NAME_LEN], int max, int *count);
int flux_held_set(const char *name, int held);
void flux_split_git_source(const char *url, char *out_url, size_t out_url_len,
                            char *out_ref, size_t out_ref_len);
int flux_resolve_git_remote_head(const char *url, const char *ref, char *out, size_t outlen);
// asks for the heads of every installed rolling package at once, for the calls of the above that follow
void flux_fetch_remote_heads(const flux_config_t *config);

// Ctrl-C while packages are installed. After flux_stop_begin() it no longer ends flux: what runs is cut short (its children
// get the same signal), and flux_stopped() tells the batch to end properly. Between hold and release, while the files of
// a package are changed, it waits instead; hold returns 1, holding nothing, when the batch was already told to stop
void flux_stop_begin(void);
void flux_stop_end(void);
int flux_stopped(void);
int flux_stop_hold(void);
void flux_stop_release(void);
// system(), which hides Ctrl-C from its caller, except between begin and end
int flux_system(const char *cmd);
int flux_autoremove_orphans(int *removed_count, int dry_run);

// the parsed form of one package's own declared runtime deps - either a kotodama recipe's rdeps,
// or an Alpine package's tokenized D: line. Building this is the expensive part (a disk read and
// a full parse_kotodama for a kira-* package, a tokenize pass for an Alpine one) - caching it once
// per package per pass instead of once per *comparison* is what turns autoremove's (and flux why's)
// old O(n^2) pile of re-parses into O(n)
typedef struct {
    int valid;    // false if the recipe/package lookup itself failed - treated as "declares nothing"
    int is_kira;
    char rdeps[FLUX_MAX_RDEPS][FLUX_MAX_NAME_LEN];
    alpine_dep_t tokens[ALPINE_MAX_TOKENS_PER_LINE];
    int token_count;
} pkg_dep_cache_t;

// only checks runtime deps, not build deps - see the matching comment on flux_autoremove_orphans'
// own use of this. pkg_name can be either a kira-* package (checked against its local kotodama
// runtime= list) or a plain Alpine-resolved package (checked against the real D: line from the
// cached Alpine index)
void build_dep_cache(const char *pkg_name, const flux_config_t *config, const alpine_repos_t *repos,
                      pkg_dep_cache_t *out);

// same matching rules build_dep_cache's callers rely on, just reading from an already-built
// cache instead of re-parsing/re-tokenizing pkg_cache's own source on every call
int cached_depends_on(const pkg_dep_cache_t *pkg_cache, const char *dep_name, const alpine_repos_t *repos);

// computes and writes checksums for any installed package that doesn't have a full set yet -
// every package predating flux_protect_conffiles has no baseline at all, so none of them are
// protected on their *next* upgrade either, until this has run once. Safe to run repeatedly -
// a package with a full, already-matching checksums file is left untouched.
int flux_backfill_checksums(int *backfilled_count);

typedef struct {
    char pkg[FLUX_MAX_NAME_LEN];
    char path[FLUX_MAX_PATH_LEN];
} flux_modified_file_t;

// every installed file whose live content no longer matches what its own package shipped -
// a system-wide "what have I changed" report, using the exact same checksums
// flux_protect_conffiles already relies on. A package with no recorded checksums yet (still
// pending a flux_backfill_checksums run, or an upgrade that writes fresh ones) has nothing to
// compare against and is silently skipped, same as flux_protect_conffiles does on an upgrade.
int flux_diff_modified_files(flux_modified_file_t *out, int max, int *count);

// true if name is routed to kotodama (Kira's own software); false routes to Alpine
int flux_is_kira_pkg(const char *name);
// kira-base's bootstrap layer (musl, static busybox, libkmod): never flux-managed, always there
int flux_is_from_base(const char *name);
// the names flux_install is given next come from a check and not from the user: each stays what it was, asked for or only a
// dependency (a missing one is a dependency)
void flux_install_keep_reasons(void);

// matches apk's own conffile handling: on an upgrade (pkg already installed), any /etc file whose
// live content no longer matches what pkg itself originally shipped was modified locally since
// install - rather than silently clobbering that edit, the incoming copy is renamed to
// "<path>.apk-new" inside destdir (so the following copy-to-root installs it there instead) and
// its original path is recorded into protected_out. A fresh install (pkg not yet installed) or a
// file nothing has touched since it was shipped is never protected - only genuine local edits are.
int flux_protect_conffiles(const char *pkg, const char *destdir, const char **paths, int path_count,
                            char protected_out[][FLUX_MAX_PATH_LEN], int max_protected, int *protected_count);

// true if any of `paths` is already owned by another installed package (pkg's own prior files don't count) with
// different content than the incoming one - matching apk's own tolerance, two packages legitimately shipping the
// same byte-identical file isn't a conflict, and neither is pkg overwriting a file owned by one of its own direct
// Alpine dependencies (direct_deps/direct_dep_count, may be NULL/0): e.g. mariadb-dev depends on and overlaps with
// mariadb-connector-c-dev's shared client headers, and the two sometimes drift out of byte-sync in Alpine edge -
// still fine, mariadb-dev's own copy is the one it was built to ship. staged_destdir is where the incoming files
// were already extracted to, so their content is available to compare. A kira-* package and an Alpine one never conflict:
// the first exists to stand in for the second. fills owner_out/colliding_path_out on collision
int flux_check_file_conflicts(const char *pkg, const char **paths, int path_count, const char *staged_destdir,
                               const char direct_deps[][ALPINE_MAX_NAME_LEN], int direct_dep_count,
                               char *owner_out, size_t owner_outlen,
                               char *colliding_path_out, size_t path_outlen);

// runs body as a temp shell script (optionally preceded by env_prefix); shared by kotodama's %post-install and Alpine's trigger scripts.
// strict_errors adds "set -e" - correct for kotodama hooks (documented, authored by us), wrong for Alpine's third-party
// pre/post-install scripts, which rely on their own "2>/dev/null" idempotent-failure idiom (e.g. "addgroup already exists")
// and would abort partway through under set -e even though they're written to tolerate exactly that
int flux_run_script(const char *body, const char *env_prefix, int strict_errors);

int flux_native_target(char *out, size_t outlen);
int flux_is_archive_name(const char *name);
int flux_extract_source(const char *fetched_path, const char *dest);
int flux_cache_key(const char *name, const char *version, const char *cflags, const char *target, char *out, size_t outlen);
int flux_cache_lookup(const char *key, char *path_out, size_t path_outlen);
// whether the cache here or the remote one has it, without downloading it; *size: 0 when it is here or unknown
int flux_cache_has(const char *key, long *size);
int flux_cache_url(const char *key, char *out, size_t outlen);
int flux_cache_lookup_local(const char *key, char *path_out, size_t path_outlen);
int flux_cache_store(const char *key, const char *destdir, const char *secret_key_path);
int flux_cache_verify(const char *path, const char *pub_path);

int flux_fetch_latest_git_tag(const char *repo_url, char *out, size_t outlen);
int flux_fetch_latest_kernel_version(const char *cache_url, char *out, size_t outlen);
// removes old kernels beyond --keep N (default 2), never the running one; also what `flux sys upgrade kernel` offers after an update
int flux_sys_clean_kernel(int argc, char **argv);

// clones/pulls the recipe repo (self-healing a pre-git tarball checkout), printing its own
// progress/ok. old_head_out/have_old_head_out reflect the repo's HEAD *before* this pull, so a
// caller can git-diff against it to see which kotodama recipes just changed; both are untouched
// (have_old_head_out left at whatever the caller passed in) when the repo didn't exist yet.
int flux_sync_recipe_repo(flux_config_t *config, char *old_head_out, size_t old_head_len, int *have_old_head_out);

// shared by 'flux check' and 'flux upgrade': syncs the recipe repo + Alpine index, then fills
// outdated with every installed package that has a newer kotodama version, a newer Alpine
// version, or (for a floating git+ source) a newer upstream commit - printing a table per
// category along the way, same output either command already showed under the old 'flux update'
// "name=version ..." of the recipe's rebuild_on, empty without one. With `repos`, the version each package will have once
// this run has upgraded it; without, the installed one
void flux_rebuild_stamp(const flux_recipe_t *recipe, const alpine_repos_t *repos, char *out, size_t outlen);
// the binary cache key of a recipe: name, version, cflags and the stamp above
int flux_recipe_cache_key(const flux_recipe_t *recipe, const alpine_repos_t *repos, const char *target, char *out, size_t outlen);
int flux_collect_package_updates(flux_config_t *config, char outdated[][FLUX_MAX_NAME_LEN], int max, int *count);
// what the last 'flux check' found, saved for 'flux upgrade' (name, tab, new version per line)
#define FLUX_UPDATES_PATH "/var/lib/flux/updates"
int flux_read_found_updates(char names[][FLUX_MAX_NAME_LEN], char versions[][FLUX_MAX_VERSION_LEN], int max);
// what the last 'flux sys check' run as root found (flux|base|kernel, current version, new version, tabs between), for the
// desktop's Settings; an upgrade takes its own line out
#define FLUX_SYS_UPDATES_PATH "/var/lib/flux/sys-updates"
void flux_sys_update_done(const char *name);
// says what waits for a restart, one name per line; /run is empty again after it
#define FLUX_RESTART_PATH "/run/flux-restart"
void flux_restart_needed(const char *name);
int flux_update_grub(void); // FLUX_ERR_NOT_FOUND without GRUB
void flux_found_update_version(const char *name, char *out, size_t outlen);
// on a terminal, one line with the programs that still run files flux has replaced
void flux_print_restart(void);

// The Line's colors
#define FLUX_RESET  "\033[0m"
#define FLUX_ACCENT flux_accent()
#define FLUX_BRIGHT "\033[1;38;2;236;232;225m"
#define FLUX_TEXT   "\033[38;2;236;232;225m"
#define FLUX_MUTED  "\033[38;2;156;150;140m"
#define FLUX_FAINT  "\033[38;2;119;113;106m"
#define FLUX_GREY   "\033[38;2;90;84;76m"
#define FLUX_GREEN  "\033[38;2;108;196;149m"
#define FLUX_AMBER  "\033[38;2;232;176;75m"
#define FLUX_RED    "\033[38;2;239;122;94m"

const char *flux_accent(void);     // the one chosen in The Line, else Kira's violet
const char *flux_line_red(void);   // FLUX_RED, or a stronger one next to an accent that looks like it
int flux_colors_enabled(void);
const char *flux_color(const char *color); // color, or "" when stdout gets none
void flux_set_quiet(int on);   // suppresses flux_step/flux_action/flux_ok during a batch without a live area
void flux_ok(const char *fmt, ...);
void flux_warn(const char *fmt, ...);
void flux_note(const char *fmt, ...); // a warning for the log only, when there is a live area
void flux_err(const char *fmt, ...);

// UI toolkit: consistent styled output across every command, nala-style
void flux_action(const char *fmt, ...);   // bold top-level header, e.g. "Installing nouveau-firmware 20260810"
void flux_step(const char *fmt, ...);     // indented in-progress sub-step under an action
int  flux_term_width(void);               // current terminal width, or 72 if not a tty
void flux_rule(void);                     // a full-width horizontal divider

typedef struct {
    char col1[FLUX_MAX_NAME_LEN];
    char col2[104]; // wide enough for "old -> new" version pairs (Alpine's -rN versions run longer than kotodama's)
} flux_table_row_t;

// prints a bordered two-column table (e.g. package name / version)
void flux_print_table(const char *title, const flux_table_row_t *rows, int count);

typedef struct {
    char col1[FLUX_MAX_NAME_LEN];
    char col2[104];
} flux_grid_item_t;

// reflows items into 1-3 columns (whichever fit the terminal width), column-major like `ls -C`,
// instead of flux_print_table's one row per line - for confirmation lists that can run to hundreds
// of entries. footer (may be NULL) prints as its own line below the closing rule.
void flux_print_grid(const char *title, const flux_grid_item_t *items, int count, const char *footer);

double flux_now_seconds(void);            // monotonic-ish wall clock for elapsed-time summaries

int flux_download(const char *url, const char *dest);

typedef struct {
    char url[FLUX_MAX_URL_LEN];
    char dest[FLUX_MAX_PATH_LEN];
    long known_size; // >0 if the caller already knows the size (skips the HEAD probe); 0 = probe it
} flux_download_item_t;

int flux_download_batch(const flux_download_item_t *items, int count); // several files at once
void flux_cache_items(const char *key, const char *url, long size, flux_download_item_t items[2]);

#endif