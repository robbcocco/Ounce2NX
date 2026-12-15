/* Remove: a game's parts on the SD card (include/o2n/remove.h). */
#include "o2n/remove.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "o2n/gsfold.h"
#include "o2n/nvn_pack.h"
#include "o2n/romfs.h"

static const char *const TITLES[O2N_RM_PARTS + 1] = {
    "Game data", "Game code", "Shader pack", "Shader fix pack", "Movie pack",
    "Logs",      "Settings",  "Title (NSP)", "Uninstall game",
};

const char *o2n_remove_title(unsigned part)
{
    return part <= O2N_RM_PARTS ? TITLES[part] : "";
}

static bool title_char(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
           c == ' ' || c == '.' || c == '_' || c == '(' || c == ')' || c == '-';
}

void o2n_title_file_name(const char *name, const char *folder, char *out, size_t size)
{
    size_t n = 0;
    if (!size) {
        return;
    }
    for (const char *p = name ? name : ""; *p && n + 1 < size; p++) {
        if (title_char(*p) && !(*p == ' ' && n == 0)) {
            out[n++] = *p;
        }
    }
    while (n && out[n - 1] == ' ') {
        n--;
    }
    out[n] = 0;
    if (!n) {
        snprintf(out, size, "%s", folder ? folder : "");
    }
}

bool o2n_remove_folder_ok(const char *folder)
{
    size_t n = folder ? strlen(folder) : 0;
    if (n == 0 || n > 64 || strcmp(folder, ".") == 0 || strcmp(folder, "..") == 0) {
        return false;
    }
    for (size_t k = 0; k < n; k++) {
        char c = folder[k];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '.' || c == '_' || c == '-')) {
            return false;
        }
    }
    return true;
}

static bool title_ok(const char *title)
{
    if (!title || !title[0] || strcmp(title, ".") == 0 || strcmp(title, "..") == 0) {
        return false;
    }
    for (const char *p = title; *p; p++) {
        if (!title_char(*p)) {
            return false;
        }
    }
    return true;
}

/* No empty, "." or ".." part in a relative path. */
static bool clean_rel(const char *rel)
{
    if (!*rel) {
        return false;
    }
    while (*rel) {
        const char *end = strchr(rel, '/');
        size_t n = end ? (size_t)(end - rel) : strlen(rel);
        if (n == 0 || (n == 1 && rel[0] == '.') || (n == 2 && rel[0] == '.' && rel[1] == '.')) {
            return false;
        }
        if (!end) {
            return true;
        }
        rel = end + 1;
        if (!*rel) {
            return false; /* a trailing slash */
        }
    }
    return true;
}

bool o2n_remove_allowed(const char *root, const char *folder, const char *title,
                        const char *path)
{
    char base[O2N_PATH_MAX];
    if (!root || !root[0] || !path || !o2n_remove_folder_ok(folder)) {
        return false;
    }
    int n = snprintf(base, sizeof(base), "%s/games/%s", root, folder);
    if (n <= 0 || (size_t)n >= sizeof(base)) {
        return false;
    }
    if (strcmp(path, base) == 0) {
        return true;
    }
    if (strncmp(path, base, (size_t)n) == 0 && path[n] == '/') {
        return clean_rel(path + n + 1);
    }
    if (!title_ok(title)) {
        return false;
    }
    char nsp[O2N_PATH_MAX];
    n = snprintf(nsp, sizeof(nsp), "%s/install/%s.nsp", root, title);
    if (n <= 0 || (size_t)n >= sizeof(nsp)) {
        return false;
    }
    return strcmp(path, nsp) == 0 || (strncmp(path, nsp, (size_t)n) == 0 &&
                                      strcmp(path + n, ".part") == 0);
}

typedef struct {
    O2nRemovePlan *plan;
    char *err;
    size_t errsz;
    int failed;
} Builder;

/* Adds path when it exists and is not in the plan yet. */
static void add(Builder *b, uint8_t part, const char *fmt, const char *a, const char *c)
{
    char path[O2N_PATH_MAX];
    struct stat st;
    if (b->failed) {
        return;
    }
    int n = snprintf(path, sizeof(path), fmt, a, c);
    if (n <= 0 || (size_t)n >= sizeof(path) || lstat(path, &st) != 0) {
        return;
    }
    for (uint32_t k = 0; k < b->plan->count; k++) {
        if (strcmp(b->plan->t[k].path, path) == 0) {
            return;
        }
    }
    if (b->plan->count >= O2N_RM_TARGET_MAX) {
        snprintf(b->err, b->errsz, "more than %u things to remove", O2N_RM_TARGET_MAX);
        b->failed = 1;
        return;
    }
    O2nRemoveTarget *t = &b->plan->t[b->plan->count++];
    memcpy(t->path, path, (size_t)n + 1);
    t->part = part;
    t->dir = S_ISDIR(st.st_mode);
}

