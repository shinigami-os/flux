#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <errno.h>
#include <unistd.h>
#include <time.h>
#include "../include/flux.h"
#include "../include/util.h"
#include "../include/parser.h"
#include "../include/alpine.h"
#include "../include/sha256.h"
#include "../include/history.h"
#include "../include/ui.h"

static int g_auto_installed = 0;
static int g_yes = 0;
static int g_force = 0;
static int g_flatpak = 0;
// set only by run_install's per-package recursive calls: dependency
// resolution + the summary table + the confirmation prompt already happened
// once for the whole batch, so each individual call should skip doing its
// own - kept separate from g_auto_installed, which still has to reflect
// whether THIS package was a root request or a pulled-in dep (DB bookkeeping
// for `flux autoremove`, and the "Installing" vs "installing dependency" header)
static int g_skip_deps = 0;
static int g_verbose = 0;
static int g_keep_reasons = 0; // see flux_install_keep_reasons()
static int g_keep_build_deps = 0;
static int g_scripts_ok = 0; // "a" to the question about a package's scripts: yes to all of them
// set right before installing a resolved queue, so try_alpine_install() reuses the index that walk already loaded instead of refetching it per package
static alpine_repos_t *g_active_repos = NULL;
// the batch being installed, and how far it is
static const flux_install_queue_t *g_queue = NULL;
static int g_queue_at = 0;
// the installed packages it replaces by others, see find_replaced()
#define MAX_REPLACED 32
static struct { char name[ALPINE_MAX_NAME_LEN], by[ALPINE_MAX_NAME_LEN]; } g_replaced[MAX_REPLACED];
static int g_replaced_count = 0;

void flux_install_keep_reasons(void) { g_keep_reasons = 1; }

static int only_a_dependency(const char *name) {
    flux_pkg_info_t info;
    return g_keep_reasons && (flux_db_read_info(name, &info) != FLUX_ERR_NONE || info.auto_installed);
}

static int run_install(int argc, char **argv, const char *usage, flux_config_t *config);
int flux_install(int argc, char **argv, const char *usage);

// returns FLUX_ERR_NOT_FOUND if flatpak is unusable or nothing matched, so the caller falls through to its own "no recipe found" error
static int try_flatpak_fallback(const char *pkg) {
    if (flux_system("command -v flatpak >/dev/null 2>&1") != 0)
        return FLUX_ERR_NOT_FOUND;

    // remote-ls + grep works without a synced local appstream cache, unlike the otherwise more natural `flatpak search`
    char cmd[512];
    snprintf(cmd, sizeof(cmd),
        "flatpak remote-ls flathub --app --columns=application 2>/dev/null | grep -i \"%s\" | head -5",
        pkg);
    FILE *f = popen(cmd, "r");
    if (!f) return FLUX_ERR_NOT_FOUND;

    char matches[5][256];
    int n = 0;
    while (n < 5 && fgets(matches[n], sizeof(matches[n]), f)) {
        strip_newline(matches[n]);
        if (strlen(matches[n]) > 0) n++;
    }
    pclose(f);

    if (n == 0) return FLUX_ERR_NOT_FOUND;

    // an exact app id, as flux search lists it, is the answer even when longer ids contain it (com.visualstudio.code)
    for (int i = 0; i < n; i++) {
        if (strcasecmp(matches[i], pkg) == 0) {
            if (i > 0) snprintf(matches[0], sizeof(matches[0]), "%s", matches[i]);
            n = 1;
            break;
        }
    }

    int chosen = 0;

    if (n == 1) {
        flux_warn("no flux recipe found for '%s', but found on Flathub: %s", pkg, matches[0]);
        printf("Install via Flatpak? [y/N] ");
        fflush(stdout);
        if (!g_yes) {
            char answer[8] = {0};
            if (!fgets(answer, sizeof(answer), stdin) || (answer[0] != 'y' && answer[0] != 'Y')) {
                printf("Aborted.\n");
                return FLUX_ERR_NONE;
            }
        } else {
            printf("y\n");
        }
    } else {
        // always ask which one explicitly, even with -y/--yes, since that flag skips a yes/no confirmation, not a pick among several packages
        flux_warn("no flux recipe found for '%s', but found %d matches on Flathub:", pkg, n);
        for (int i = 0; i < n; i++)
            printf("  %d. %s\n", i + 1, matches[i]);
        printf("Install which one? [1-%d, or n to abort] ", n);
        fflush(stdout);

        char answer[16] = {0};
        if (!fgets(answer, sizeof(answer), stdin)) {
            printf("Aborted.\n");
            return FLUX_ERR_NONE;
        }
        strip_newline(answer);
        if (answer[0] == 'n' || answer[0] == 'N' || answer[0] == '\0') {
            printf("Aborted.\n");
            return FLUX_ERR_NONE;
        }
        char *endptr;
        long pick = strtol(answer, &endptr, 10);
        if (endptr == answer || pick < 1 || pick > n) {
            flux_err("invalid choice");
            return FLUX_ERR_NONE;
        }
        chosen = (int)(pick - 1);
    }

    char install_cmd[300];
    snprintf(install_cmd, sizeof(install_cmd), "flatpak install -y flathub \"%s\"", matches[chosen]);
    if (flux_system(install_cmd) != 0) {
        flux_err("flatpak install failed");
        return FLUX_ERR_GENERAL;
    }
    return FLUX_ERR_NONE;
}

static int fetch_source(const char *url, const char *dest) {
    return flux_download(url, dest);
}

static void clone_command(const char *pkg, const char *url, const char *options, char *out, size_t outlen) {
    char git_url[512], git_branch[256], branch[300] = "";
    flux_split_git_source(url, git_url, sizeof(git_url), git_branch, sizeof(git_branch));
    if (git_branch[0]) snprintf(branch, sizeof(branch), "--branch \"%s\"", git_branch);
    snprintf(out, outlen,
             "d=\"" FLUX_BUILD_DIR "/%s\"; for n in 1 2 3; do rm -rf \"$d\"; "
             "git clone %s --depth=1 --recurse-submodules --shallow-submodules %s \"%s\" \"$d\" && exit 0; sleep $n; done; exit 1",
             pkg, options, branch, git_url);
}

// Clones the git sources of the queue several at once. One that fails is left to its package's own install step
static void clone_sources(flux_install_queue_t *queue, const flux_config_t *config) {
    enum { AT_ONCE = 6 };
    int wanted[FLUX_MAX_INSTALL_QUEUE], count = 0;
    static char urls[FLUX_MAX_INSTALL_QUEUE][FLUX_MAX_URL_LEN];
    for (int i = 0; i < queue->count; i++) {
        if (queue->pkgs[i].source == 'A' || queue->pkgs[i].cached) continue;
        char koto_path[FLUX_MAX_PATH_LEN * 2 + 16];
        snprintf(koto_path, sizeof(koto_path), "%s/%s/kotodama", config->local_repo_path, queue->pkgs[i].name);
        flux_recipe_t r;
        memset(&r, 0, sizeof(r));
        if (parse_kotodama(&r, koto_path) != FLUX_ERR_NONE || strncmp(r.url, "git+", 4) != 0) continue;
        snprintf(urls[count], sizeof(urls[0]), "%s", r.url);
        wanted[count++] = i;
    }
    // git itself can be among what is about to be installed
    if (count < 2 || flux_system("command -v git >/dev/null") != 0 || flux_make_build_dir() != FLUX_ERR_NONE) return;

    if (!flux_ui_on()) {
        printf("Downloading %d git sources...\n", count);
        fflush(stdout);
    }
    flux_ui_phase("cloning", count);
    pid_t running[AT_ONCE] = {0};
    int cloning[AT_ONCE], next = 0, busy = 0, shown = 0;
    for (;;) {
        while (busy < AT_ONCE && next < count && !flux_stopped()) {
            const char *pkg = queue->pkgs[wanted[next]].name;
            char cmd[2048];
            clone_command(pkg, urls[next], "--quiet", cmd, sizeof(cmd));
            int slot = 0;
            while (running[slot]) slot++;
            fflush(stdout);
            pid_t pid = fork();
            if (pid == 0) {
                execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
                _exit(127);
            }
            if (pid < 0) { next = count; break; }
            running[slot] = pid;
            cloning[slot] = wanted[next++];
            busy++;
        }
        if (busy == 0) return;
        for (int slot = 0; slot < AT_ONCE && shown <= next - busy; slot++) {
            if (!running[slot]) continue;
            flux_ui_item(queue->pkgs[cloning[slot]].name, ""); // the nth of them, by how many are done, and one still going on
            shown++;
            break;
        }
        int status;
        pid_t done = waitpid(-1, &status, 0);
        if (done < 0 && errno != EINTR) return;
        for (int slot = 0; slot < AT_ONCE && done > 0; slot++) {
            if (running[slot] != done) continue;
            queue->pkgs[cloning[slot]].cloned = status == 0;
            running[slot] = 0;
            busy--;
        }
    }
}

static int verify_sha256(const char *path, const char *expected) {
    if (strcmp(expected, "SKIP") == 0 || strlen(expected) == 0) {
        flux_note("sha256 check skipped");
        return 0;
    }

    char actual[65];
    flux_sha256_file(path, actual, sizeof(actual));

    if (actual[0] == '\0' || strcmp(actual, expected) != 0) {
        flux_err("checksum mismatch (expected %s, got %s)", expected, actual);
        return 1;
    }
    return 0;
}

static int extract_tarball(const char *tarball, const char *dest) {
    return flux_extract_source(tarball, dest);
}

// runs only against the real root filesystem
static int run_post_install_hook(const char *hook, const char *recipe_dir) {
    if (strlen(hook) == 0) return 0;

    flux_step("running post-install...");
    char env_prefix[FLUX_MAX_PATH_LEN + 32];
    snprintf(env_prefix, sizeof(env_prefix), "export FLUX_RECIPE_DIR=\"%s\"\n", recipe_dir);
    return flux_run_script(hook, env_prefix, 1);
}

static int run_hook(const char *hook, const char *build_dir, const char *destdir, const char *recipe_dir) {
    if (strlen(hook) == 0) return 0;

    char script_path[256];
    snprintf(script_path, sizeof(script_path), "%s/.flux_hook.sh", build_dir);
    FILE *f = fopen(script_path, "w");
    if (!f) return FLUX_ERR_GENERAL;
    fprintf(f, "#!/bin/sh\nset -e\ncd \"%s\"\nexport DESTDIR=\"%s\"\nexport FLUX_RECIPE_DIR=\"%s\"\n%s\n", build_dir, destdir, recipe_dir, hook);
    fclose(f);
    chmod(script_path, 0755);

    char cmd[512];
    snprintf(cmd, sizeof(cmd), "sh \"%s\"", script_path);
    int ret = flux_system(cmd);
    remove(script_path);
    return ret;
}

// splits a git+URL#ref source into its URL and ref parts - ref is left empty if the
// source has no #ref at all, same convention the clone step itself already used inline
// true if pkg is installed and already at the recipe's current version - the
// only case a plain (non -f) install should skip; a version mismatch means
// an update is available and should proceed without needing -f
static int is_installed_and_current(const char *pkg, const flux_recipe_t *recipe, const alpine_repos_t *repos) {
    flux_pkg_info_t info;
    if (flux_db_read_info(pkg, &info) != FLUX_ERR_NONE) return 0;
    if (recipe->version[0] != '\0' && strcmp(info.version, recipe->version) != 0) return 0;

    char stamp[FLUX_MAX_STAMP_LEN];
    flux_rebuild_stamp(recipe, repos, stamp, sizeof(stamp));
    if (stamp[0] != '\0' && strcmp(stamp, info.built_with) != 0) return 0;

    // a floating source (git+URL#branch with no sha256 pin) never gets a version bump
    // just because upstream moved - it's meant to always track that branch's latest
    // commit instead, so compare against the remote's actual HEAD rather than trusting
    // the recipe's own unchanged version string
    if (strncmp(recipe->url, "git+", 4) == 0 && strlen(recipe->sha256) == 0) {
        char git_url[512], git_ref[256], remote_head[65] = {0};
        flux_split_git_source(recipe->url, git_url, sizeof(git_url), git_ref, sizeof(git_ref));
        flux_config_t config = {0};
        if (flux_load_config(&config) == FLUX_ERR_NONE) flux_fetch_remote_heads(&config);
        if (flux_resolve_git_remote_head(git_url, git_ref, remote_head, sizeof(remote_head)) == 0) {
            if (strcmp(remote_head, info.git_commit) != 0) return 0;
        }
        // an ls-remote failure (offline, etc.) falls through and trusts the existing
        // install rather than hard-failing a plain "flux install" over a network hiccup
    }

    return 1;
}

