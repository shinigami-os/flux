#define _XOPEN_SOURCE 700

#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../include/flux.h"
#include "../include/util.h"
#include "../include/ui.h"

#define AT_ONCE 6
#define TRIES 3

enum { WAITING = -1, FETCHED = 0 }; // else curl's exit code for that file

// curl's exit codes for a connection cut in the middle (short file, TLS, empty answer, send, receive, HTTP/2 stream):
// the usual failure on a poor link, and the one its own --retry leaves out
static int was_cut(int code) {
    return code == 18 || code == 35 || code == 52 || code == 55 || code == 56 || code == 92;
}

static const char *file_name(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

// a file gets its real name only once it is whole: half of one must never pass for it
static void part_path(const flux_download_item_t *item, char *out, size_t outlen) {
    snprintf(out, outlen, "%s.part", item->dest);
}

// best-effort HEAD request; 0 if the server doesn't report a size
static long fetch_content_length(const char *url) {
    char cmd[FLUX_MAX_URL_LEN + FLUX_MAX_PATH_LEN + 160], buf[32];
    snprintf(cmd, sizeof(cmd),
        "curl -sIL --connect-timeout 5 --max-time 15 \"%s\" 2>/dev/null | tr -d '\\r'"
        " | awk -F': ' 'tolower($1)==\"content-length\"{v=$2} END{print v}'", url);
    if (flux_read_command(cmd, buf, sizeof(buf)) != FLUX_ERR_NONE) return 0;
    long size = strtol(buf, NULL, 10);
    return size > 0 ? size : 0;
}

static void put_quoted(FILE *f, const char *key, const char *value) {
    fprintf(f, "%s = \"", key);
    for (; *value; value++) {
        if (*value == '"' || *value == '\\') fputc('\\', f);
        fputc(*value, f);
    }
    fputs("\"\n", f);
}

// what curl is to do, on its stdin. A stalled connection counts as a timeout, which curl retries. It reports each file on
// stderr, at once: what it writes to a pipe on stdout waits until it has a lot to say
static FILE *curl_config(const flux_download_item_t *items, int count, const int *state, int *order) {
    FILE *f = tmpfile();
    if (!f) return NULL;
    fprintf(f, "silent\nshow-error\nlocation\nfail\ngloboff\nparallel\nparallel-max = %d\nretry = 3\n"
               "connect-timeout = 15\nspeed-limit = 100\nspeed-time = 60\nmax-time = 3600\n"
               "write-out = \"%%{stderr}@ %%{urlnum} %%{exitcode}\\n\"\n", AT_ONCE);
    int n = 0;
    for (int i = 0; i < count; i++) {
        if (state[i] == FETCHED) continue;
        char part[FLUX_MAX_PATH_LEN + 8];
        part_path(&items[i], part, sizeof(part));
        remove(part);
        put_quoted(f, "url", items[i].url);
        put_quoted(f, "output", part);
        order[n++] = i;
    }
    fflush(f);
    lseek(fileno(f), 0, SEEK_SET);
    return f;
}

static void show(const flux_download_item_t *items, int count, const int *state, double *sizes) {
    flux_ui_row_t rows[FLUX_UI_ROWS];
    int row_count = 0, done = 0, all_known = 1;
    double got = 0, total = 0;
    for (int i = 0; i < count; i++) {
        double part_size = 0;
        if (state[i] == FETCHED) {
            done++;
            part_size = sizes[i];
        } else {
            char part[FLUX_MAX_PATH_LEN + 8];
            struct stat st;
            part_path(&items[i], part, sizeof(part));
            if (stat(part, &st) == 0) {
                part_size = (double)st.st_size;
                if (row_count < FLUX_UI_ROWS) {
                    flux_ui_row_t *row = &rows[row_count++];
                    snprintf(row->name, sizeof(row->name), "%.63s", file_name(items[i].dest));
                    size_t n = strlen(row->name);
                    if (n > 4 && strcmp(row->name + n - 4, ".apk") == 0) row->name[n - 4] = '\0';
                    row->got = part_size;
                    row->size = sizes[i];
                }
            }
        }
        got += part_size;
        if (sizes[i] > 0) total += sizes[i];
        else all_known = 0;
    }
    if (count == 1 && row_count == 0) {
        snprintf(rows[0].name, sizeof(rows[0].name), "%.63s", file_name(items[0].dest));
        rows[0].got = rows[0].size = 0;
        row_count = 1;
    }
    flux_ui_transfer(done, count, got, all_known ? total : 0, rows, row_count);
}

// curl is done with this file: whole, it takes its real name
static int settle(const flux_download_item_t *item, int code, double *size) {
    char part[FLUX_MAX_PATH_LEN + 8];
    struct stat st;
    part_path(item, part, sizeof(part));
    if (code == 0 && stat(part, &st) == 0 && rename(part, item->dest) == 0) {
        *size = (double)st.st_size;
        return FETCHED;
    }
    remove(part);
    return code ? code : 1;
}

// one curl for all the files still missing; `state` gets each one's outcome. -1 when curl could not be started
static int run_curl(const flux_download_item_t *items, int count, int *state, double *sizes, int *finished, int *order) {
    FILE *config = curl_config(items, count, state, order);
    int out[2];
    if (!config) return -1;
    if (pipe(out) != 0) { fclose(config); return -1; }
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        dup2(fileno(config), STDIN_FILENO);
        dup2(out[1], STDERR_FILENO);
        close(out[0]);
        close(out[1]);
        execlp("curl", "curl", "-K", "-", (char *)NULL);
        _exit(127);
    }
    close(out[1]);
    fclose(config);
    if (pid < 0) { close(out[0]); return -1; }

    char line[256];
    size_t used = 0;
    struct pollfd p = {.fd = out[0], .events = POLLIN};
    for (;;) {
        if (flux_ui_on()) show(items, count, state, sizes);
        if (poll(&p, 1, 100) <= 0) continue;
        char said[512];
        ssize_t n = read(out[0], said, sizeof(said));
        if (n <= 0) break;
        for (ssize_t k = 0; k < n; k++) {
            if (said[k] != '\n') {
                if (used + 1 < sizeof(line)) line[used++] = said[k];
                continue;
            }
            line[used] = '\0';
            used = 0;
            int number, code;
            if (sscanf(line, "@ %d %d", &number, &code) != 2 || number < 0 || number >= count) {
                // its complaints; without a log, flux says itself what failed
                if (flux_ui_log_path()[0]) printf("%s\n", line);
                continue;
            }
            int i = order[number];
            state[i] = settle(&items[i], code, &sizes[i]);
            if (state[i] != FETCHED) continue;
            (*finished)++;
            if (flux_ui_on() || count == 1) continue;
            printf("  \xe2\x86\x93 %s (%d/%d)\n", file_name(items[i].dest), *finished, count); // ↓
            fflush(stdout);
        }
    }
    close(out[0]);
    waitpid(pid, NULL, 0);
    return 0;
}

