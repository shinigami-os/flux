#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <dirent.h>
#include "../include/alpine.h"
#include "../include/util.h"
#include "../include/sha256.h"

int alpine_verify_signature(const char *data_tar_gz_path, const char *sig_tar_gz_path, const char *keys_dir) {
    char sig_extract_dir[] = "/tmp/flux-sig-XXXXXX";
    if (!mkdtemp(sig_extract_dir)) return FLUX_ERR_CACHE;
    char rmcmd[300];
    snprintf(rmcmd, sizeof(rmcmd), "rm -rf \"%s\"", sig_extract_dir);
    char cmd[700];
    snprintf(cmd, sizeof(cmd), "tar -xzf \"%s\" -C \"%s\" 2>/dev/null", sig_tar_gz_path, sig_extract_dir);
    if (flux_system(cmd) != 0) {
        flux_system(rmcmd);
        return FLUX_ERR_CACHE;
    }

    DIR *d = opendir(sig_extract_dir);
    if (!d) {
        flux_system(rmcmd);
        return FLUX_ERR_CACHE;
    }

    char sig_filename[256] = {0};
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strncmp(e->d_name, ".SIGN.RSA.", 10) == 0) {
            strncpy(sig_filename, e->d_name, sizeof(sig_filename) - 1);
            break;
        }
    }
    closedir(d);

    if (sig_filename[0] == '\0') {
        flux_err("signature member has no .SIGN.RSA.* entry");
        flux_system(rmcmd);
        return FLUX_ERR_CACHE;
    }
    // untrusted (an attacker-controlled archive entry name) until this check passes - never build a shell command from it before validating
    if (!alpine_name_is_safe(sig_filename)) {
        flux_err("signature filename has unsafe characters, refusing");
        flux_system(rmcmd);
        return FLUX_ERR_CACHE;
    }

    char sig_path[512];
    snprintf(sig_path, sizeof(sig_path), "%s/%s", sig_extract_dir, sig_filename);

    char key_path[512];
    snprintf(key_path, sizeof(key_path), "%s/%s", keys_dir, sig_filename + 10); // skip ".SIGN.RSA."

    struct stat st;
    if (stat(key_path, &st) != 0) {
        flux_err("unknown Alpine signing key: %s", sig_filename + 10);
        flux_system(rmcmd);
        return FLUX_ERR_CACHE;
    }

    char verify_cmd[2048];
    snprintf(verify_cmd, sizeof(verify_cmd), "openssl dgst -sha1 -verify \"%s\" -signature \"%s\" \"%s\" >/dev/null 2>&1",
             key_path, sig_path, data_tar_gz_path);
    int ok = (flux_system(verify_cmd) == 0);

    flux_system(rmcmd);

    if (!ok) flux_err("signature verification failed");
    return ok ? FLUX_ERR_NONE : FLUX_ERR_CACHE;
}

int alpine_verify_control(const char *control_tar_gz_path, const char *index_checksum) {
    char cmd[512], digest[64], actual[72];
    snprintf(cmd, sizeof(cmd), "openssl dgst -sha1 -binary \"%s\" | openssl base64", control_tar_gz_path);
    if (flux_read_command(cmd, digest, sizeof(digest)) != FLUX_ERR_NONE) return FLUX_ERR_CACHE;
    snprintf(actual, sizeof(actual), "Q1%s", digest);
    if (digest[0] == '\0' || strcmp(actual, index_checksum) != 0) {
        flux_err("not the package the Alpine index lists (expected %s, got %s)", index_checksum, actual);
        return FLUX_ERR_CACHE;
    }
    return FLUX_ERR_NONE;
}

int alpine_verify_data(const char *data_tar_gz_path, const char *control_extract_dir) {
    char path[512], line[1024], expected[65] = {0}, actual[65];
    snprintf(path, sizeof(path), "%s/.PKGINFO", control_extract_dir);
    FILE *f = fopen(path, "r");
    if (!f) return FLUX_ERR_CACHE;
    while (fgets(line, sizeof(line), f))
        if (sscanf(line, "datahash = %64s", expected) == 1) break;
    fclose(f);

    flux_sha256_file(data_tar_gz_path, actual, sizeof(actual));
    if (expected[0] == '\0' || strcmp(actual, expected) != 0) {
        flux_err("the package's files are not the ones its signature covers");
        return FLUX_ERR_CACHE;
    }
    return FLUX_ERR_NONE;
}
