#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../include/parser.h"
#include "../include/util.h"

int parse_kotodama(flux_recipe_t *recipe, const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return FLUX_ERR_KOTODAMA;

    char line[2048];
    koto_state_t state = KOTO_NONE;
    int bdep_i = 0;
    int rdep_i = 0;
    int rebuild_i = 0;

    while (fgets(line, sizeof(line), f)) {
        strip_newline(line);
        char *trimmed = trim_left(line);

        // outside hook bodies a leading '#' is a comment; inside one it's legitimate content (shell comment, embedded cpp directive, etc.)
        int in_hook = (state == KOTO_HOOK_PRE_BUILD || state == KOTO_HOOK_BUILD ||
                       state == KOTO_HOOK_POST_BUILD || state == KOTO_HOOK_INSTALL ||
                       state == KOTO_HOOK_POST_INSTALL);
        if (!in_hook && (*trimmed == '\0' || *trimmed == '#')) continue;
        if (in_hook && *trimmed == '\0') continue;

        if (strcmp(trimmed, "[meta]") == 0) { state = KOTO_META; continue; }
        if (strcmp(trimmed, "[source]") == 0) { state = KOTO_SOURCE; continue; }
        if (strcmp(trimmed, "[deps]") == 0) { state = KOTO_DEPS; continue; }
        if (strcmp(trimmed, "[build]") == 0) { state = KOTO_BUILD; continue; }

        if (strcmp(trimmed, "%pre-build") == 0) { state = KOTO_HOOK_PRE_BUILD; continue; }
        if (strcmp(trimmed, "%build") == 0) { state = KOTO_HOOK_BUILD; continue; }
        if (strcmp(trimmed, "%post-build") == 0) { state = KOTO_HOOK_POST_BUILD; continue; }
        if (strcmp(trimmed, "%install") == 0) { state = KOTO_HOOK_INSTALL; continue; }
        if (strcmp(trimmed, "%post-install") == 0) { state = KOTO_HOOK_POST_INSTALL; continue; }

        if (state == KOTO_HOOK_PRE_BUILD) {
            strncat(recipe->hook_pre_build, trimmed, FLUX_MAX_HOOK_LEN - strlen(recipe->hook_pre_build) - 1);
            strncat(recipe->hook_pre_build, "\n", FLUX_MAX_HOOK_LEN - strlen(recipe->hook_pre_build) - 1);
            continue;
        }
        if (state == KOTO_HOOK_BUILD) {
            strncat(recipe->hook_build, trimmed, FLUX_MAX_HOOK_LEN - strlen(recipe->hook_build) - 1);
            strncat(recipe->hook_build, "\n", FLUX_MAX_HOOK_LEN - strlen(recipe->hook_build) - 1);
            continue;
        }
        if (state == KOTO_HOOK_POST_BUILD) {
            strncat(recipe->hook_post_build, trimmed, FLUX_MAX_HOOK_LEN - strlen(recipe->hook_post_build) - 1);
            strncat(recipe->hook_post_build, "\n", FLUX_MAX_HOOK_LEN - strlen(recipe->hook_post_build) - 1);
            continue;
        }
        if (state == KOTO_HOOK_INSTALL) {
            strncat(recipe->hook_install, trimmed, FLUX_MAX_HOOK_LEN - strlen(recipe->hook_install) - 1);
            strncat(recipe->hook_install, "\n", FLUX_MAX_HOOK_LEN - strlen(recipe->hook_install) - 1);
            continue;
        }
        if (state == KOTO_HOOK_POST_INSTALL) {
            strncat(recipe->hook_post_install, trimmed, FLUX_MAX_HOOK_LEN - strlen(recipe->hook_post_install) - 1);
            strncat(recipe->hook_post_install, "\n", FLUX_MAX_HOOK_LEN - strlen(recipe->hook_post_install) - 1);
            continue;
        }

        char *eq = strchr(trimmed, '=');
        if (!eq) continue;

        *eq = '\0';
        char *key = trimmed;
        char *val = eq + 1;
        trim_right(key);
        key = trim_left(key);
        val = trim_left(val);
        trim_right(val);

        if (state == KOTO_META) {
            if (strcmp(key, "name") == 0) strncpy(recipe->name, val, FLUX_MAX_NAME_LEN - 1);
            if (strcmp(key, "version") == 0) strncpy(recipe->version, val, FLUX_MAX_VERSION_LEN - 1);
            if (strcmp(key, "description") == 0) strncpy(recipe->description, val, FLUX_MAX_DESC_LEN - 1);
            if (strcmp(key, "license") == 0) strncpy(recipe->license, val, FLUX_MAX_LICENSE_LEN - 1);
            if (strcmp(key, "category") == 0) strncpy(recipe->category, val, sizeof(recipe->category) - 1);
            if (strcmp(key, "size") == 0) recipe->size = atoi(val);
            if (strcmp(key, "no_sysroot_stage") == 0) recipe->no_sysroot_stage = (strcmp(val, "true") == 0);
        }
        if (state == KOTO_SOURCE) {
            if (strcmp(key, "url") == 0) strncpy(recipe->url, val, FLUX_MAX_URL_LEN - 1);
            if (strcmp(key, "sha256") == 0) strncpy(recipe->sha256, val, FLUX_MAX_SHA256_LEN - 1);
        }
        if (state == KOTO_BUILD) {
            if (strcmp(key, "cflags") == 0) strncpy(recipe->cflags, val, FLUX_MAX_CFLAGS_LEN - 1);
            if (strcmp(key, "ldflags") == 0) strncpy(recipe->ldflags, val, FLUX_MAX_LDFLAGS_LEN - 1);
        }
        if (state == KOTO_DEPS) {
            if (strcmp(key, "rebuild_on") == 0) {
                char tmp[2048];
                strncpy(tmp, val, sizeof(tmp) - 1);
                tmp[sizeof(tmp) - 1] = '\0';
                char *tok = strtok(tmp, " ");
                while (tok && rebuild_i < FLUX_MAX_REBUILD_ON) {
                    strncpy(recipe->rebuild_on[rebuild_i++], tok, FLUX_MAX_NAME_LEN - 1);
                    tok = strtok(NULL, " ");
                }
                if (tok)
                    flux_warn("'%s' has more than %d rebuild_on packages, '%s' and later were dropped", recipe->name, FLUX_MAX_REBUILD_ON, tok);
            }
            if (strcmp(key, "build") == 0) {
                char tmp[2048];
                strncpy(tmp, val, sizeof(tmp) - 1);
                tmp[sizeof(tmp) - 1] = '\0';
                char *tok = strtok(tmp, " ");
                while (tok && bdep_i < FLUX_MAX_DEPS) {
                    strncpy(recipe->deps[bdep_i++], tok, FLUX_MAX_NAME_LEN - 1);
                    tok = strtok(NULL, " ");
                }
                if (tok)
                    flux_warn("'%s' has more than %d build deps, '%s' and later were dropped - raise FLUX_MAX_DEPS", recipe->name, FLUX_MAX_DEPS, tok);
            }
            if (strcmp(key, "runtime") == 0) {
                char tmp[2048];
                strncpy(tmp, val, sizeof(tmp) - 1);
                tmp[sizeof(tmp) - 1] = '\0';
                char *tok = strtok(tmp, " ");
                while (tok && rdep_i < FLUX_MAX_RDEPS) {
                    strncpy(recipe->rdeps[rdep_i++], tok, FLUX_MAX_NAME_LEN - 1);
                    tok = strtok(NULL, " ");
                }
                if (tok)
                    flux_warn("'%s' has more than %d runtime deps, '%s' and later were dropped - raise FLUX_MAX_RDEPS", recipe->name, FLUX_MAX_RDEPS, tok);
            }
        }
    }

    fclose(f);
    return FLUX_ERR_NONE;
}