static int queue_contains(flux_install_queue_t *q, const char *name) {
    for (int i = 0; i < q->count; i++)
        if (strcmp(q->pkgs[i].name, name) == 0) return 1;
    return 0;
}

// config + a lazily-loaded Alpine index (shared for one whole dependency walk) + names ruled out by a "!pkg" conflict
typedef struct {
    flux_config_t *config;
    alpine_repos_t repos;
    int repos_loaded;
    char forbidden[FLUX_MAX_INSTALL_QUEUE][FLUX_MAX_NAME_LEN];
    int forbidden_count;
    // every package this whole install has committed to resolving a so:/cmd:/pc: capability against so far,
    // across the entire dependency graph, not just one package's own D: line - see alpine_resolve_deps()
    char claimed_providers[FLUX_MAX_INSTALL_QUEUE][FLUX_MAX_NAME_LEN];
    int claimed_count;
    // the names the user actually typed, as opposed to whatever dependency walk pulled in
    char **roots;
    int root_count;
    // set while walking a recipe's build-time deps (and whatever those pull in): a package that is only ever
    // reached that way, never as a root or a runtime dep, is not needed once the install is done
    int in_build;
    unsigned char visited_rt[FLUX_MAX_INSTALL_QUEUE]; // parallel to collect_deps' visited[]: reached outside a build-dep walk
    unsigned char queue_rt[FLUX_MAX_INSTALL_QUEUE];   // parallel to the install queue: same meaning
} collect_ctx_t;

static void mark_queue_runtime(collect_ctx_t *ctx, const flux_install_queue_t *queue, const char *name) {
    if (ctx->in_build) return;
    for (int i = 0; i < queue->count; i++)
        if (strcmp(queue->pkgs[i].name, name) == 0) { ctx->queue_rt[i] = 1; return; }
}

static int is_requested_root(const collect_ctx_t *ctx, const char *pkg) {
    for (int i = 0; i < ctx->root_count; i++)
        if (strcmp(ctx->roots[i], pkg) == 0) return 1;
    return 0;
}

static int ensure_alpine_repos(collect_ctx_t *ctx) {
    if (ctx->repos_loaded) return FLUX_ERR_NONE;

    char arch[ALPINE_MAX_ARCH_LEN];
    if (alpine_arch_from_target(ctx->config->package_target, arch, sizeof(arch)) != FLUX_ERR_NONE)
        return FLUX_ERR_GENERAL;

    int err = alpine_repos_load(ctx->config, arch, &ctx->repos);
    ctx->repos_loaded = 1;
    return err;
}

static int collect_deps(const char *pkg, collect_ctx_t *ctx, flux_install_queue_t *queue, char visited[][FLUX_MAX_NAME_LEN], int *visited_count) {
    int vidx = -1;
    for (int i = 0; i < *visited_count; i++)
        if (strcmp(visited[i], pkg) == 0) { vidx = i; break; }

    if (vidx >= 0) {
        if (ctx->in_build || ctx->visited_rt[vidx]) return FLUX_ERR_NONE;
        // first met as a build dep, now needed at runtime too: walk it again so its own deps follow suit
        ctx->visited_rt[vidx] = 1;
    } else if (*visited_count < FLUX_MAX_INSTALL_QUEUE) {
        strncpy(visited[*visited_count], pkg, FLUX_MAX_NAME_LEN - 1);
        ctx->visited_rt[*visited_count] = !ctx->in_build;
        (*visited_count)++;
    }

    // a held package (flux hold) is left as it is: asked for by name it is refused, wanted as a dependency it is skipped
    if (flux_is_held(pkg)) {
        if (is_requested_root(ctx, pkg)) {
            flux_err("%s is held - run 'sudo flux unhold %s' to install or upgrade it", pkg, pkg);
            return FLUX_ERR_DEPENDENCY;
        }
        if (vidx < 0)
            flux_warn("%s is held: left as it is, though this install wants it", pkg);
        return FLUX_ERR_NONE;
    }

    if (!flux_is_kira_pkg(pkg)) {
        for (int i = 0; i < ctx->forbidden_count; i++) {
            if (strcmp(ctx->forbidden[i], pkg) == 0) {
                flux_err("'%s' conflicts with another package already required by this install", pkg);
                return FLUX_ERR_DEPENDENCY;
            }
        }

        if (ensure_alpine_repos(ctx) != FLUX_ERR_NONE) {
            flux_err("no Alpine package index cached yet - run 'flux check' first");
            return FLUX_ERR_CACHE;
        }

        // a dependency name may itself be a virtual capability (e.g. "ninja" is provided by "samurai", not a real package) - same fallback alpine_resolve_deps() already uses for a package's own D: tokens
        const alpine_pkg_t *p = alpine_repos_find_by_name(&ctx->repos, pkg, NULL);
        if (!p) p = alpine_repos_find_provider(&ctx->repos, pkg, NULL);
        if (!p) {
            flux_err("no package found for '%s'", pkg);
            return FLUX_ERR_NOT_FOUND;
        }
        const char *real_name = p->name; // queue/install by the real package name, not whatever capability name was asked for

        if (flux_is_from_base(real_name)) return FLUX_ERR_NONE;

        // claim real_name itself *before* resolving its own deps, not just what it resolves to - a
        // package requested directly by name (e.g. "polkit-elogind-libs" from a recipe's own runtime=
        // line) never otherwise lands in claimed_providers, since that only ever recorded a package's
        // *resolved dependencies*, never the package being processed. Without this, a sibling elsewhere
        // in the same graph whose own D: line asks for the bare virtual capability this package provides
        // (e.g. "polkit-libs") re-resolves it independently and can pick a conflicting alternative
        // (e.g. "polkit-noelogind-libs") even though one is already committed to.
        {
            int already_claimed = 0;
            for (int j = 0; j < ctx->claimed_count; j++)
                if (strcmp(ctx->claimed_providers[j], real_name) == 0) { already_claimed = 1; break; }
            if (!already_claimed && ctx->claimed_count < FLUX_MAX_INSTALL_QUEUE)
                strncpy(ctx->claimed_providers[ctx->claimed_count++], real_name, FLUX_MAX_NAME_LEN - 1);
        }

        // already satisfied: same Alpine version installed, or (for a dependency only) any build of the
        // name at all - mirrors try_alpine_install()'s own skip rules, but decided here so an installed
        // tree never gets queued, listed, or downloaded in the first place
        if (flux_db_is_installed(real_name)) {
            flux_pkg_info_t info;
            if (flux_db_read_info(real_name, &info) == FLUX_ERR_NONE) {
                int requested = is_requested_root(ctx, pkg);
                int forced = g_force && requested;
                int same_alpine = strcmp(info.source, "alpine") == 0 && strcmp(info.version, p->version) == 0;
                int other_provenance_dep = strcmp(info.source, "alpine") != 0 && !requested;
                if (!forced && (same_alpine || other_provenance_dep)) return FLUX_ERR_NONE;
            }
        }

        char dep_names[ALPINE_MAX_RESOLVED_DEPS][ALPINE_MAX_NAME_LEN];
        int dep_count = 0;
        char conflicts[ALPINE_MAX_RESOLVED_DEPS][ALPINE_MAX_NAME_LEN];
        int conflict_count = 0;
        alpine_resolve_deps(&ctx->repos, p, (const char (*)[ALPINE_MAX_NAME_LEN])ctx->claimed_providers, ctx->claimed_count,
                             dep_names, ALPINE_MAX_RESOLVED_DEPS, &dep_count,
                             conflicts, ALPINE_MAX_RESOLVED_DEPS, &conflict_count);

        // register every sibling this package's own D: line just resolved to *before* recursing into any of
        // them, so a sibling's own capability tokens (e.g. polkit-common needing so:libpolkit-gobject-1.so.0)
        // see that another sibling (polkit-noelogind-libs) already claimed it, even though that sibling
        // hasn't been recursed into yet
        for (int i = 0; i < dep_count; i++) {
            int already_claimed = 0;
            for (int j = 0; j < ctx->claimed_count; j++)
                if (strcmp(ctx->claimed_providers[j], dep_names[i]) == 0) { already_claimed = 1; break; }
            if (!already_claimed && ctx->claimed_count < FLUX_MAX_INSTALL_QUEUE)
                strncpy(ctx->claimed_providers[ctx->claimed_count++], dep_names[i], FLUX_MAX_NAME_LEN - 1);
        }

        for (int i = 0; i < conflict_count; i++) {
            if (queue_contains(queue, conflicts[i])) {
                flux_err("'%s' conflicts with '%s', already required by this install", pkg, conflicts[i]);
                return FLUX_ERR_DEPENDENCY;
            }
            if (ctx->forbidden_count < FLUX_MAX_INSTALL_QUEUE)
                strncpy(ctx->forbidden[ctx->forbidden_count++], conflicts[i], FLUX_MAX_NAME_LEN - 1);
        }

        for (int i = 0; i < dep_count; i++) {
            int err = collect_deps(dep_names[i], ctx, queue, visited, visited_count);
            if (err != FLUX_ERR_NONE) return err;
        }

        if (!queue_contains(queue, real_name) && queue->count < FLUX_MAX_INSTALL_QUEUE) {
            strncpy(queue->pkgs[queue->count].name, real_name, FLUX_MAX_NAME_LEN - 1);
            strncpy(queue->pkgs[queue->count].version, p->version, FLUX_MAX_VERSION_LEN - 1);
            queue->pkgs[queue->count].source = 'A';
            queue->pkgs[queue->count].size = p->size;
            queue->count++;
        }
        mark_queue_runtime(ctx, queue, real_name);
        return FLUX_ERR_NONE;
    }

    flux_config_t *config = ctx->config;
    char koto_path[FLUX_MAX_PATH_LEN * 2 + 16];
    snprintf(koto_path, sizeof(koto_path), "%s/%s/kotodama", config->local_repo_path, pkg);

    flux_recipe_t recipe;
    memset(&recipe, 0, sizeof(recipe));
    if (parse_kotodama(&recipe, koto_path) != FLUX_ERR_NONE) {
        flux_err("no recipe found for dependency '%s'", pkg);
        return FLUX_ERR_DEPENDENCY;
    }

    int has_source = (strlen(recipe.url) != 0);

    // -f only applies to what the user typed: a forced root still walks its deps (picking up ones a newer recipe added), but a dep that's installed and current is always skipped
    const alpine_repos_t *repos = NULL;
    if (recipe.rebuild_on[0][0] != '\0' && ensure_alpine_repos(ctx) == FLUX_ERR_NONE) repos = &ctx->repos;
    // a package without a source that was typed re-runs its hooks (writing-recipes.md); reached as a dep, it is skipped when current
    int requested = is_requested_root(ctx, pkg);
    if ((has_source || !requested) && !(g_force && requested) && is_installed_and_current(pkg, &recipe, repos)) {
        // still walked: a runtime dep that failed in an earlier run (the package itself installed) is otherwise never
        // retried, and "flux install" again answered that everything was installed
        for (int i = 0; i < FLUX_MAX_RDEPS; i++) {
            if (recipe.rdeps[i][0] == '\0') continue;
            int err = collect_deps(recipe.rdeps[i], ctx, queue, visited, visited_count);
            if (err != FLUX_ERR_NONE) return err;
        }
        return FLUX_ERR_NONE;
    }

    // decide whether THIS package needs its own build deps pulled in.
    int has_install_hook = (strlen(recipe.hook_install) != 0);
    int pure_meta = !has_source && !has_install_hook;

    int needs_build_deps = 0, cached = 0;
    long cached_size = 0;
    if (pure_meta) {
        needs_build_deps = 0;
    } else if (!has_source) {
        needs_build_deps = 1;
    } else {
        char cache_key[256];
        memset(cache_key, 0, sizeof(cache_key));
        // flux install is always a native operation (cross builds only happen via the separate
        // `flux build --cross` path) - passing NULL here keeps the key stable across machines and
        // across gcc updates, instead of baking in gcc -dumpmachine's own build-specific triplet
        cached = flux_recipe_cache_key(&recipe, repos, NULL, cache_key, sizeof(cache_key)) == FLUX_ERR_NONE &&
                 flux_cache_has(cache_key, &cached_size);
        needs_build_deps = !cached;
    }

    char (*lists[3])[FLUX_MAX_NAME_LEN] = { recipe.rdeps, NULL, recipe.rebuild_on };
    int counts[3] = { FLUX_MAX_RDEPS, 0, FLUX_MAX_REBUILD_ON };
    if (needs_build_deps) {
        lists[1] = recipe.deps;
        counts[1] = FLUX_MAX_DEPS;
    }

    int saved_in_build = ctx->in_build;
    for (int l = 0; l < 3; l++) {
        if (!lists[l]) continue;
        if (l == 1) ctx->in_build = 1;
        for (int i = 0; i < counts[l]; i++) {
            if (strlen(lists[l][i]) == 0) continue;
            int err = collect_deps(lists[l][i], ctx, queue, visited, visited_count);
            if (err != FLUX_ERR_NONE) { ctx->in_build = saved_in_build; return err; }
        }
        ctx->in_build = saved_in_build;
    }

    if (!queue_contains(queue, pkg) && queue->count < FLUX_MAX_INSTALL_QUEUE) {
        strncpy(queue->pkgs[queue->count].name, pkg, FLUX_MAX_NAME_LEN - 1);
        strncpy(queue->pkgs[queue->count].version, recipe.version, FLUX_MAX_VERSION_LEN - 1);
        queue->pkgs[queue->count].source = 'K';
        queue->pkgs[queue->count].size = cached_size;
        queue->pkgs[queue->count].cached = cached;
        queue->count++;
    }
    mark_queue_runtime(ctx, queue, pkg);

    return FLUX_ERR_NONE;
}

