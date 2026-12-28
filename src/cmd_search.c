#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <string.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/wait.h>
#include "../include/flux.h"
#include "../include/util.h"
#include "../include/parser.h"
#include "../include/alpine.h"

static void print_header(int *header_printed) {
    if (*header_printed) return;
    if (flux_colors_enabled()) printf(FLUX_BRIGHT "%-24s %-9s  DESCRIPTION" FLUX_RESET "\n", "PACKAGE", "SOURCE");
    else printf("%-24s %-9s  DESCRIPTION\n", "PACKAGE", "SOURCE");
    *header_printed = 1;
}

static void print_result(const char *name, const char *source, const char *description, int *header_printed) {
    print_header(header_printed);
    if (flux_colors_enabled()) printf("%s%-24s" FLUX_RESET " %-9s  %s\n", FLUX_ACCENT, name, source, description);
    else printf("%-24s %-9s  %s\n", name, source, description);
}

// apps that only Flathub has (VS Code): flatpak's own appstream data, no network, no shell. Returns how many it listed
static int search_flathub(const char *query, int *header_printed) {
    int listed = 0;
    int fds[2];
    if (pipe(fds) != 0) return 0;
    pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        return 0;
    }
    if (pid == 0) {
        int null = open("/dev/null", O_WRONLY);
        dup2(fds[1], 1);
        if (null >= 0) dup2(null, 2);
        close(fds[0]);
        close(fds[1]);
        execlp("flatpak", "flatpak", "search", "--columns=application,description", query, (char *)NULL);
        _exit(127);
    }
    close(fds[1]);
    FILE *f = fdopen(fds[0], "r");
    if (f) {
        char line[1024], last[1024] = "";
        while (fgets(line, sizeof(line), f)) {
            line[strcspn(line, "\n")] = '\0';
            char *tab = strchr(line, '\t');
            if (!tab) continue;
            *tab = '\0';
            // a remote added both system-wide and per user lists each app twice, one after the other
            if (strcmp(line, last) == 0) continue;
            snprintf(last, sizeof(last), "%s", line);
            print_result(line, "flathub", tab + 1, header_printed);
            listed++;
        }
        fclose(f);
    } else {
        close(fds[0]);
    }
    waitpid(pid, NULL, 0);
    return listed;
}

int flux_search(int argc, char **argv, const char *usage) {
    if (argc < 1) {
        flux_usage_error(usage);
        return FLUX_ERR_USAGE;
    }

    const char *query = argv[0];

    flux_config_t config;
    memset(&config, 0, sizeof(config));
    if (flux_load_config(&config) != FLUX_ERR_NONE) return FLUX_ERR_GENERAL;

    int found = 0;

    // kira-* recipes first - always available, no network/index needed
    DIR *dir = opendir(config.local_repo_path);
    if (!dir) {
        flux_err("cannot open recipe repo at %s", config.local_repo_path);
        return FLUX_ERR_SOURCE;
    }

    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.') continue;

        char koto_path[FLUX_MAX_PATH_LEN * 2 + 16];
        snprintf(koto_path, sizeof(koto_path), "%s/%s/kotodama", config.local_repo_path, entry->d_name);

        flux_recipe_t recipe;
        memset(&recipe, 0, sizeof(recipe));
        if (parse_kotodama(&recipe, koto_path) != FLUX_ERR_NONE) continue;

        if (strstr(recipe.name, query) || strstr(recipe.description, query)) {
            print_result(recipe.name, "kotodama", recipe.description, &found);
        }
    }
    closedir(dir);

    // then the Alpine index, if one has been synced - best effort, missing it
    // shouldn't fail a search that already found kira-* recipes just fine
    char arch[ALPINE_MAX_ARCH_LEN];
    alpine_repos_t repos;
    if (alpine_arch_from_target(config.package_target, arch, sizeof(arch)) == FLUX_ERR_NONE &&
        alpine_repos_load(&config, arch, &repos) == FLUX_ERR_NONE) {
        alpine_index_t *indexes[2] = { &repos.main, &repos.community };
        for (int i = 0; i < 2; i++) {
            alpine_index_t *idx = indexes[i];
            for (int j = 0; j < idx->count; j++) {
                alpine_pkg_t *pkg = &idx->pkgs[j];
                if (strstr(pkg->name, query) || strstr(pkg->description, query)) {
                    print_result(pkg->name, "alpine", pkg->description, &found);
                }
            }
        }
        alpine_repos_free(&repos);
    } else {
        flux_warn("the Alpine package index could not be read: run 'sudo flux check'");
    }

    if (search_flathub(query, &found) > 0)
        printf("\nFlathub apps install with: sudo flux install --flatpak <app id>\n");

    if (!found) {
        flux_warn("no results for '%s'", query);
        return FLUX_ERR_NOT_FOUND;
    }

    return FLUX_ERR_NONE;
}