// Downloads several files at once. Without a terminal, one line per file as it arrives. A file that can't be had is left
// to its package's own install step, which tries again: never the last chance to get it
int flux_download_batch(const flux_download_item_t *items, int count) {
    if (count <= 0) return FLUX_ERR_NONE;
    int *state = malloc((size_t)count * sizeof(int)), *order = malloc((size_t)count * sizeof(int));
    double *sizes = malloc((size_t)count * sizeof(double));
    if (!state || !order || !sizes) {
        free(state);
        free(order);
        free(sizes);
        return FLUX_ERR_GENERAL;
    }
    int own_ui = flux_ui_begin(NULL);
    for (int i = 0; i < count; i++) {
        state[i] = WAITING;
        sizes[i] = (double)items[i].known_size;
        remove(items[i].dest);
    }
    if (flux_ui_on()) {
        show(items, count, state, sizes);
        if (count == 1 && sizes[0] <= 0) sizes[0] = (double)fetch_content_length(items[0].url);
    } else {
        if (count == 1) printf("  \xe2\x86\x93 %s\n", file_name(items[0].dest)); // ↓
        else printf("Downloading %d files...\n", count);
        fflush(stdout);
    }

    int finished = 0, failed = 0;
    for (int attempt = 1; attempt <= TRIES; attempt++) {
        if (run_curl(items, count, state, sizes, &finished, order) != 0) break;
        int again = 0;
        for (int i = 0; i < count; i++) again |= was_cut(state[i]);
        if (!again || attempt == TRIES || flux_stopped()) break;
        sleep((unsigned)attempt * 2);
    }
    for (int i = 0; i < count; i++) failed += state[i] != FETCHED;

    if (flux_ui_on()) flux_ui_transfer_end();
    if (own_ui) flux_ui_end();
    for (int i = 0; i < count && count > 1 && !flux_stopped(); i++)
        if (state[i] != FETCHED) flux_note("failed to download %s, will retry during install", file_name(items[i].dest));
    free(state);
    free(order);
    free(sizes);
    return failed ? FLUX_ERR_NETWORK : FLUX_ERR_NONE;
}

int flux_download(const char *url, const char *dest) {
    flux_download_item_t item;
    memset(&item, 0, sizeof(item));
    snprintf(item.url, sizeof(item.url), "%s", url);
    snprintf(item.dest, sizeof(item.dest), "%s", dest);
    return flux_download_batch(&item, 1);
}