// one atomic tar pipe rather than "cp -a destdir/. /" - a per-file "find | while read; do cp; done"
// loop let one failed cp go unnoticed in practice, since a failing command inside a piped while-read
// subshell doesn't reliably abort the pipeline on every /bin/sh. cp -a itself isn't safe either: busybox's
// cp treats an existing destination that's a symlink-to-directory (e.g. Kira's own /var/run -> /run) as
// "not a directory" and refuses to recurse into it, even though the source ships a real directory at that
// path - tar extraction walks the real filesystem at each path component instead, so it follows the
// symlink correctly, the same way apk's own package installs do
static int copy_destdir_to_root(const char *destdir) {
    char cmd[700];
    snprintf(cmd, sizeof(cmd), "tar -C \"%s\" -cf - . | tar -C / -xpf -", destdir);
    return flux_system(cmd) == 0 ? FLUX_ERR_NONE : FLUX_ERR_GENERAL;
}

// two of Kira's own packages with the same file: a packaging mistake, and the second would silently break the first
static int refuse_conflicts(const char *pkg, const char **files, int file_count, const char *destdir) {
    char owner[FLUX_MAX_NAME_LEN] = {0}, path[FLUX_MAX_PATH_LEN] = {0};
    // updated later in the same batch: the file may be moving from that one to this one
    char (*coming)[ALPINE_MAX_NAME_LEN] = calloc(FLUX_MAX_INSTALL_QUEUE, sizeof(*coming));
    int coming_count = 0;
    for (int i = g_queue_at + 1; coming && g_queue && i < g_queue->count; i++)
        snprintf(coming[coming_count++], sizeof(*coming), "%.63s", g_queue->pkgs[i].name);
    int err = flux_check_file_conflicts(pkg, files, file_count, destdir, (const char (*)[ALPINE_MAX_NAME_LEN])coming, coming_count,
                                         owner, sizeof(owner), path, sizeof(path));
    free(coming);
    if (err == FLUX_ERR_NONE) return FLUX_ERR_NONE;
    if (g_force) {
        flux_warn("%s takes %s over from '%s' (-f)", pkg, path, owner);
        return FLUX_ERR_NONE;
    }
    flux_err("'%s' conflicts with already-installed '%s' over %s", pkg, owner, path);
    return FLUX_ERR_GENERAL;
}

static int collect_files_from_destdir(const char *destdir, char files[][FLUX_MAX_PATH_LEN], const char **ptrs, int *count) {
    char find_cmd[512];
    snprintf(find_cmd, sizeof(find_cmd), "find \"%s\" \\( -type f -o -type l \\)", destdir);
    FILE *fp = popen(find_cmd, "r");
    if (!fp) return FLUX_ERR_GENERAL;

    char line[FLUX_MAX_PATH_LEN];
    while (fgets(line, sizeof(line), fp) && *count < FLUX_MAX_INSTALLED_FILES) {
        strip_newline(line);
        const char *sys_path = line + strlen(destdir);
        strncpy(files[*count], sys_path, FLUX_MAX_PATH_LEN - 1);
        ptrs[*count] = files[*count];
        (*count)++;
    }
    pclose(fp);
    return FLUX_ERR_NONE;
}

static int is_from_alpine(const char *installed) {
    flux_pkg_info_t info;
    return flux_db_read_info(installed, &info) == FLUX_ERR_NONE && strcmp(info.source, "alpine") == 0;
}

static int is_replaced(const char *installed) {
    for (int i = 0; i < g_replaced_count; i++)
        if (strcmp(g_replaced[i].name, installed) == 0) return 1;
    return 0;
}

// installed Alpine packages that provide, like the incoming one, a name with a version
static int find_alternatives(const alpine_repos_t *repos, const alpine_pkg_t *incoming, char out[][ALPINE_MAX_NAME_LEN], int max) {
    alpine_dep_t provides[ALPINE_MAX_TOKENS_PER_LINE];
    int provide_count = 0, name_count = 0, count = 0, installed_count = 0;
    alpine_parse_dep_line(incoming->provides_raw, provides, ALPINE_MAX_TOKENS_PER_LINE, &provide_count);
    for (int i = 0; i < provide_count; i++) {
        if (!strchr(provides[i].token, '=') || strchr(provides[i].token, ':')) continue;
        char bare[ALPINE_MAX_DEP_TOKEN_LEN];
        alpine_strip_constraint(provides[i].token, bare, sizeof(bare));
        snprintf(provides[name_count++].token, sizeof(provides[0].token), "%s", bare);
    }
    if (name_count == 0) return 0;

    char (*installed)[FLUX_MAX_NAME_LEN] = malloc((size_t)FLUX_MAX_INSTALL_QUEUE * FLUX_MAX_NAME_LEN);
    if (!installed) return 0;
    flux_db_list_installed(installed, FLUX_MAX_INSTALL_QUEUE, &installed_count);
    for (int j = 0; j < installed_count && count < max; j++) {
        if (strcmp(installed[j], incoming->name) == 0) continue;
        const alpine_pkg_t *other = alpine_repos_find_by_name(repos, installed[j], NULL);
        int same = 0;
        for (int i = 0; other && i < name_count && !same; i++) same = alpine_provides_matches(other->provides_raw, provides[i].token);
        if (same && is_from_alpine(installed[j])) snprintf(out[count++], ALPINE_MAX_NAME_LEN, "%s", installed[j]);
    }
    free(installed);
    return count;
}

// the installed package that needs `name` by its own name, "" when none does or when this batch replaces it anyway
static void find_who_needs(const char *name, flux_config_t *config, const alpine_repos_t *repos, char *who, size_t wholen) {
    who[0] = '\0';
    int installed_count = 0;
    char (*installed)[FLUX_MAX_NAME_LEN] = malloc((size_t)FLUX_MAX_INSTALL_QUEUE * FLUX_MAX_NAME_LEN);
    pkg_dep_cache_t *cache = malloc(sizeof(*cache));
    if (installed && cache) flux_db_list_installed(installed, FLUX_MAX_INSTALL_QUEUE, &installed_count);
    for (int j = 0; j < installed_count && !who[0]; j++) {
        if (strcmp(installed[j], name) == 0 || is_replaced(installed[j])) continue;
        build_dep_cache(installed[j], config, repos, cache);
        if (!cache->valid) continue;
        int by_name = 0;
        for (int r = 0; cache->is_kira && r < FLUX_MAX_RDEPS; r++) by_name |= strcmp(cache->rdeps[r], name) == 0;
        for (int t = 0; !cache->is_kira && t < cache->token_count; t++) {
            char bare[ALPINE_MAX_DEP_TOKEN_LEN];
            alpine_strip_constraint(cache->tokens[t].token, bare, sizeof(bare));
            by_name |= strcmp(bare, name) == 0;
        }
        if (by_name) snprintf(who, wholen, "%s", installed[j]);
    }
    free(installed);
    free(cache);
}

// apk's rule: packages that provide the same name with a version (icu-data-en and icu-data-full both provide
// icu-data=78.3) are alternatives, and installing one replaces the other. Without it the second one stopped on a file
// conflict, so Sleex (icu-data-full) could not join The Line (icu-data-en, through Hyprland's icu-libs). An installed
// package that something else needs by its own name is never replaced.
static int find_superseded(const alpine_repos_t *repos, const alpine_pkg_t *incoming, flux_config_t *config,
                           char out[][ALPINE_MAX_NAME_LEN], int max, int *count) {
    *count = find_alternatives(repos, incoming, out, max);
    for (int k = 0; k < *count; k++) {
        char who[FLUX_MAX_NAME_LEN];
        find_who_needs(out[k], config, repos, who, sizeof(who));
        if (!who[0]) continue;
        flux_err("'%s' would replace '%s', which '%s' needs", incoming->name, out[k], who);
        return FLUX_ERR_DEPENDENCY;
    }
    return FLUX_ERR_NONE;
}

// Whether `owner`, whose file is in the way, is an alternative too: all it provides (boost1.84: the commands b2, bcp and
// bjam) comes with the incoming package as well, and nothing needs it by its own name
static int can_take_over(const char *incoming, const char *owner, flux_config_t *config, const alpine_repos_t *repos) {
    const alpine_pkg_t *p = alpine_repos_find_by_name(repos, incoming, NULL), *o = alpine_repos_find_by_name(repos, owner, NULL);
    if (!p || !o || !is_from_alpine(owner)) return 0;
    alpine_dep_t provides[ALPINE_MAX_TOKENS_PER_LINE];
    int provide_count = 0;
    alpine_parse_dep_line(o->provides_raw, provides, ALPINE_MAX_TOKENS_PER_LINE, &provide_count);
    for (int i = 0; i < provide_count; i++) {
        char bare[ALPINE_MAX_DEP_TOKEN_LEN];
        alpine_strip_constraint(provides[i].token, bare, sizeof(bare));
        if (!alpine_provides_matches(p->provides_raw, bare)) return 0;
    }
    char who[FLUX_MAX_NAME_LEN];
    find_who_needs(owner, config, repos, who, sizeof(who));
    return provide_count > 0 && !who[0];
}

// Fills g_replaced: a new package goes before an installed one, or the update of what it replaces would be downloaded and
// installed to be removed again (boost1.84-dev, once boost-dev wants boost1.93-dev)
static void find_replaced(const flux_install_queue_t *queue, const alpine_repos_t *repos) {
    g_replaced_count = 0;
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < queue->count; i++) {
            const char *name = queue->pkgs[i].name;
            if (queue->pkgs[i].source != 'A' || flux_db_is_installed(name) != pass || is_replaced(name)) continue;
            const alpine_pkg_t *p = alpine_repos_find_by_name(repos, name, NULL);
            char found[8][ALPINE_MAX_NAME_LEN];
            int count = p ? find_alternatives(repos, p, found, 8) : 0;
            for (int k = 0; k < count && g_replaced_count < MAX_REPLACED; k++) {
                if (is_replaced(found[k])) continue;
                snprintf(g_replaced[g_replaced_count].name, ALPINE_MAX_NAME_LEN, "%s", found[k]);
                snprintf(g_replaced[g_replaced_count++].by, ALPINE_MAX_NAME_LEN, "%s", name);
            }
        }
    }
}