/* A file and the .part a stopped copy left of it. */
static void add_file(Builder *b, uint8_t part, const char *dir, const char *name)
{
    add(b, part, "%s/%s", dir, name);
    char part_name[64];
    snprintf(part_name, sizeof(part_name), "%s.part", name);
    add(b, part, "%s/%s", dir, part_name);
}

static bool is_dir(const char *path)
{
    struct stat st;
    return lstat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

/* The version folders: base, base.off*, and each folder in updates/. */
static int version_dirs(const char *game, char (*out)[O2N_PATH_MAX], int max)
{
    int n = 0;
    char path[O2N_PATH_MAX];
    DIR *d = opendir(game);
    struct dirent *e;
    while (d && (e = readdir(d)) != NULL && n < max) {
        if (strcmp(e->d_name, "base") == 0 || strncmp(e->d_name, "base.off", 8) == 0) {
            int k = snprintf(path, sizeof(path), "%s/%s", game, e->d_name);
            if (k > 0 && (size_t)k < sizeof(path) && is_dir(path)) {
                memcpy(out[n++], path, (size_t)k + 1);
            }
        }
    }
    if (d) {
        closedir(d);
    }
    char updates[O2N_PATH_MAX + 16];
    snprintf(updates, sizeof(updates), "%s/updates", game);
    d = opendir(updates);
    while (d && (e = readdir(d)) != NULL && n < max) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) {
            continue;
        }
        int k = snprintf(path, sizeof(path), "%s/%s", updates, e->d_name);
        if (k > 0 && (size_t)k < sizeof(path) && is_dir(path)) {
            memcpy(out[n++], path, (size_t)k + 1);
        }
    }
    if (d) {
        closedir(d);
    }
    return n;
}

#define VERSIONS_MAX 64

int o2n_remove_plan(const char *root, const char *folder, const char *title, uint32_t parts,
                    O2nRemovePlan *plan, char *err, size_t errsz)
{
    Builder b = {plan, err, errsz, 0};
    char game[O2N_PATH_MAX];
    plan->count = 0;
    err[0] = 0;
    if (!o2n_remove_folder_ok(folder)) {
        snprintf(err, errsz, "\"%s\" is not a game folder name", folder ? folder : "");
        return -1;
    }
    snprintf(game, sizeof(game), "%s/games/%s", root, folder);
    char install[O2N_PATH_MAX], nsp[O2N_NAME_MAX + 8] = "";
    snprintf(install, sizeof(install), "%s/install", root);
    if (title_ok(title)) {
        snprintf(nsp, sizeof(nsp), "%s.nsp", title);
    }
    if (parts & O2N_RM_BIT(O2N_RM_GAME)) {
        if (nsp[0]) {
            add_file(&b, O2N_RM_GAME, install, nsp);
        }
        add(&b, O2N_RM_GAME, "%s%s", game, "");
        return b.failed ? -1 : 0;
    }
    static char versions[VERSIONS_MAX][O2N_PATH_MAX];
    int nv = (parts & (O2N_RM_BIT(O2N_RM_ROMFS) | O2N_RM_BIT(O2N_RM_CODE)))
                 ? version_dirs(game, versions, VERSIONS_MAX)
                 : 0;
    if (parts & O2N_RM_BIT(O2N_RM_ROMFS)) {
        for (int v = 0; v < nv; v++) {
            add(&b, O2N_RM_ROMFS, "%s/%s", versions[v], "romfs");
            add(&b, O2N_RM_ROMFS, "%s/%s", versions[v], "romfs" O2N_ROMFS_PACK_SUFFIX);
        }
    }
    if (parts & O2N_RM_BIT(O2N_RM_CODE)) {
        for (int v = 0; v < nv; v++) {
            add(&b, O2N_RM_CODE, "%s/%s", versions[v], "exefs");
        }
        add(&b, O2N_RM_CODE, "%s/%s", game, O2N_MODULE_DIR);
    }
    if (parts & O2N_RM_BIT(O2N_RM_PACK)) {
        add_file(&b, O2N_RM_PACK, game, O2N_PACK_NAME);
        for (unsigned k = 1; k < O2N_PACK_PARTS; k++) {
            char name[32];
            snprintf(name, sizeof(name), O2N_PACK_PART_FMT, k);
            add_file(&b, O2N_RM_PACK, game, name);
        }
        add_file(&b, O2N_RM_PACK, game, O2N_PACK_FIX_NAME);
        add_file(&b, O2N_RM_PACK, game, O2N_SBUF_NAME);
        add_file(&b, O2N_RM_PACK, game, O2N_GSFOLD_NAME);
        add_file(&b, O2N_RM_PACK, game, O2N_WARM_NAME);
    }
    if (parts & O2N_RM_BIT(O2N_RM_FIX)) {
        add_file(&b, O2N_RM_FIX, game, O2N_PACK_FIX_NAME);
    }
    if (parts & O2N_RM_BIT(O2N_RM_MOVIES)) {
        add_file(&b, O2N_RM_MOVIES, game, O2N_ROVL_NAME);
    }
    if (parts & O2N_RM_BIT(O2N_RM_LOGS)) {
        add(&b, O2N_RM_LOGS, "%s/%s", game, O2N_GAME_LOG_DIR);
        add(&b, O2N_RM_LOGS, "%s/%s", game, O2N_DRAWDUMP_NAME);
    }
    if (parts & O2N_RM_BIT(O2N_RM_SETTINGS)) {
        add_file(&b, O2N_RM_SETTINGS, game, O2N_SETTINGS_NAME);
    }
    if ((parts & O2N_RM_BIT(O2N_RM_TITLE)) && nsp[0]) {
        add_file(&b, O2N_RM_TITLE, install, nsp);
    }
    return b.failed ? -1 : 0;
}

