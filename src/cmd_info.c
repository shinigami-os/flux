#include <stdio.h>
#include <string.h>
#include "../include/flux.h"
#include "../include/util.h"
#include "../include/parser.h"

int flux_info(int argc, char **argv, const char *usage) {
    if (argc < 1) {
        flux_usage_error(usage);
        return FLUX_ERR_USAGE;
    }

    const char *pkg = argv[0];

    flux_config_t config;
    memset(&config, 0, sizeof(config));
    if (flux_load_config(&config) != FLUX_ERR_NONE) return FLUX_ERR_GENERAL;

    char koto_path[FLUX_MAX_PATH_LEN * 2 + 16];
    snprintf(koto_path, sizeof(koto_path), "%s/%s/kotodama", config.local_repo_path, pkg);

    flux_recipe_t recipe;
    memset(&recipe, 0, sizeof(recipe));
    int has_recipe = (parse_kotodama(&recipe, koto_path) == FLUX_ERR_NONE);

    if (!has_recipe && !flux_db_is_installed(pkg)) {
        flux_err("no package '%s' found", pkg);
        return FLUX_ERR_NOT_FOUND;
    }

    int installed = flux_db_is_installed(pkg);
    int c = flux_colors_enabled();

    flux_pkg_info_t db_info;
    int have_db_info = installed && flux_db_read_info(pkg, &db_info) == FLUX_ERR_NONE;

    printf("\n");
    if (c) printf(FLUX_BRIGHT "%s" FLUX_RESET "\n", has_recipe ? recipe.name : pkg);
    else printf("%s\n", has_recipe ? recipe.name : pkg);
    flux_rule();
    printf("  %-16s %s\n",   "version:",     has_recipe && recipe.version[0] != '\0' ? recipe.version : (have_db_info ? db_info.version : (has_recipe ? "latest commit" : "unknown")));
    printf("  %-16s %s\n",   "description:", has_recipe ? recipe.description : "unknown");
    printf("  %-16s %s\n",   "license:",     has_recipe ? recipe.license     : "unknown");
    if (has_recipe && recipe.category[0] != '\0')
        printf("  %-16s %s\n", "category:", recipe.category);
    printf("  %-16s %dMB\n", "size:",        has_recipe ? recipe.size        : 0);
    if (c) printf("  %-16s %s%s" FLUX_RESET "\n", "status:", installed ? FLUX_GREEN : FLUX_AMBER, installed ? "installed" : "not installed");
    else printf("  %-16s %s\n", "status:", installed ? "installed" : "not installed");

    if (have_db_info) {
        printf("  %-16s %s\n", "source:", db_info.source);
        printf("  %-16s %s\n", "installed on:", db_info.install_date);
        printf("  %-16s %s\n", "auto-installed:", db_info.auto_installed ? "yes" : "no");
    }

    if (has_recipe && strlen(recipe.deps[0]) > 0) {
        printf("  %-16s", "build deps:");
        for (int i = 0; i < FLUX_MAX_DEPS && strlen(recipe.deps[i]) > 0; i++)
            printf(" %s", recipe.deps[i]);
        printf("\n");
    }

    if (has_recipe && strlen(recipe.rdeps[0]) > 0) {
        printf("  %-16s", "runtime deps:");
        for (int i = 0; i < FLUX_MAX_RDEPS && strlen(recipe.rdeps[i]) > 0; i++)
            printf(" %s", recipe.rdeps[i]);
        printf("\n");
    }

    printf("\n");
    return FLUX_ERR_NONE;
}