static int ask_scripts(const char *name, char bodies[ALPINE_TRIGGER_COUNT][FLUX_MAX_HOOK_LEN]) {
    int live = flux_ui_pause();
    for (;;) {
        if (live) printf("%s%s%s runs its own scripts as root. Run them? [y/N, v shows them%s] ",
                         flux_color(FLUX_BRIGHT), name, flux_color(FLUX_RESET), g_queue ? ", a yes to all" : "");
        else printf("Run these scripts? [y/N] ");
        fflush(stdout);
        char answer[8] = {0};
        if (!fgets(answer, sizeof(answer), stdin)) answer[0] = 'n';
        if (live && (answer[0] == 'v' || answer[0] == 'V')) {
            for (int i = 0; i < ALPINE_TRIGGER_COUNT; i++)
                if (bodies[i][0]) printf("\n%s%s%s\n%s\n", flux_color(FLUX_ACCENT), alpine_trigger_script_name(i), flux_color(FLUX_RESET), bodies[i]);
            continue;
        }
        if (live) flux_ui_resume();
        if (live && (answer[0] == 'a' || answer[0] == 'A')) g_scripts_ok = 1;
        return g_scripts_ok || answer[0] == 'y' || answer[0] == 'Y';
    }
}

static void print_scripts(const char *name) {
    char dir[256], body[FLUX_MAX_HOOK_LEN];
    snprintf(dir, sizeof(dir), FLUX_BUILD_DIR "/%s-apk-control", name);
    for (int i = 0; i < ALPINE_TRIGGER_COUNT; i++) {
        body[0] = '\0';
        alpine_read_trigger_script(dir, alpine_trigger_script_name(i), body, sizeof(body));
        if (body[0]) printf("\n%s%s %s%s\n%s\n", flux_color(FLUX_ACCENT), name, alpine_trigger_script_name(i), flux_color(FLUX_RESET), body);
    }
}

// Asks once about the scripts of all the packages just downloaded, before anything is installed. A package whose file is
// missing or not what the index says is not among them: its own install step fetches it again and asks. 0: the answer is no
static int ask_all_scripts(flux_install_queue_t *queue, const alpine_repos_t *repos) {
    static int with[FLUX_MAX_INSTALL_QUEUE];
    int count = 0;
    flux_ui_phase("looking for scripts", 0);
    for (int i = 0; i < queue->count && !flux_stopped(); i++) {
        if (queue->pkgs[i].source != 'A') continue;
        const alpine_pkg_t *p = alpine_repos_find_by_name(repos, queue->pkgs[i].name, NULL);
        if (!p || !alpine_name_is_safe(p->name) || !alpine_name_is_safe(p->version)) continue;
        char apk[512], cmd[1024], dir[256];
        snprintf(apk, sizeof(apk), FLUX_BUILD_DIR "/%s-%s.apk", p->name, p->version);
        // the scripts come before the package's files
        snprintf(cmd, sizeof(cmd), "tar -tzf \"%s\" 2>/dev/null | head -n 12 | grep -qxE '\\.(pre-install|post-install|trigger)'", apk);
        if (access(apk, R_OK) != 0 || flux_system(cmd) != 0) continue;
        char sig[256], control[256], data[256];
        if (alpine_apk_split_members(apk, sig, control, data, sizeof(sig)) != FLUX_ERR_NONE ||
            alpine_verify_signature(control, sig, ALPINE_KEYS_DIR) != FLUX_ERR_NONE ||
            alpine_verify_control(control, p->checksum) != FLUX_ERR_NONE) continue;
        snprintf(dir, sizeof(dir), FLUX_BUILD_DIR "/%s-apk-control", p->name);
        if (alpine_apk_extract(control, dir) == FLUX_ERR_NONE && alpine_has_triggers(dir)) with[count++] = i;
    }
    if (count == 0 || flux_stopped()) return 1;

    int live = flux_ui_pause();
    if (live) printf("%s%d package%s scripts of %s own as root:%s", flux_color(FLUX_BRIGHT), count, count == 1 ? " runs" : "s run",
                     count == 1 ? "its" : "their", flux_color(FLUX_RESET));
    else printf("%d package%s scripts that will run as root on install:", count, count == 1 ? " ships" : "s ship");
    for (int i = 0; i < count; i++) printf("%s %s", i ? "," : "", queue->pkgs[with[i]].name);
    printf("\n");
    char answer[8];
    for (int shown = live;;) {
        if (!shown)
            for (int i = 0; i < count; i++) print_scripts(queue->pkgs[with[i]].name);
        shown = 1;
        printf(live ? "Run them? [y/N, v shows them, e asks for each] " : "Run these scripts? [y/N, e asks for each] ");
        fflush(stdout);
        answer[0] = '\0';
        if (!fgets(answer, sizeof(answer), stdin)) break;
        if (answer[0] != 'v' && answer[0] != 'V') break;
        shown = 0;
    }
    if (live) flux_ui_resume();
    int yes = answer[0] == 'y' || answer[0] == 'Y';
    for (int i = 0; i < count; i++) queue->pkgs[with[i]].scripts_ok = yes;
    return yes || answer[0] == 'e' || answer[0] == 'E';
}