typedef struct {
    O2nRemoveProgress progress;
    void *ctx;
    uint32_t removed;
    char *err;
    size_t errsz;
} Runner;

static int fail(Runner *r, const char *path)
{
    snprintf(r->err, r->errsz, "%s: %s", path, strerror(errno));
    return -1;
}

static void done(Runner *r)
{
    r->removed++;
    if (r->progress) {
        r->progress(r->ctx, r->removed);
    }
}

/* Deletes path and, for a folder, everything in it first. A link is
   deleted itself. Gone already: done. */
static int remove_tree(Runner *r, const char *path)
{
    struct stat st;
    if (lstat(path, &st) != 0) {
        return errno == ENOENT ? 0 : fail(r, path);
    }
    if (!S_ISDIR(st.st_mode)) {
        if (unlink(path) != 0 && errno != ENOENT) {
            return fail(r, path);
        }
        done(r);
        return 0;
    }
    /* The names first, then the deletes: no reading a folder while its
       entries go. */
    DIR *d = opendir(path);
    if (!d) {
        return errno == ENOENT ? 0 : fail(r, path);
    }
    size_t count = 0, cap = 0, bytes = 0;
    char *names = NULL;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) {
            continue;
        }
        size_t n = strlen(e->d_name) + 1;
        if (bytes + n > cap) {
            size_t want = cap ? cap * 2 : 4096;
            while (want < bytes + n) {
                want *= 2;
            }
            char *grown = realloc(names, want);
            if (!grown) {
                free(names);
                closedir(d);
                errno = ENOMEM;
                return fail(r, path);
            }
            names = grown;
            cap = want;
        }
        memcpy(names + bytes, e->d_name, n);
        bytes += n;
        count++;
    }
    closedir(d);
    char child[O2N_PATH_MAX];
    int rc = 0;
    for (size_t off = 0, k = 0; k < count && rc == 0; k++) {
        const char *name = names + off;
        off += strlen(name) + 1;
        int n = snprintf(child, sizeof(child), "%s/%s", path, name);
        if (n <= 0 || (size_t)n >= sizeof(child)) {
            errno = ENAMETOOLONG;
            rc = fail(r, path);
            break;
        }
        rc = remove_tree(r, child);
    }
    free(names);
    if (rc) {
        return rc;
    }
    if (rmdir(path) != 0 && errno != ENOENT) {
        return fail(r, path);
    }
    done(r);
    return 0;
}

/* Deletes an empty folder; one with something in it stays. */
static void remove_if_empty(Runner *r, const char *path)
{
    if (rmdir(path) == 0) {
        done(r);
    }
}

int o2n_remove_run(const char *root, const char *folder, const char *title,
                   const O2nRemovePlan *plan, O2nRemoveProgress progress, void *ctx, char *err,
                   size_t errsz)
{
    Runner r = {progress, ctx, 0, err, errsz};
    bool versions = false;
    err[0] = 0;
    for (uint32_t k = 0; k < plan->count; k++) {
        const O2nRemoveTarget *t = &plan->t[k];
        if (!o2n_remove_allowed(root, folder, title, t->path)) {
            snprintf(err, errsz, "%s: not a file of this game", t->path);
            return -1;
        }
        if (remove_tree(&r, t->path) != 0) {
            return -1;
        }
        versions |= t->part == O2N_RM_ROMFS || t->part == O2N_RM_CODE;
    }
    if (versions) {
        char game[O2N_PATH_MAX], path[O2N_PATH_MAX + 16];
        static char dirs[VERSIONS_MAX][O2N_PATH_MAX];
        snprintf(game, sizeof(game), "%s/games/%s", root, folder);
        int nv = version_dirs(game, dirs, VERSIONS_MAX);
        for (int v = 0; v < nv; v++) {
            remove_if_empty(&r, dirs[v]);
        }
        snprintf(path, sizeof(path), "%s/updates", game);
        remove_if_empty(&r, path);
    }
    return 0;
}
