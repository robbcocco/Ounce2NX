#include "o2n/dump.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "o2n/romfs.h"
#include "o2n/util.h"

static bool is_dir(const char *p)
{
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

/* A romfs folder, or the packed RomFS beside its name (o2n/romfs.h). */
static bool has_sub(const char *cand, const char *sub)
{
    if (is_dir(cand)) {
        return true;
    }
    char pack[O2N_PATH_MAX];
    return strcmp(sub, "romfs") == 0 &&
           snprintf(pack, sizeof(pack), "%s%s", cand, O2N_ROMFS_PACK_SUFFIX) < (int)sizeof(pack) &&
           is_dir(pack);
}

static bool is_file(const char *p)
{
    struct stat st;
    return stat(p, &st) == 0 && S_ISREG(st.st_mode);
}

static bool child_file(const char *dir, const char *name)
{
    char p[O2N_PATH_MAX];
    return o2n_path_join(p, sizeof(p), dir, name) && is_file(p);
}

static bool parse_version(const char *s, uint32_t *out)
{
    if (!*s) {
        return false;
    }
    uint64_t v = 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9') {
            return false;
        }
        v = v * 10 + (uint64_t)(*s - '0');
        if (v > 0xFFFFFFFFu) {
            return false;
        }
    }
    *out = (uint32_t)v;
    return true;
}

/* Finds the highest numeric update that has `sub` (and, for exefs, a main). */
static bool best_update(const char *updates, const char *sub, char *out, size_t outsz,
                        uint32_t *version)
{
    DIR *d = opendir(updates);
    if (!d) {
        return false;
    }
    bool found = false;
    uint32_t best = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        uint32_t v;
        if (!parse_version(e->d_name, &v)) {
            continue;
        }
        char base[O2N_PATH_MAX], cand[O2N_PATH_MAX];
        if (!o2n_path_join(base, sizeof(base), updates, e->d_name) ||
            !o2n_path_join(cand, sizeof(cand), base, sub) || !has_sub(cand, sub)) {
            continue;
        }
        if (strcmp(sub, "exefs") == 0 && !child_file(cand, "main")) {
            continue;
        }
        if (!found || v > best) {
            best = v;
            found = true;
            o2n_strlcpy(out, cand, outsz);
        }
    }
    closedir(d);
    if (found) {
        *version = best;
    }
    return found;
}

static bool pick(const char *game, const char *sub, char *out, size_t outsz, uint32_t *version)
{
    char updates[O2N_PATH_MAX], cand[O2N_PATH_MAX], base[O2N_PATH_MAX];
    *version = 0;
    out[0] = 0;
    if (o2n_path_join(updates, sizeof(updates), game, "updates") &&
        best_update(updates, sub, out, outsz, version)) {
        return true;
    }
    if (o2n_path_join(base, sizeof(base), game, "base") &&
        o2n_path_join(cand, sizeof(cand), base, sub) && has_sub(cand, sub)) {
        o2n_strlcpy(out, cand, outsz);
        return true;
    }
    if (o2n_path_join(cand, sizeof(cand), game, sub) && has_sub(cand, sub)) {
        o2n_strlcpy(out, cand, outsz);
        return true;
    }
    return false;
}

int o2n_dump_discover(const char *game_dir, O2nDump *dump, char *err, size_t errsz)
{
    memset(dump, 0, sizeof(*dump));
    const char *slash = strrchr(game_dir, '/');
    o2n_strlcpy(dump->name, slash ? slash + 1 : game_dir, sizeof(dump->name));
    o2n_strlcpy(dump->dir, game_dir, sizeof(dump->dir));

    if (!pick(game_dir, "exefs", dump->exefs, sizeof(dump->exefs), &dump->exefs_version) ||
        !child_file(dump->exefs, "main")) {
        snprintf(err, errsz, "no exefs with a main module under %s", game_dir);
        return -1;
    }
    pick(game_dir, "romfs", dump->romfs, sizeof(dump->romfs), &dump->romfs_version);
    dump->has_npdm = child_file(dump->exefs, "main.npdm");

    static const char *const order[] = {"rtld",    "main",    "subsdk0", "subsdk1", "subsdk2",
                                        "subsdk3", "subsdk4", "subsdk5", "subsdk6", "subsdk7",
                                        "subsdk8", "subsdk9", "sdk"};
    for (size_t i = 0; i < O2N_ARRAY_SIZE(order); i++) {
        if (child_file(dump->exefs, order[i])) {
            o2n_strlcpy(dump->modules[dump->module_count++], order[i], sizeof(dump->modules[0]));
        }
    }
    if (!dump->has_npdm) {
        snprintf(err, errsz, "%s has no main.npdm", dump->exefs);
        return -1;
    }
    if (strcmp(dump->modules[0], "rtld") != 0) {
        snprintf(err, errsz, "%s has no rtld; only rtld-started titles are supported",
                 dump->exefs);
        return -1;
    }
    return 0;
}

static int cmp_names(const void *a, const void *b)
{
    return strcmp((const char *)a, (const char *)b);
}

int o2n_dump_list(const char *games_dir, char names[][O2N_NAME_MAX], int cap)
{
    DIR *d = opendir(games_dir);
    if (!d) {
        return 0;
    }
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL && n < cap) {
        if (e->d_name[0] == '.') {
            continue;
        }
        char p[O2N_PATH_MAX];
        if (!o2n_path_join(p, sizeof(p), games_dir, e->d_name) || !is_dir(p)) {
            continue;
        }
        o2n_strlcpy(names[n++], e->d_name, O2N_NAME_MAX);
    }
    closedir(d);
    qsort(names, (size_t)n, O2N_NAME_MAX, cmp_names);
    return n;
}