// installs one resolved Alpine package name: no kotodama recipe, so no cache/build/hook machinery
static int try_alpine_install(const char *pkg, flux_config_t *config) {
    char arch[ALPINE_MAX_ARCH_LEN];
    if (alpine_arch_from_target(config->package_target, arch, sizeof(arch)) != FLUX_ERR_NONE) {
        flux_err("could not determine Alpine architecture from package_target");
        return FLUX_ERR_GENERAL;
    }

    alpine_repos_t local_repos;
    int own_repos = 0;
    alpine_repos_t *repos = g_active_repos;
    if (!repos) {
        if (alpine_repos_load(config, arch, &local_repos) != FLUX_ERR_NONE) {
            flux_err("no Alpine package index cached yet - run 'flux check' first");
            return FLUX_ERR_CACHE;
        }
        repos = &local_repos;
        own_repos = 1;
    }

    const char *found_repo = NULL;
    const alpine_pkg_t *p = alpine_repos_find_by_name(repos, pkg, &found_repo);
    alpine_pkg_t found;
    memset(&found, 0, sizeof(found));
    // found's own direct Alpine deps, resolved now while repos (and found.depends_raw,
    // which points into it) are still alive - used below to tell a real file collision
    // between two unrelated packages apart from a dev package simply re-shipping a file
    // that its own declared dependency already owns (e.g. mariadb-dev depending on, and
    // overlapping with, mariadb-connector-c-dev - expected, not a packaging mistake)
    char direct_deps[ALPINE_MAX_RESOLVED_DEPS][ALPINE_MAX_NAME_LEN];
    int direct_dep_count = 0;
    char superseded[8][ALPINE_MAX_NAME_LEN];
    int superseded_count = 0;
    if (p) {
        found = *p;
        char dummy_conflicts[ALPINE_MAX_RESOLVED_DEPS][ALPINE_MAX_NAME_LEN];
        int dummy_conflict_count = 0;
        alpine_resolve_deps(repos, &found, NULL, 0,
                             direct_deps, ALPINE_MAX_RESOLVED_DEPS, &direct_dep_count,
                             dummy_conflicts, ALPINE_MAX_RESOLVED_DEPS, &dummy_conflict_count);
        if (find_superseded(repos, &found, config, superseded, 8, &superseded_count) != FLUX_ERR_NONE) {
            if (own_repos) alpine_repos_free(repos);
            return FLUX_ERR_DEPENDENCY;
        }
        // their files are taken over, not a conflict
        for (int i = 0; i < superseded_count && direct_dep_count < ALPINE_MAX_RESOLVED_DEPS; i++)
            snprintf(direct_deps[direct_dep_count++], ALPINE_MAX_NAME_LEN, "%s", superseded[i]);
        // repos may be freed below; these point into its raw_text and are never needed past this line
        found.depends_raw = NULL;
        found.provides_raw = NULL;
    }
    if (own_repos) alpine_repos_free(repos);
    if (!p) {
        flux_err("no recipe found for '%s'", pkg);
        return FLUX_ERR_NOT_FOUND;
    }

    // defense in depth: alpine_index_load() already rejects unsafe name/version at parse time, this
    // guards the value actually being used to build shell commands below regardless of where it came from
    if (!alpine_name_is_safe(found.name) || !alpine_name_is_safe(found.version)) {
        flux_err("'%s' has unsafe characters in its Alpine name/version, refusing", pkg);
        return FLUX_ERR_SOURCE;
    }

    if (flux_db_is_installed(found.name)) {
        flux_pkg_info_t info;
        if (flux_db_read_info(found.name, &info) == FLUX_ERR_NONE && strcmp(info.source, "alpine") != 0) {
            // same name, different provenance (e.g. kotodama's own "musl" vs Alpine's "musl") - not a safe self-upgrade.
            // a dependency just needs *something* satisfying the name already there, not specifically the Alpine
            // build of it - only the package the user actually asked for should ever require -f to cross provenance
            if (g_auto_installed) {
                flux_step("'%s' already satisfied by the installed %s package, skipping the Alpine one", found.name, info.source);
                return FLUX_ERR_NONE;
            }
            if (!g_force) {
                flux_err("'%s' is already installed from %s, not alpine - refusing to replace it silently (use -f to override)", found.name, info.source);
                return FLUX_ERR_GENERAL;
            }
            flux_warn("'%s' was installed from %s, forcing replacement with the Alpine package of the same name", found.name, info.source);
        } else if (!g_force && strcmp(info.version, found.version) == 0) {
            if (!g_auto_installed) flux_db_set_auto_installed(found.name, 0);
            flux_ok("%s is already installed", found.name);
            return FLUX_ERR_NONE;
        }
    }

    if (!g_auto_installed)
        flux_action("Installing %s %s (prebuilt, alpine)", found.name, found.version);
    else
        flux_step("installing dependency: %s %s (prebuilt, alpine)", found.name, found.version);

    char apk_path[512];
    flux_step("fetching source...");
    if (alpine_apk_download(config, found_repo, arch, found.name, found.version, apk_path, sizeof(apk_path)) != FLUX_ERR_NONE) {
        flux_err("failed to download %s", found.name);
        return FLUX_ERR_NETWORK;
    }

    char sig_path[256], control_path[256], data_path[256];
    if (alpine_apk_split_members(apk_path, sig_path, control_path, data_path, sizeof(sig_path)) != FLUX_ERR_NONE) {
        flux_err("malformed .apk for %s", found.name);
        return FLUX_ERR_SOURCE;
    }

    flux_step("verifying signature...");
    if (alpine_verify_signature(control_path, sig_path, ALPINE_KEYS_DIR) != FLUX_ERR_NONE ||
        alpine_verify_control(control_path, found.checksum) != FLUX_ERR_NONE) {
        remove(apk_path); // a retry must download it again, not find the same bad file
        return FLUX_ERR_CACHE;
    }

    char control_extract_dir[256];
    snprintf(control_extract_dir, sizeof(control_extract_dir), FLUX_BUILD_DIR "/%s-apk-control", found.name);
    if (alpine_apk_extract(control_path, control_extract_dir) != FLUX_ERR_NONE) {
        flux_err("failed to extract control member for %s", found.name);
        return FLUX_ERR_GENERAL;
    }
    if (alpine_verify_data(data_path, control_extract_dir) != FLUX_ERR_NONE) {
        remove(apk_path);
        return FLUX_ERR_CACHE;
    }

    char destdir[256];
    snprintf(destdir, sizeof(destdir), FLUX_BUILD_DIR "/%s-apk-destdir", found.name);
    flux_step("extracting...");
    if (alpine_apk_extract(data_path, destdir) != FLUX_ERR_NONE) {
        flux_err("failed to extract %s", found.name);
        return FLUX_ERR_GENERAL;
    }

    char (*installed_files)[FLUX_MAX_PATH_LEN] = malloc((size_t)FLUX_MAX_INSTALLED_FILES * FLUX_MAX_PATH_LEN);
    const char **file_ptrs = malloc((size_t)FLUX_MAX_INSTALLED_FILES * sizeof(char *));
    if (!installed_files || !file_ptrs) {
        free(installed_files);
        free(file_ptrs);
        flux_err("out of memory");
        return FLUX_ERR_GENERAL;
    }
    int file_count = 0;
    if (collect_files_from_destdir(destdir, installed_files, file_ptrs, &file_count) != FLUX_ERR_NONE) {
        flux_err("failed to list %s's files", found.name);
        free(installed_files);
        free(file_ptrs);
        return FLUX_ERR_GENERAL;
    }

    // checked, and any trigger scripts surfaced, BEFORE anything touches the real root
    char conflict_owner[FLUX_MAX_NAME_LEN] = "", conflict_path[FLUX_MAX_PATH_LEN] = "";
    while (flux_check_file_conflicts(found.name, file_ptrs, file_count, destdir,
                                   (const char (*)[ALPINE_MAX_NAME_LEN])direct_deps, direct_dep_count,
                                   conflict_owner, sizeof(conflict_owner),
                                   conflict_path, sizeof(conflict_path)) != FLUX_ERR_NONE) {
        if (g_active_repos && superseded_count < 8 && direct_dep_count < ALPINE_MAX_RESOLVED_DEPS &&
            can_take_over(found.name, conflict_owner, config, g_active_repos)) {
            snprintf(superseded[superseded_count++], ALPINE_MAX_NAME_LEN, "%s", conflict_owner);
            snprintf(direct_deps[direct_dep_count++], ALPINE_MAX_NAME_LEN, "%s", conflict_owner);
            continue;
        }
        flux_err("'%s' conflicts with already-installed '%s' over %s", found.name, conflict_owner, conflict_path);
        free(installed_files);
        free(file_ptrs);
        return FLUX_ERR_GENERAL;
    }

    // third-party scripts, unlike kotodama's %post-install (Kira-authored, runs silently) - get explicit consent first
    int triggers_approved = 0;
    char trigger_bodies[ALPINE_TRIGGER_COUNT][FLUX_MAX_HOOK_LEN];
    memset(trigger_bodies, 0, sizeof(trigger_bodies));

    if (alpine_has_triggers(control_extract_dir)) {
        for (int i = 0; i < ALPINE_TRIGGER_COUNT; i++)
            alpine_read_trigger_script(control_extract_dir, alpine_trigger_script_name(i), trigger_bodies[i], FLUX_MAX_HOOK_LEN);

        triggers_approved = g_yes || g_scripts_ok;
        if (g_queue && g_queue->pkgs[g_queue_at].scripts_ok) {
            triggers_approved = 1; // shown and asked about before the first install
        } else {
            flux_note("%s ships scripts that will run as root on install:", found.name);
            for (int i = 0; i < ALPINE_TRIGGER_COUNT; i++) {
                if (trigger_bodies[i][0] == '\0') continue;
                printf("\n--- %s ---\n%s\n", alpine_trigger_script_name(i), trigger_bodies[i]);
            }
        }
        if (!triggers_approved) triggers_approved = ask_scripts(found.name, trigger_bodies);

        if (!triggers_approved) {
            flux_err("declined to run %s's install scripts, aborting install", found.name);
            free(installed_files);
            free(file_ptrs);
            return FLUX_ERR_GENERAL;
        }

        if (trigger_bodies[0][0] != '\0') {
            if (flux_stop_hold()) {
                free(installed_files);
                free(file_ptrs);
                return FLUX_ERR_STOPPED;
            }
            flux_step("running .pre-install...");
            if (alpine_run_trigger_script(trigger_bodies[0]) != 0) {
                flux_err(".pre-install failed for %s", found.name);
                free(installed_files);
                free(file_ptrs);
                return FLUX_ERR_BUILD;
            }
            // again: the files extracted before the script made its user or group are owned by root instead
            if (alpine_apk_extract(data_path, destdir) != FLUX_ERR_NONE) {
                flux_err("failed to extract %s", found.name);
                free(installed_files);
                free(file_ptrs);
                return FLUX_ERR_GENERAL;
            }
        }
    }

    // a locally-modified conffile is always a handful of files at most, nowhere near
    // FLUX_MAX_INSTALLED_FILES - that one's heap-allocated elsewhere specifically
    // because it's too big to ever put on the stack
    char protected_paths[64][FLUX_MAX_PATH_LEN];
    int protected_count = 0;
    flux_protect_conffiles(found.name, destdir, file_ptrs, file_count,
                            protected_paths, 64, &protected_count);

    if (flux_stop_hold() && trigger_bodies[0][0] == '\0') {
        free(installed_files);
        free(file_ptrs);
        return FLUX_ERR_STOPPED;
    }
    flux_step("installing to system...");
    flux_history_before(found.name, file_ptrs, file_count);
    if (copy_destdir_to_root(destdir) != FLUX_ERR_NONE) {
        flux_err("failed to copy files to system");
        free(installed_files);
        free(file_ptrs);
        return FLUX_ERR_GENERAL;
    }

    for (int i = 0; i < protected_count; i++)
        flux_warn("%s: kept local changes to %s, new version saved as %s.apk-new", found.name, protected_paths[i], protected_paths[i]);

    if (triggers_approved) {
        const int post_indices[2] = { 1, 2 }; // .post-install, .trigger
        for (int j = 0; j < 2; j++) {
            int i = post_indices[j];
            if (trigger_bodies[i][0] == '\0') continue;
            flux_step("running %s...", alpine_trigger_script_name(i));
            if (alpine_run_trigger_script(trigger_bodies[i]) != 0)
                flux_warn("%s failed for %s, continuing", alpine_trigger_script_name(i), found.name);
        }
    }

    flux_pkg_info_t info;
    memset(&info, 0, sizeof(info));
    strncpy(info.name,    found.name,    FLUX_MAX_NAME_LEN - 1);
    strncpy(info.version, found.version, FLUX_MAX_VERSION_LEN - 1);
    strncpy(info.source,  "alpine",      sizeof(info.source) - 1);
    time_t now = time(NULL);
    struct tm *t = localtime(&now);
    strftime(info.install_date, sizeof(info.install_date), "%Y-%m-%d %H:%M:%S", t);
    info.auto_installed = g_auto_installed;
    flux_db_register(&info, file_ptrs, file_count);
    free(installed_files);
    free(file_ptrs);

    // after the new package owns the shared files, so removing the old one only deletes what is its own
    for (int i = 0; i < superseded_count; i++) {
        flux_step("%s replaces %s", found.name, superseded[i]);
        flux_db_remove(superseded[i]);
    }

    char cleanup[2048];
    snprintf(cleanup, sizeof(cleanup), "rm -rf \"%s\" \"%s\" \"%s\" \"%s\" \"%s\" \"%s\"",
             destdir, control_extract_dir, apk_path, sig_path, control_path, data_path);
    flux_system(cleanup);

    flux_ok("%s v%s installed", found.name, found.version);
    return FLUX_ERR_NONE;
}

int flux_install(int argc, char **argv, const char *usage) {
    while (argc >= 1 && argv[0][0] == '-') {
        if (strcmp(argv[0], "-y") == 0)
            g_yes = 1;
        else if (strcmp(argv[0], "-f") == 0 || strcmp(argv[0], "--force") == 0)
            g_force = 1;
        else if (strcmp(argv[0], "--flatpak") == 0)
            g_flatpak = 1;
        else if (strcmp(argv[0], "-v") == 0 || strcmp(argv[0], "--verbose") == 0)
            g_verbose = 1;
        else if (strcmp(argv[0], "--keep-build-deps") == 0)
            g_keep_build_deps = 1;
        else {
            flux_usage_error(usage);
            return FLUX_ERR_USAGE;
        }
        argv++;
        argc--;
    }

    if (argc < 1) {
        flux_usage_error(usage);
        return FLUX_ERR_USAGE;
    }

    const char *pkg = argv[0];

    // load config
    flux_config_t config;
    memset(&config, 0, sizeof(config));
    int err = flux_load_config(&config);
    if (err != FLUX_ERR_NONE) return err;

    // explicit opt-in only, never an automatic fallback - skips kotodama/Alpine resolution entirely
    if (g_flatpak) {
        int fp_err = try_flatpak_fallback(pkg);
        if (fp_err == FLUX_ERR_NOT_FOUND) {
            flux_err("no match on Flathub for '%s'", pkg);
            return FLUX_ERR_NOT_FOUND;
        }
        return fp_err;
    }

    // top-level call, not one of run_install's own recursive single-package
    // calls (those always pass g_skip_deps=1): resolve everything into one
    // queue, confirm once, download once, then install each entry below
    if (!g_skip_deps)
        return run_install(argc, argv, usage, &config);

    // name alone decides the source: kira-* is always kotodama, everything
    // else is always resolved against Alpine - no recipe-existence probing
    if (!flux_is_kira_pkg(pkg))
        return try_alpine_install(pkg, &config);

    struct stat st;
    if (stat(config.local_repo_path, &st) != 0) {
        flux_err("recipe repo not found at %s", config.local_repo_path);
        flux_err("hint: run 'flux check' to download the recipe repo");
        return FLUX_ERR_GENERAL;
    }

    // parse recipe
    char koto_path[FLUX_MAX_PATH_LEN * 2];
    snprintf(koto_path, sizeof(koto_path), "%s/%s/kotodama", config.local_repo_path, pkg);
    if (stat(koto_path, &st) != 0) {
        flux_err("no recipe found for '%s'", pkg);
        return FLUX_ERR_NOT_FOUND;
    }

    flux_recipe_t recipe;
    memset(&recipe, 0, sizeof(recipe));
    err = parse_kotodama(&recipe, koto_path);
    if (err != FLUX_ERR_NONE) return err;

    int has_source = (strlen(recipe.url) != 0);
    int has_install_hook = (strlen(recipe.hook_install) != 0);
    // pure meta-package: no source to fetch and no install hook to run
    int pure_meta = !has_source && !has_install_hook;
    // a git+URL#branch source with no sha256 pin always tracks that branch's latest
    // commit rather than a specific one - the name+version+cflags cache key has no way
    // to reflect "which commit", so caching one of these would just keep serving
    // whatever commit happened to build first, forever
    int is_floating_git = (has_source && strncmp(recipe.url, "git+", 4) == 0 && strlen(recipe.sha256) == 0);

    const char *source_tag = pure_meta ? "meta-package" : "building from source, kotodama";
    const char *shown_version = recipe.version[0] != '\0' ? recipe.version : "latest";
    if (!g_auto_installed)
        flux_action("Installing %s %s (%s)", recipe.name, shown_version, source_tag);
    else
        flux_step("installing dependency: %s %s (%s)", recipe.name, shown_version, source_tag);

    char recipe_dir[FLUX_MAX_PATH_LEN * 2 + 16];
    snprintf(recipe_dir, sizeof(recipe_dir), "%s/%s", config.local_repo_path, pkg);

    // meta-packages are never marked installed; they're always re-walked so their deps and hooks can pick up changes.
    // a plain install (no -f) still proceeds when the recipe version has moved past what's installed - only an
    // installed package already at the current version is skipped; -f still forces a rebuild at the same version too
    if (has_source && flux_db_is_installed(pkg) && !g_force) {
        if (is_installed_and_current(pkg, &recipe, NULL)) {
            if (!g_auto_installed) flux_db_set_auto_installed(pkg, 0);
            flux_ok("%s is already installed", pkg);
            return FLUX_ERR_NONE;
        }
        flux_pkg_info_t old_info;
        if (flux_db_read_info(pkg, &old_info) == FLUX_ERR_NONE)
            flux_step("updating %s: %s -> %s", pkg, old_info.version, recipe.version);
    }

    // meta-packages never touch the binary cache
    char destdir[256];
    snprintf(destdir, sizeof(destdir), FLUX_BUILD_DIR "/%s-destdir", pkg);
    char cache_key[256];
    memset(cache_key, 0, sizeof(cache_key));
    char cache_path[FLUX_MAX_PATH_LEN];
    int cache_hit = 0;

    if (has_source && !is_floating_git) {
        // NULL target: flux install is always native, and gcc -dumpmachine's output here would
        // otherwise depend on whether gcc itself happens to be installed *yet* at this exact point
        // in the sequence - see the matching comment in collect_deps() above
        if (flux_recipe_cache_key(&recipe, NULL, NULL, cache_key, sizeof(cache_key)) == FLUX_ERR_NONE) {
            if (flux_cache_lookup(cache_key, cache_path, sizeof(cache_path)) == FLUX_ERR_NONE) {
                flux_step("cache hit: %s", cache_path);
                if (flux_cache_verify(cache_path, config.flux_pub_path) == FLUX_ERR_NONE) {
                    char cmd[1024];
                    snprintf(cmd, sizeof(cmd), "rm -rf \"%s\" && mkdir -p \"%s\" && zstd -dc \"%s\" | tar -C \"%s\" -xf -", destdir, destdir, cache_path, destdir);
                    if (flux_make_build_dir() == FLUX_ERR_NONE && flux_system(cmd) == 0)
                        cache_hit = 1;
                }
                if (!cache_hit)
                    flux_warn("cache verification failed, falling back to source");
            } else {
                flux_step("cache miss, building from source");
            }
        } else {
            flux_warn("cache key generation failed, building from source");
        }
    }

    if (cache_hit) {
        // heap, not stack: at FLUX_MAX_INSTALLED_FILES=32768 this is 8MB, and
        // flux_install recurses for dependencies - stacking that per call
        // is exactly what blew the stack installing elogind+polkit together
        char (*installed_files)[FLUX_MAX_PATH_LEN] = malloc((size_t)FLUX_MAX_INSTALLED_FILES * FLUX_MAX_PATH_LEN);
        const char **file_ptrs = malloc((size_t)FLUX_MAX_INSTALLED_FILES * sizeof(char *));
        if (!installed_files || !file_ptrs) {
            free(installed_files);
            free(file_ptrs);
            flux_err("out of memory");
            return FLUX_ERR_GENERAL;
        }
        int file_count = 0;
        collect_files_from_destdir(destdir, installed_files, file_ptrs, &file_count);

        if (refuse_conflicts(recipe.name, file_ptrs, file_count, destdir) != FLUX_ERR_NONE) {
            free(installed_files);
            free(file_ptrs);
            return FLUX_ERR_GENERAL;
        }

        char protected_paths[64][FLUX_MAX_PATH_LEN];
        int protected_count = 0;
        flux_protect_conffiles(recipe.name, destdir, file_ptrs, file_count,
                                protected_paths, 64, &protected_count);

        if (flux_stop_hold()) {
            free(installed_files);
            free(file_ptrs);
            return FLUX_ERR_STOPPED;
        }
        flux_step("installing to system...");
        flux_history_before(recipe.name, file_ptrs, file_count);
        if (copy_destdir_to_root(destdir) != FLUX_ERR_NONE) {
            flux_err("failed to copy cached files to system");
            free(installed_files);
            free(file_ptrs);
            return FLUX_ERR_GENERAL;
        }

        for (int i = 0; i < protected_count; i++)
            flux_warn("%s: kept local changes to %s, new version saved as %s.apk-new", recipe.name, protected_paths[i], protected_paths[i]);

        flux_pkg_info_t info;
        memset(&info, 0, sizeof(info));
        strncpy(info.name,    recipe.name,    FLUX_MAX_NAME_LEN - 1);
        strncpy(info.version, recipe.version, FLUX_MAX_VERSION_LEN - 1);
    strncpy(info.source,  "kotodama",      sizeof(info.source) - 1);
        flux_rebuild_stamp(&recipe, NULL, info.built_with, sizeof(info.built_with));
        time_t now = time(NULL);
        struct tm *t = localtime(&now);
        strftime(info.install_date, sizeof(info.install_date), "%Y-%m-%d %H:%M:%S", t);
        info.auto_installed = g_auto_installed;
        flux_db_register(&info, file_ptrs, file_count);
        free(installed_files);
        free(file_ptrs);

        char cleanup[512];
        snprintf(cleanup, sizeof(cleanup), "rm -rf \"%s\"", destdir);
        flux_system(cleanup);

        if (run_post_install_hook(recipe.hook_post_install, recipe_dir) != 0) {
            flux_err("post-install failed");
            return FLUX_ERR_BUILD;
        }

        flux_ok("%s v%s installed", pkg, recipe.version);
        return FLUX_ERR_NONE;
    }

    if (pure_meta) {
        if (run_post_install_hook(recipe.hook_post_install, recipe_dir) != 0) {
            flux_err("post-install failed");
            return FLUX_ERR_BUILD;
        }

        flux_pkg_info_t info;
        memset(&info, 0, sizeof(info));
        strncpy(info.name,    recipe.name,    FLUX_MAX_NAME_LEN - 1);
        strncpy(info.version, recipe.version, FLUX_MAX_VERSION_LEN - 1);
    strncpy(info.source,  "kotodama",      sizeof(info.source) - 1);
        flux_rebuild_stamp(&recipe, NULL, info.built_with, sizeof(info.built_with));
        time_t now_m = time(NULL);
        struct tm *t_m = localtime(&now_m);
        strftime(info.install_date, sizeof(info.install_date), "%Y-%m-%d %H:%M:%S", t_m);
        info.auto_installed = g_auto_installed;
        flux_history_before(recipe.name, NULL, 0);
        flux_db_register(&info, NULL, 0);
        flux_ok("%s v%s installed", pkg, recipe.version);
        return FLUX_ERR_NONE;
    }

    char build_dir[256];
    char tarball[512];
    char git_resolved_commit[65] = {0}; // set below for a git+ source, stays empty otherwise

    snprintf(build_dir, sizeof(build_dir), FLUX_BUILD_DIR "/%s", pkg);
    tarball[0] = '\0';

    char cmd[512];
    if (flux_make_build_dir() != FLUX_ERR_NONE) return FLUX_ERR_GENERAL;

    int is_git = (has_source && strncmp(recipe.url, "git+", 4) == 0);

    if (is_git) {
        char git_url[512], git_branch[256];
        flux_split_git_source(recipe.url, git_url, sizeof(git_url), git_branch, sizeof(git_branch));

        flux_step("cloning: %s", git_url);
        char clone_cmd[2048];
        clone_command(pkg, recipe.url, "", clone_cmd, sizeof(clone_cmd));
        if (g_queue && g_queue->pkgs[g_queue_at].cloned) {
            flux_step("using the pre-fetched clone...");
        } else if (flux_system(clone_cmd) != 0) {
            flux_err("failed to clone git repository");
            return FLUX_ERR_NETWORK;
        }

        // recorded regardless of whether sha256 is set, so a floating source (no pin)
        // has something to compare its next remote check against
        char sha_cmd[640];
        snprintf(sha_cmd, sizeof(sha_cmd), "git -C \"%s\" rev-parse HEAD", build_dir);
        flux_read_command(sha_cmd, git_resolved_commit, sizeof(git_resolved_commit));

        // a rolling recipe leaves version empty - the commit it built is its version
        if (recipe.version[0] == '\0' && git_resolved_commit[0] != '\0')
            snprintf(recipe.version, sizeof(recipe.version), "%.7s", git_resolved_commit);

        if (strlen(recipe.sha256) > 0 && strcmp(git_resolved_commit, recipe.sha256) != 0) {
            flux_err("commit mismatch (expected %s, got %s)", recipe.sha256, git_resolved_commit);
            return FLUX_ERR_GENERAL;
        }
    } else if (has_source) {
        const char *url_basename = strrchr(recipe.url, '/');
        url_basename = url_basename ? url_basename + 1 : recipe.url;
        snprintf(tarball, sizeof(tarball), FLUX_BUILD_DIR "/%s", url_basename);

        if (stat(tarball, &st) == 0 && st.st_size > 0) {
            // install_batch's download phase already pulled this one in as
            // part of the batch's aggregated progress bar
            flux_step("using pre-fetched source...");
        } else {
            flux_step("fetching source...");
            if (fetch_source(recipe.url, tarball) != 0) {
                flux_err("failed to fetch source");
                return FLUX_ERR_NETWORK;
            }
        }

        flux_step("verifying checksum...");
        if (verify_sha256(tarball, recipe.sha256) != 0) {
            flux_err("checksum verification failed");
            return FLUX_ERR_GENERAL;
        }

        flux_step("extracting...");
        if (extract_tarball(tarball, build_dir) != 0) {
            flux_err("failed to extract tarball");
            return FLUX_ERR_GENERAL;
        }
    } else {
        snprintf(cmd, sizeof(cmd), "mkdir -p \"%s\"", build_dir);
        flux_system(cmd);
    }

    // what a build that was stopped had put there is no part of this one
    snprintf(cmd, sizeof(cmd), "rm -rf \"%s\" && mkdir -p \"%s\"", destdir, destdir);
    flux_system(cmd);

    flux_step("running pre-build...");
    if (run_hook(recipe.hook_pre_build, build_dir, destdir, recipe_dir) != 0) {
        flux_err("pre-build failed");
        return FLUX_ERR_BUILD;
    }

    flux_step("building...");
    if (run_hook(recipe.hook_build, build_dir, destdir, recipe_dir) != 0) {
        flux_err("build failed");
        return FLUX_ERR_BUILD;
    }

    flux_step("running post-build...");
    if (run_hook(recipe.hook_post_build, build_dir, destdir, recipe_dir) != 0) {
        flux_err("post-build failed");
        return FLUX_ERR_BUILD;
    }

    flux_step("installing files...");
    if (run_hook(recipe.hook_install, build_dir, destdir, recipe_dir) != 0) {
        flux_err("install hook failed");
        return FLUX_ERR_BUILD;
    }

    // heap, not stack: at FLUX_MAX_INSTALLED_FILES=32768 this is 8MB, and
    // flux_install recurses for dependencies - stacking that per call is
    // exactly what blew the stack installing elogind+polkit together
    char (*installed_files)[FLUX_MAX_PATH_LEN] = malloc((size_t)FLUX_MAX_INSTALLED_FILES * FLUX_MAX_PATH_LEN);
    const char **file_ptrs = malloc((size_t)FLUX_MAX_INSTALLED_FILES * sizeof(char *));
    if (!installed_files || !file_ptrs) {
        free(installed_files);
        free(file_ptrs);
        flux_err("out of memory");
        return FLUX_ERR_GENERAL;
    }
    int file_count = 0;
    collect_files_from_destdir(destdir, installed_files, file_ptrs, &file_count);

    if (refuse_conflicts(recipe.name, file_ptrs, file_count, destdir) != FLUX_ERR_NONE) {
        free(installed_files);
        free(file_ptrs);
        return FLUX_ERR_GENERAL;
    }

    char protected_paths[64][FLUX_MAX_PATH_LEN];
    int protected_count = 0;
    flux_protect_conffiles(recipe.name, destdir, file_ptrs, file_count,
                            protected_paths, 64, &protected_count);

    if (flux_stop_hold()) {
        free(installed_files);
        free(file_ptrs);
        return FLUX_ERR_STOPPED;
    }
    flux_step("installing to system...");
    flux_history_before(recipe.name, file_ptrs, file_count);
    if (copy_destdir_to_root(destdir) != FLUX_ERR_NONE) {
        flux_err("failed to copy files to system");
        free(installed_files);
        free(file_ptrs);
        return FLUX_ERR_GENERAL;
    }

    for (int i = 0; i < protected_count; i++)
        flux_warn("%s: kept local changes to %s, new version saved as %s.apk-new", recipe.name, protected_paths[i], protected_paths[i]);

    flux_pkg_info_t info;
    time_t now = time(NULL);
    struct tm *t = localtime(&now);
    memset(&info, 0, sizeof(info));
    strncpy(info.name,    recipe.name,    FLUX_MAX_NAME_LEN - 1);
    strncpy(info.version, recipe.version, FLUX_MAX_VERSION_LEN - 1);
    strncpy(info.source,  "kotodama",      sizeof(info.source) - 1);
        flux_rebuild_stamp(&recipe, NULL, info.built_with, sizeof(info.built_with));
    strncpy(info.git_commit, git_resolved_commit, sizeof(info.git_commit) - 1);
    strftime(info.install_date, sizeof(info.install_date), "%Y-%m-%d %H:%M:%S", t);
    info.auto_installed = g_auto_installed;
    flux_db_register(&info, file_ptrs, file_count);
    free(installed_files);
    free(file_ptrs);

    if (strlen(cache_key) > 0)
        flux_cache_store(cache_key, destdir, config.flux_secret_key_path);

    char cleanup_cmd[1024];
    if (strlen(tarball) > 0) {
        snprintf(cleanup_cmd, sizeof(cleanup_cmd), "rm -rf \"%s\" \"%s\" \"%s\"", build_dir, destdir, tarball);
    } else {
        snprintf(cleanup_cmd, sizeof(cleanup_cmd), "rm -rf \"%s\" \"%s\"", build_dir, destdir);
    }
    flux_system(cleanup_cmd);

    if (run_post_install_hook(recipe.hook_post_install, recipe_dir) != 0) {
        flux_err("post-install failed");
        return FLUX_ERR_BUILD;
    }

    flux_ok("%s v%s installed", pkg, recipe.version);
    return FLUX_ERR_NONE;
}

// what the end of a batch says about a package that did not make it; from/to: its part of the log
typedef struct {
    const char *name;
    int dependency, err;
    char reason[256];
    long from, to;
} failure_t;

static void note_failure(failure_t *f) {
    f->to = flux_ui_log_position();
    snprintf(f->reason, sizeof(f->reason), "%s", flux_ui_last_error());
    // "less: failed to extract", not "less: failed to extract less"
    size_t said = strlen(f->reason), name = strlen(f->name);
    if (said > name + 1 && f->reason[said - name - 1] == ' ' && strcmp(f->reason + said - name, f->name) == 0)
        f->reason[said - name - 1] = '\0';
    if (!flux_ui_on() || !f->reason[0]) return;
    char text[400];
    snprintf(text, sizeof(text), "%s: %s", f->name, f->reason);
    flux_ui_item_failed();
    flux_ui_say(FLUX_RED, "\xe2\x9c\x97", text);
}

static void print_failures(const failure_t *failures, int count) {
    if (count == 0) return;
    const char *muted = flux_color(FLUX_MUTED), *reset = flux_color(FLUX_RESET);
    for (int i = 0; i < count; i++) {
        printf("\n%s\xe2\x9c\x97%s %s%s%s%s  %s\n", flux_color(FLUX_RED), reset, flux_color(FLUX_BRIGHT), failures[i].name, reset,
               failures[i].dependency ? " (dependency)" : "", failures[i].reason);
        if (i < 5) flux_ui_print_excerpt(failures[i].from, failures[i].to, 3);
    }
    printf("\n  %slog%s    %s\n", muted, reset, flux_ui_log_path());
    if (g_keep_reasons) return; // 'flux upgrade' says how to try again
    printf("  %sretry%s  sudo flux install", muted, reset);
    for (int i = 0; i < count; i++) printf(" %s", failures[i].name);
    printf("\n");
}

// fonts, icons, menus: silent and slow enough to look stuck when it only happened as flux exits
static void finish_triggers(void) {
    flux_ui_phase("updating the fonts, icons and menus", 0);
    flux_run_triggers();
}

// everything the asked for packages need, in dependency order. Called again on the same ctx, it starts over
static int resolve_queue(int argc, char **argv, flux_config_t *config, collect_ctx_t *ctx, flux_install_queue_t *queue) {
    alpine_repos_t repos = ctx->repos;
    int repos_loaded = ctx->repos_loaded;
    memset(ctx, 0, sizeof(*ctx));
    ctx->repos = repos;
    ctx->repos_loaded = repos_loaded;
    ctx->config = config;
    ctx->roots = argv;
    ctx->root_count = argc;
    memset(queue, 0, sizeof(*queue));
    char visited[FLUX_MAX_INSTALL_QUEUE][FLUX_MAX_NAME_LEN];
    memset(visited, 0, sizeof(visited));
    int visited_count = 0;

    for (int i = 0; i < argc; i++) {
        if (flux_is_kira_pkg(argv[i])) {
            char koto_path[FLUX_MAX_PATH_LEN * 2];
            snprintf(koto_path, sizeof(koto_path), "%s/%s/kotodama", config->local_repo_path, argv[i]);
            struct stat st;
            if (stat(koto_path, &st) != 0) {
                flux_err("no recipe found for '%s'", argv[i]);
                return FLUX_ERR_NOT_FOUND;
            }
        }
        int err = collect_deps(argv[i], ctx, queue, visited, &visited_count);
        if (err != FLUX_ERR_NONE) return err;
        // asked for by name, already there: it was wanted, not only a dependency (autoremove must keep it)
        if (!g_auto_installed && !g_keep_reasons && flux_db_is_installed(argv[i]))
            flux_db_set_auto_installed(argv[i], 0);
    }
    return FLUX_ERR_NONE;
}

// what a stopped batch had fetched ahead: the next one gets its own, and this can be gigabytes
static void remove_unused(const flux_install_queue_t *queue, const unsigned char *installed, const flux_download_item_t *downloads, int count) {
    char path[FLUX_MAX_PATH_LEN + 32];
    for (int i = 0; i < count; i++) {
        remove(downloads[i].dest);
        snprintf(path, sizeof(path), "%s.part", downloads[i].dest);
        remove(path);
    }
    for (int i = 0; i < queue->count; i++) {
        if (!queue->pkgs[i].cloned || installed[i]) continue;
        snprintf(path, sizeof(path), "rm -rf \"" FLUX_BUILD_DIR "/%s\"", queue->pkgs[i].name);
        flux_system(path);
    }
}

// resolves one or more top-level package names into a single queue, confirms
// once (a readable grid past one entry), downloads everything at once, then
// installs each queue member in dependency order - each install is still a
// recursive single-package call (g_skip_deps = 1, since
// resolution/confirmation already happened above)
static int install_queue(int argc, char **argv, flux_config_t *config) {
    double started = flux_now_seconds();
    flux_ui_phase("working out what is needed", 0);

    flux_install_queue_t queue;
    collect_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    for (;;) {
        int err = resolve_queue(argc, argv, config, &ctx, &queue);
        if (err != FLUX_ERR_NONE) { alpine_repos_free(&ctx.repos); return err; }
        if (!ctx.repos_loaded) break;
        find_replaced(&queue, &ctx.repos);
        int kept = 0;
        for (int i = 0; i < argc; i++)
            if (!g_keep_reasons || !is_replaced(argv[i])) argv[kept++] = argv[i];
        if (kept == argc) break;
        argc = kept;
    }
    for (int i = 0; i < g_replaced_count; i++) flux_step("%s will replace %s", g_replaced[i].by, g_replaced[i].name);

    if (queue.count == 0) {
        flux_ok("all packages are already installed");
        alpine_repos_free(&ctx.repos);
        return FLUX_ERR_NONE;
    }

    // a single resolved package (the common case) skips the table/bars entirely -
    // same light experience as installing one package always had
    if (queue.count == 1) {
        g_skip_deps = 1;
        g_auto_installed = !is_requested_root(&ctx, queue.pkgs[0].name) || only_a_dependency(queue.pkgs[0].name);
        char *one_argv[] = { queue.pkgs[0].name };
        failure_t failure = {.name = queue.pkgs[0].name, .dependency = g_auto_installed, .from = flux_ui_log_position()};
        int live = flux_ui_on();
        flux_ui_keep_log();
        flux_ui_phase("installing", 1);
        flux_ui_item(queue.pkgs[0].name, queue.pkgs[0].version);
        g_active_repos = ctx.repos_loaded ? &ctx.repos : NULL;
        int updated = flux_db_is_installed(queue.pkgs[0].name);
        flux_stop_begin();
        int err = flux_install(1, one_argv, "flux install <pkg>");
        flux_stop_release();
        if (err != FLUX_ERR_NONE && flux_stopped()) err = FLUX_ERR_STOPPED;
        g_active_repos = NULL;
        g_skip_deps = 0;
        g_auto_installed = 0;
        if (live) {
            if (err == FLUX_ERR_NONE) finish_triggers();
            if (err != FLUX_ERR_STOPPED) note_failure(&failure);
            char said[256], took[32];
            snprintf(said, sizeof(said), "%s", flux_ui_last_ok());
            flux_format_seconds(flux_now_seconds() - started, took, sizeof(took));
            flux_stop_end();
            flux_ui_end();
            if (err == FLUX_ERR_NONE) flux_ok("%s in %s", said, took);
            else if (err != FLUX_ERR_STOPPED) print_failures(&failure, 1);
        }
        flux_stop_end();
        if (err == FLUX_ERR_STOPPED) flux_warn("stopped, %s was not %s", queue.pkgs[0].name, updated ? "updated" : "installed");
        if (err == FLUX_ERR_NONE && updated) flux_print_restart();
        alpine_repos_free(&ctx.repos);
        return err;
    }

    // packages this run pulls in only to compile something, that were not on the system before: removed
    // again once everything is installed. A dep that was already installed (even if it is being upgraded)
    // is never touched, nor anything a root or a runtime dep needs
    unsigned char build_only[FLUX_MAX_INSTALL_QUEUE];
    int build_only_count = 0;
    for (int i = 0; i < queue.count; i++) {
        build_only[i] = !g_keep_build_deps && !is_requested_root(&ctx, queue.pkgs[i].name) &&
                        !ctx.queue_rt[i] && !flux_db_is_installed(queue.pkgs[i].name);
        build_only_count += build_only[i];
    }

    flux_grid_item_t rows[FLUX_MAX_INSTALL_QUEUE];
    long total_download_bytes = 0;
    int built_count = 0;
    for (int i = 0; i < queue.count; i++) {
        strncpy(rows[i].col1, queue.pkgs[i].name, FLUX_MAX_NAME_LEN - 1);

        if (queue.pkgs[i].source == 'A') {
            flux_pkg_info_t old;
            if (flux_db_read_info(queue.pkgs[i].name, &old) == FLUX_ERR_NONE && strcmp(old.version, queue.pkgs[i].version) != 0)
                snprintf(rows[i].col2, sizeof(rows[i].col2), "%s -> %s", old.version, queue.pkgs[i].version);
            else
                strncpy(rows[i].col2, queue.pkgs[i].version, sizeof(rows[i].col2) - 1);
            total_download_bytes += queue.pkgs[i].size;
            continue;
        }

        total_download_bytes += queue.pkgs[i].size;
        char kp[FLUX_MAX_PATH_LEN * 2 + 16];
        snprintf(kp, sizeof(kp), "%s/%s/kotodama", config->local_repo_path, queue.pkgs[i].name);
        flux_recipe_t r;
        memset(&r, 0, sizeof(r));
        parse_kotodama(&r, kp);
        built_count += !queue.pkgs[i].cached && (r.url[0] || r.hook_install[0]);

        // a rolling recipe has no version of its own: the commit the last check found, else "latest"
        char next[FLUX_MAX_VERSION_LEN];
        snprintf(next, sizeof(next), "%s", r.version);
        if (next[0] == '\0') {
            flux_found_update_version(queue.pkgs[i].name, next, sizeof(next));
            if (next[0] == '\0') snprintf(next, sizeof(next), "latest");
        }
        flux_pkg_info_t old_info;
        if (flux_db_read_info(queue.pkgs[i].name, &old_info) == FLUX_ERR_NONE && strcmp(old_info.version, next) != 0)
            snprintf(rows[i].col2, sizeof(rows[i].col2), "%s -> %s", old_info.version, next);
        else
            strncpy(rows[i].col2, next, sizeof(rows[i].col2) - 1);
    }

    char title[64];
    snprintf(title, sizeof(title), "%d package%s will be installed",
             queue.count, queue.count == 1 ? "" : "s");
    char footer[160];
    char bytes[32];
    flux_format_bytes((double)total_download_bytes, bytes, sizeof(bytes));
    if (built_count > 0) snprintf(footer, sizeof(footer), "%s to download (+%d built from source)", bytes, built_count);
    else snprintf(footer, sizeof(footer), "%s to download", bytes);
    if (build_only_count > 0) {
        size_t used = strlen(footer);
        snprintf(footer + used, sizeof(footer) - used, ", %d build-only removed afterwards", build_only_count);
    }

    int live = flux_ui_pause();
    printf("\n");
    flux_print_grid(title, rows, queue.count, footer);
    printf("\nProceed? [Y/n] ");
    fflush(stdout);
    if (g_yes) {
        printf("Y\n");
    } else {
        char answer[8] = {0};
        if (fgets(answer, sizeof(answer), stdin)) {
            if (answer[0] == 'n' || answer[0] == 'N') {
                printf("Aborted.\n");
                alpine_repos_free(&ctx.repos);
                return FLUX_ERR_NONE;
            }
        }
    }
    printf("\n");
    if (live) flux_ui_resume();
    flux_ui_keep_log();
    flux_stop_begin();

    // download phase: kira-* plain-tarball sources and Alpine .apk fetches together - alpine_apk_download()/the kira-* tarball check
    // in flux_install() both recognize an already-fetched file and skip re-downloading it
    //
    // heap, not stack: at 520 bytes/entry this is by far the largest of run_install's several
    // FLUX_MAX_INSTALL_QUEUE-sized arrays - the others stay on the stack, this one alone is
    // worth moving given how much it multiplies out to
    flux_download_item_t *downloads = calloc(FLUX_MAX_INSTALL_QUEUE, sizeof(flux_download_item_t));
    if (!downloads) {
        flux_err("out of memory");
        alpine_repos_free(&ctx.repos);
        return FLUX_ERR_GENERAL;
    }
    int download_count = 0;
    char arch[ALPINE_MAX_ARCH_LEN];
    alpine_arch_from_target(config->package_target, arch, sizeof(arch));

    for (int i = 0; i < queue.count; i++) {
        if (queue.pkgs[i].source == 'A') {
            const char *repo = NULL;
            const alpine_pkg_t *p = alpine_repos_find_by_name(&ctx.repos, queue.pkgs[i].name, &repo);
            if (!p) continue;
            char url[FLUX_MAX_URL_LEN];
            alpine_apk_url(config, repo, arch, p->name, p->version, url, sizeof(url));
            strncpy(downloads[download_count].url, url, FLUX_MAX_URL_LEN - 1);
            snprintf(downloads[download_count].dest, sizeof(downloads[download_count].dest),
                     FLUX_BUILD_DIR "/%s-%s.apk", p->name, p->version);
            downloads[download_count].known_size = p->size;
            download_count++;
            continue;
        }

        char kp[FLUX_MAX_PATH_LEN * 2 + 16];
        snprintf(kp, sizeof(kp), "%s/%s/kotodama", config->local_repo_path, queue.pkgs[i].name);
        flux_recipe_t r;
        memset(&r, 0, sizeof(r));
        parse_kotodama(&r, kp);

        int has_source = (strlen(r.url) != 0);
        int is_git = (has_source && strncmp(r.url, "git+", 4) == 0);
        if (!has_source || is_git) continue;

        if (queue.pkgs[i].cached) {
            char cache_key[256], path[FLUX_MAX_PATH_LEN], url[FLUX_MAX_URL_LEN];
            memset(cache_key, 0, sizeof(cache_key));
            if (download_count + 2 <= FLUX_MAX_INSTALL_QUEUE &&
                flux_recipe_cache_key(&r, &ctx.repos, NULL, cache_key, sizeof(cache_key)) == FLUX_ERR_NONE &&
                flux_cache_lookup_local(cache_key, path, sizeof(path)) != FLUX_ERR_NONE &&
                flux_cache_url(cache_key, url, sizeof(url)) == FLUX_ERR_NONE) {
                flux_cache_items(cache_key, url, queue.pkgs[i].size, &downloads[download_count]);
                download_count += 2;
            }
            continue;
        }

        const char *url_basename = strrchr(r.url, '/');
        url_basename = url_basename ? url_basename + 1 : r.url;
        flux_download_item_t *item = &downloads[download_count];
        strncpy(item->url, r.url, FLUX_MAX_URL_LEN - 1);
        snprintf(item->dest, sizeof(item->dest), FLUX_BUILD_DIR "/%s", url_basename);
        item->known_size = 0;
        // several recipes can share one source (Android's build-tools): two downloads at once would write the same file
        int shared = 0;
        for (int j = 0; j < download_count && !shared; j++) shared = strcmp(downloads[j].dest, item->dest) == 0;
        download_count += !shared;
    }

    if (download_count > 0) {
        if (flux_make_build_dir() != FLUX_ERR_NONE) {
            free(downloads);
            alpine_repos_free(&ctx.repos);
            return FLUX_ERR_GENERAL;
        }
        // a non-NONE return here just means one or more items didn't pre-fetch - not fatal,
        // since each package's own install step below retries its own download if the file
        // isn't already there (see alpine_apk_download); only a package that fails *that*
        // retry too actually fails, same as any other individual install failure
        flux_download_batch(downloads, download_count);
        // a cached package without its signature is no use: its own install step then gets both again
        for (int i = 1; i < download_count; i++) {
            size_t n = strlen(downloads[i].dest);
            if (n > 8 && strcmp(downloads[i].dest + n - 8, ".minisig") == 0 && access(downloads[i].dest, F_OK) != 0)
                remove(downloads[i - 1].dest);
        }
    }
    if (!flux_stopped()) clone_sources(&queue, config);
    if (!g_yes && !flux_stopped() && !ask_all_scripts(&queue, &ctx.repos) && !flux_stopped()) {
        flux_stop_end();
        flux_ui_end();
        printf("Aborted, nothing was installed.\n");
        free(downloads);
        alpine_repos_free(&ctx.repos);
        return FLUX_ERR_GENERAL;
    }

    // install phase: each package's own fetch/verify/extract/install lines go to the log, or without a live area are
    // left out unless -v
    int quiet = !g_verbose && !live;
    if (quiet) flux_set_quiet(1);
    flux_ui_phase("installing", queue.count);

    int saved_force = g_force;
    // one bad package (a dead mirror, a build that doesn't compile on this machine, whatever)
    // used to abort every package queued after it, including ones with nothing to do with the
    // failure - each is now attempted regardless, and everything that didn't make it is reported
    // together at the end instead of stopping the batch at the first name that fails
    static failure_t failures[FLUX_MAX_INSTALL_QUEUE];
    int failed_count = 0;
    int installed_count = 0, updated_count = 0, stopped = 0;
    unsigned char installed_ok[FLUX_MAX_INSTALL_QUEUE];
    memset(installed_ok, 0, sizeof(installed_ok));
    g_active_repos = &ctx.repos;
    g_queue = &queue;
    for (int i = 0; i < queue.count && !stopped; i++) {
        if (flux_stopped()) { stopped = 1; break; }
        int is_root = 0;
        for (int j = 0; j < argc; j++) {
            if (strcmp(argv[j], queue.pkgs[i].name) == 0) { is_root = 1; break; }
        }
        failure_t *f = &failures[failed_count];
        *f = (failure_t){.name = queue.pkgs[i].name, .dependency = !is_root, .from = flux_ui_log_position()};
        flux_ui_item(queue.pkgs[i].name, rows[i].col2);
        if (!live) {
            printf("  (%d/%d) %s\n", i + 1, queue.count, queue.pkgs[i].name);
            fflush(stdout);
        }
        g_queue_at = i;
        g_auto_installed = !is_root || only_a_dependency(queue.pkgs[i].name);
        g_force = is_root ? saved_force : 0; // deps are never force-reinstalled, only roots are - same rule as the single-package path
        g_skip_deps = 1;
        int updated = flux_db_is_installed(queue.pkgs[i].name);
        char *one_argv[] = { queue.pkgs[i].name };
        int err = flux_install(1, one_argv, "flux install <pkg>");
        flux_stop_release();
        g_skip_deps = 0;
        if (err != FLUX_ERR_NONE && flux_stopped()) {
            stopped = 1; // cut short, not failed
        } else if (err != FLUX_ERR_NONE) {
            f->err = err;
            note_failure(f);
            failed_count++;
        } else {
            installed_count++;
            updated_count += updated;
            installed_ok[i] = 1;
        }
    }
    flux_ui_keep_line(stopped ? (double)(installed_count + failed_count) / queue.count : 1);
    if (quiet) flux_set_quiet(0);

    if (stopped) {
        if (!live) flux_warn("stopped: %d of %d packages installed", installed_count, queue.count);
        remove_unused(&queue, installed_ok, downloads, download_count);
    } else if (failed_count == 0) {
        flux_ok("%d packages installed", queue.count);
    } else {
        flux_ok("%d/%d packages installed", installed_count, queue.count);
    }
    if (failed_count > 0) {
        flux_err("failed to install:");
        for (int i = 0; i < failed_count; i++)
            printf("  %s%s\n", failures[i].name, failures[i].dependency ? " (dependency)" : "");
    }

    int kept_count = 0;
    if (build_only_count > 0) {
        // after a failure the toolchain stays: the user may want to retry or look at the build,
        // and 'flux autoremove' collects it later anyway
        if (failed_count > 0 || stopped) {
            for (int i = 0; i < queue.count; i++) kept_count += build_only[i] && installed_ok[i];
            if (kept_count > 0)
                flux_step("%d build-only package%s kept because not everything was installed, 'flux autoremove' removes %s",
                          kept_count, kept_count == 1 ? "" : "s", kept_count == 1 ? "it" : "them");
        } else {
            flux_action("Removing %d build-only package%s", build_only_count, build_only_count == 1 ? "" : "s");
            flux_ui_phase("removing what was only needed to build", 0);
            for (int i = 0; i < queue.count; i++) {
                if (!build_only[i] || !installed_ok[i]) continue;
                if (flux_db_remove(queue.pkgs[i].name) == FLUX_ERR_NONE)
                    flux_step("removed %s", queue.pkgs[i].name);
                else
                    flux_warn("could not remove %s", queue.pkgs[i].name);
            }
        }
    }

    if (live) {
        finish_triggers();
        char took[32];
        flux_stop_end();
        flux_ui_end();
        flux_format_seconds(flux_now_seconds() - started, took, sizeof(took));
        if (stopped) flux_warn("stopped after %s: %d of %d packages installed", took, installed_count, queue.count);
        else if (failed_count == 0) flux_ok("%d packages installed in %s", queue.count, took);
        else if (installed_count > 0) flux_ok("%d of %d packages installed in %s", installed_count, queue.count, took);
        print_failures(failures, failed_count);
        if (kept_count > 0)
            flux_step("%d build-only package%s kept, 'flux autoremove' removes %s",
                      kept_count, kept_count == 1 ? "" : "s", kept_count == 1 ? "it" : "them");
    }
    flux_stop_end();
    if (updated_count > 0) flux_print_restart();

    int overall_err = FLUX_ERR_NONE;
    for (int i = 0; i < failed_count; i++) {
        if (!failures[i].dependency) { overall_err = failures[i].err; break; } // a root's own failure is the most specific error to surface
        if (overall_err == FLUX_ERR_NONE) overall_err = FLUX_ERR_DEPENDENCY;
    }
    if (stopped) overall_err = FLUX_ERR_STOPPED;

    g_auto_installed = 0;
    g_active_repos = NULL;
    g_queue = NULL;
    g_force = saved_force;
    free(downloads);
    alpine_repos_free(&ctx.repos);
    return overall_err;
}

static int run_install(int argc, char **argv, const char *usage, flux_config_t *config) {
    (void)usage;
    if (!g_verbose) flux_ui_begin(g_keep_reasons ? "upgrade" : "install");
    int err = install_queue(argc, argv, config);
    flux_ui_end();
    return err;
}
