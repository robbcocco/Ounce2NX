/* RomFS set-up on the launcher thread, before game entry. See o2n/romfs_io.h. */

#include <switch.h>

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "o2n/config.h"
#include "o2n/ipc.h"
#include "o2n/log.h"
#include "o2n/romfs_io.h"

/* Files and folders; files past O2N_ROMFS_OPEN_AT_BOOT are opened when first
   read, so this bounds only the walk's and the image's memory (some MiB). */
#define ROMFS_MAX_ENTRIES 32768
#define CHECK_BYTES 64

static O2nRomfsImage g_img;
static O2nRomfsHandle *g_handles;
static FsFile *g_files;
static O2nIpcRomStorage g_storage;
static const char **g_names;
static O2nRomfsFileStat *g_fstat;
/* The overlay pack (o2n/romfs.h): its file object and the ranges served. */
static FsFile g_ovl_file;
static O2nRovl *g_ovl;
/* Files in parts (o2n/romfs.h): their file objects, handles and sizes. */
static FsFile *g_part_files;
static O2nRomfsHandle *g_part_handles;
static uint64_t *g_part_sizes;
/* Files opened when first read (o2n/romfs_io.h): their state, and the card
   path of the romfs folder. */
static O2nRomfsLazy *g_lazy;
static char *g_root;

typedef struct {
    O2nRomfsEntry *e;
    uint8_t *nparts; /* per entry: its parts, 0 for one file */
    uint32_t parts;  /* all entries' parts */
    uint32_t n;
    bool full;
    const char *const *hide; /* paths left out (game.ini romfs_hide) */
    uint32_t nhide;
    bool hit[O2N_ROMFS_HIDE_MAX];
} Walk;

/* Index of the romfs_hide path equal to rel, or -1. Called for every file and
   directory, so a directory path leaves out its whole subtree. */
static int hide_index(const Walk *w, const char *rel)
{
    for (uint32_t i = 0; i < w->nhide; i++) {
        if (strcmp(w->hide[i], rel) == 0) {
            return (int)i;
        }
    }
    return -1;
}

/* A folder of parts (o2n/romfs.h): their count and summed size. Every name
   in it must be a part, from 0 without a gap, none empty. */
static bool parts_scan(const char *path, uint32_t *count, uint64_t *total)
{
    DIR *d = opendir(path);
    if (!d) {
        O2N_ERR("romfs: cannot list %s", path);
        return false;
    }
    uint64_t seen = 0;
    int top = -1;
    bool ok = true;
    *total = 0;
    struct dirent *de;
    while (ok && (de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
            continue;
        }
        char full[O2N_PATH_MAX + O2N_ROMFS_PATH_MAX + 8];
        struct stat st;
        int k = o2n_romfs_part_index(de->d_name);
        int fl = snprintf(full, sizeof(full), "%s/%s", path, de->d_name);
        if (k < 0 || fl < 0 || (size_t)fl >= sizeof(full) || stat(full, &st) != 0 ||
            !S_ISREG(st.st_mode) || st.st_size <= 0) {
            O2N_ERR("romfs: %s does not belong in a folder of parts (only the files 0 to %u, "
                    "none empty)",
                    full, O2N_ROMFS_PART_MAX - 1);
            ok = false;
            break;
        }
        seen |= 1ull << k;
        top = k > top ? k : top;
        *total += (uint64_t)st.st_size;
    }
    closedir(d);
    if (ok && (top < 0 || seen != (top == 63 ? ~0ull : (1ull << (top + 1)) - 1))) {
        O2N_ERR("romfs: %s: the parts must be 0 to n without a gap", path);
        ok = false;
    }
    *count = ok ? (uint32_t)(top + 1) : 0;
    return ok;
}

/* Adds everything under root/rel (rel "" for the root itself). */
static bool walk(Walk *w, const char *root, const char *rel)
{
    char path[O2N_PATH_MAX];
    snprintf(path, sizeof(path), "%s%s%s", root, rel[0] ? "/" : "", rel);
    DIR *d = opendir(path);
    if (!d) {
        O2N_ERR("romfs: cannot list %s", path);
        return false;
    }
    bool ok = true, empty = true;
    struct dirent *de;
    while (ok && (de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
            continue;
        }
        empty = false;
        char child[O2N_ROMFS_PATH_MAX + 1], full[O2N_PATH_MAX + O2N_ROMFS_PATH_MAX + 2];
        int n = snprintf(child, sizeof(child), "%s%s%s", rel, rel[0] ? "/" : "", de->d_name);
        int fn = snprintf(full, sizeof(full), "%s/%s", root, child);
        struct stat st;
        if (n < 0 || (size_t)n >= sizeof(child) || fn < 0 || (size_t)fn >= sizeof(full) ||
            stat(full, &st) != 0) {
            O2N_ERR("romfs: cannot read %s", full);
            ok = false;
            break;
        }
        /* A folder of parts is the file it stands for. */
        size_t base = S_ISDIR(st.st_mode) ? o2n_romfs_parts_base(de->d_name) : 0;
        if (base) {
            child[n - (strlen(de->d_name) - base)] = 0;
        }
        int hi = hide_index(w, child);
        if (hi >= 0) {
            w->hit[hi] = true;
            O2N_INFO("romfs: left out %s%s (game.ini romfs_hide); the game finds it missing",
                     child, S_ISDIR(st.st_mode) && !base ? "/ and everything under it" : "");
            continue;
        }
        if (base) {
            uint32_t np;
            uint64_t total;
            if (w->n >= ROMFS_MAX_ENTRIES) {
                w->full = true;
                ok = false;
            } else if ((ok = parts_scan(full, &np, &total))) {
                w->e[w->n].path = strdup(child);
                w->e[w->n].size = total;
                w->e[w->n].dir = false;
                w->nparts[w->n] = (uint8_t)np;
                w->parts += np;
                ok = w->e[w->n++].path != NULL;
                O2N_INFO("romfs: %s is stored in %u parts, 0x%lx bytes in all", child, np,
                         (unsigned long)total);
            }
        } else if (S_ISDIR(st.st_mode)) {
            ok = walk(w, root, child);
        } else if (w->n >= ROMFS_MAX_ENTRIES) {
            w->full = true;
            ok = false;
        } else {
            w->e[w->n].path = strdup(child);
            w->e[w->n].size = (uint64_t)st.st_size;
            w->e[w->n].dir = false;
            ok = w->e[w->n++].path != NULL;
        }
    }
    closedir(d);
    if (ok && empty && rel[0]) {
        if (w->n >= ROMFS_MAX_ENTRIES) {
            w->full = true;
            return false;
        }
        w->e[w->n].path = strdup(rel);
        w->e[w->n].size = 0;
        w->e[w->n].dir = true;
        ok = w->e[w->n++].path != NULL;
    }
    return ok;
}

/* The raw read path against stdio, on the first file with enough bytes. */
static bool self_check(const char *root, const Walk *w)
{
    for (uint32_t i = 0; i < w->n; i++) {
        if (w->e[i].dir || w->nparts[i] || w->e[i].size < CHECK_BYTES ||
            (g_lazy && g_lazy[i].lazy)) {
            continue;
        }
        uint8_t *raw = (uint8_t *)malloc(CHECK_BYTES), want[CHECK_BYTES];
        char full[O2N_PATH_MAX];
        snprintf(full, sizeof(full), "%s/%s", root, w->e[i].path);
        FILE *f = fopen(full, "rb");
        bool have = f && fread(want, 1, CHECK_BYTES, f) == CHECK_BYTES;
        if (f) {
            fclose(f);
        }
        uint64_t got = 0;
        uint32_t rc = raw ? o2n_romfs_file_read(&g_handles[i], 0, (uint64_t)(uintptr_t)raw,
                                                CHECK_BYTES, &got)
                          : 1;
        bool same = have && rc == 0 && got == CHECK_BYTES && memcmp(raw, want, CHECK_BYTES) == 0;
        O2N_INFO("romfs: raw read check on %s: result 0x%x, %lu bytes, %s", w->e[i].path, rc,
                 (unsigned long)got, same ? "same as stdio" : "DIFFERENT from stdio");
        free(raw);
        return same;
    }
    O2N_INFO("romfs: no file of %u bytes to check the raw read path with", CHECK_BYTES);
    return true;
}

/* Closing for others: reads O2N_ROMFS_LAZY_OPEN + 2 files opened at their
   first read, entry first first, so the last ones close the least recently
   read; then entry first again, against stdio's bytes (want). All of them
   are closed after. */
static bool sweep_check(const Walk *w, uint32_t first, uint8_t *raw, const uint8_t *want)
{
    uint32_t opens0, closes0, opens1, closes1, n = 0, failed = 0;
    o2n_romfs_io_lazy_counts(&opens0, &closes0);
    for (uint32_t i = first; i < w->n && n < O2N_ROMFS_LAZY_OPEN + 2; i++) {
        if (!g_lazy[i].lazy || w->e[i].size == 0) {
            continue;
        }
        uint64_t len = w->e[i].size < CHECK_BYTES ? w->e[i].size : CHECK_BYTES;
        failed += o2n_romfs_io_read_file(i, 0, (uint64_t)(uintptr_t)raw, len) != 0;
        n++;
    }
    uint32_t rc = o2n_romfs_io_read_file(first, 0, (uint64_t)(uintptr_t)raw, CHECK_BYTES);
    o2n_romfs_io_lazy_counts(&opens1, &closes1);
    bool same = rc == 0 && memcmp(raw, want, CHECK_BYTES) == 0;
    for (uint32_t i = 0; i < w->n; i++) {
        if (g_lazy[i].lazy) {
            o2n_romfs_io_lazy_close(i);
        }
    }
    /* With more files than slots, at least the first one went. */
    bool full = n == O2N_ROMFS_LAZY_OPEN + 2;
    O2N_INFO("romfs: closing for others, checked: %u files read (%u failed), %u opened, %u closed "
             "for others; the first read again: 0x%x, %s",
             n, failed, opens1 - opens0, closes1 - closes0, rc,
             same ? "same as stdio" : "DIFFERENT from stdio");
    return failed == 0 && same && (!full || closes1 - closes0 >= 2);
}

/* Opening at the first read against stdio, on the first file opened so with
   enough bytes: read (opens it), closed, read again (opens it again); then
   sweep_check. */
static bool lazy_check(const char *root, const Walk *w)
{
    for (uint32_t i = 0; i < w->n; i++) {
        if (!g_lazy[i].lazy || w->e[i].size < CHECK_BYTES) {
            continue;
        }
        uint8_t *raw = (uint8_t *)malloc(2 * CHECK_BYTES), want[CHECK_BYTES];
        char full[O2N_PATH_MAX];
        snprintf(full, sizeof(full), "%s/%s", root, w->e[i].path);
        FILE *f = fopen(full, "rb");
        bool have = f && fread(want, 1, CHECK_BYTES, f) == CHECK_BYTES;
        if (f) {
            fclose(f);
        }
        uint32_t rc1 = 1, rc2 = 1, obj = 0, left = 1;
        if (raw) {
            rc1 = o2n_romfs_io_read_file(i, 0, (uint64_t)(uintptr_t)raw, CHECK_BYTES);
            obj = g_lazy[i].object;
            o2n_romfs_io_lazy_close(i);
            left = g_lazy[i].object;
            rc2 = o2n_romfs_io_read_file(i, 0, (uint64_t)(uintptr_t)raw + CHECK_BYTES,
                                         CHECK_BYTES);
            o2n_romfs_io_lazy_close(i);
        }
        bool same = have && rc1 == 0 && rc2 == 0 && obj != 0 && left == 0 &&
                    memcmp(raw, want, CHECK_BYTES) == 0 &&
                    memcmp(raw + CHECK_BYTES, want, CHECK_BYTES) == 0;
        O2N_INFO("romfs: opening at the first read, checked on %s: object %u, read 0x%x, closed, "
                 "read again 0x%x; %s",
                 w->e[i].path, obj, rc1, rc2, same ? "same as stdio" : "DIFFERENT from stdio");
        if (same) {
            same = sweep_check(w, i, raw, want);
        }
        free(raw);
        return same;
    }
    O2N_INFO("romfs: no file of %u bytes to check opening at the first read with", CHECK_BYTES);
    return true;
}

static void free_walk(Walk *w)
{
    for (uint32_t i = 0; i < w->n; i++) {
        free((void *)w->e[i].path);
    }
    free(w->e);
    free(w->nparts);
}

/* Opens the parts of entry i (path is the card path of the file they stand
   for) from g_part_*[*next] on, and checks their sizes add up. */
static bool open_parts(FsFileSystem *sd, const char *path, const Walk *w, uint32_t i,
                       uint32_t *next)
{
    uint32_t first = *next;
    uint64_t sum = 0;
    for (uint32_t k = 0; k < w->nparts[i]; k++) {
        char pp[FS_MAX_PATH];
        int pl = snprintf(pp, sizeof(pp), "%s%s/%u", path, O2N_ROMFS_PARTS_SUFFIX, k);
        FsFile *f = &g_part_files[first + k];
        s64 size = 0;
        Result rc = pl > 0 && (size_t)pl < sizeof(pp) ? fsFsOpenFile(sd, pp, FsOpenMode_Read, f)
                                                      : MAKERESULT(Module_Libnx, LibnxError_BadInput);
        if (R_SUCCEEDED(rc)) {
            ++*next;
            rc = fsFileGetSize(f, &size);
        }
        if (R_FAILED(rc)) {
            O2N_ERR("romfs: open %s: 0x%x; not served", pp, rc);
            return false;
        }
        g_part_handles[first + k].session = f->s.session;
        g_part_handles[first + k].object = f->s.object_id;
        g_part_sizes[first + k] = (uint64_t)size;
        sum += (uint64_t)size;
    }
    if (sum != w->e[i].size) {
        O2N_ERR("romfs: the parts of %s add up to 0x%lx bytes now, 0x%lx when listed; not served",
                path, (unsigned long)sum, (unsigned long)w->e[i].size);
        return false;
    }
    g_handles[i].session = g_part_handles[first].session;
    g_handles[i].object = g_part_handles[first].object;
    g_handles[i].nparts = w->nparts[i];
    g_handles[i].parts = &g_part_handles[first];
    g_handles[i].part_sizes = &g_part_sizes[first];
    return true;
}

/* Whether rel, or a folder above it, is left out by romfs_hide (a packed
   RomFS's index lists only files and empty folders); logs a hide path the
   first time it matches. */
static bool pack_hidden(Walk *w, const char *rel)
{
    for (uint32_t i = 0; i < w->nhide; i++) {
        size_t n = strlen(w->hide[i]);
        if (strncmp(rel, w->hide[i], n) == 0 && (rel[n] == 0 || rel[n] == '/')) {
            if (!w->hit[i]) {
                w->hit[i] = true;
                O2N_INFO("romfs: left out %s%s (game.ini romfs_hide); the game finds it missing",
                         w->hide[i], rel[n] ? "/ and everything under it" : "");
            }
            return true;
        }
    }
    return false;
}

/* A packed RomFS's index (o2n/romfs.h) into w: its files and empty folders,
   each file's offset in the data into *bases, the data parts into ix. */
static bool pack_read(const char *index, Walk *w, uint64_t **bases, O2nRomfsPackIndex *ix)
{
    FILE *f = fopen(index, "rb");
    if (f) {
        setvbuf(f, NULL, _IONBF, 0); /* one read, not one per KiB (newlib's 1 KiB buffer) */
    }
    struct stat st;
    size_t len = f && fstat(fileno(f), &st) == 0 && st.st_size > 0 ? (size_t)st.st_size : 0;
    uint8_t *d = len ? (uint8_t *)malloc(len) : NULL;
    bool ok = d && fread(d, 1, len, f) == len;
    if (f) {
        fclose(f);
    }
    char err[160] = "";
    if (!ok) {
        O2N_ERR("romfs: cannot read %s; not served", index);
        free(d);
        return false;
    }
    if (o2n_romfs_pack_open(d, len, ix, err, sizeof(err)) != 0) {
        O2N_ERR("romfs: %s: %s; not served", index, err);
        free(d);
        return false;
    }
    uint32_t cap = ix->count ? ix->count : 1;
    w->e = (O2nRomfsEntry *)calloc(cap, sizeof(O2nRomfsEntry));
    w->nparts = (uint8_t *)calloc(cap, 1);
    *bases = (uint64_t *)calloc(cap, sizeof(uint64_t));
    if (!w->e || !w->nparts || !*bases) {
        O2N_ERR("romfs: out of memory for %u entries; not served", ix->count);
        free(d);
        return false;
    }
    O2nRomfsPackItem it;
    int r;
    while ((r = o2n_romfs_pack_next(d, len, ix, &it, err, sizeof(err))) == 1) {
        char *path = (char *)malloc(it.path_len + 1);
        if (!path) {
            snprintf(err, sizeof(err), "out of memory");
            r = -1;
            break;
        }
        memcpy(path, it.path, it.path_len);
        path[it.path_len] = 0;
        if (pack_hidden(w, path)) {
            free(path);
            continue;
        }
        w->e[w->n].path = path;
        w->e[w->n].size = it.size;
        w->e[w->n].dir = it.dir;
        (*bases)[w->n++] = it.offset;
    }
    free(d);
    if (r != 0) {
        O2N_ERR("romfs: %s: %s; not served", index, err);
        return false;
    }
    return true;
}

/* Opens the data parts of the packed RomFS in folder pack (card path) and
   points every file's handle at them, at its offset in the data. */
static bool pack_open(FsFileSystem *sd, const char *pack, const O2nRomfsPackIndex *ix,
                      const Walk *w, const uint64_t *bases, uint32_t *opened)
{
    for (uint32_t k = 0; k < ix->parts; k++) {
        char pp[FS_MAX_PATH];
        int pl = snprintf(pp, sizeof(pp), "%s/%u", pack, k);
        FsFile *f = &g_part_files[k];
        s64 size = 0;
        Result rc = pl > 0 && (size_t)pl < sizeof(pp) ? fsFsOpenFile(sd, pp, FsOpenMode_Read, f)
                                                      : MAKERESULT(Module_Libnx, LibnxError_BadInput);
        if (R_SUCCEEDED(rc)) {
            ++*opened;
            rc = fsFileGetSize(f, &size);
        }
        if (R_FAILED(rc) || (uint64_t)size != ix->sizes[k]) {
            O2N_ERR("romfs: data part %s: 0x%x, 0x%lx bytes, the index says 0x%lx; not served", pp,
                    rc, (unsigned long)size, (unsigned long)ix->sizes[k]);
            return false;
        }
        g_part_handles[k].session = f->s.session;
        g_part_handles[k].object = f->s.object_id;
        g_part_sizes[k] = ix->sizes[k];
    }
    for (uint32_t i = 0; i < w->n; i++) {
        if (w->e[i].dir) {
            continue;
        }
        g_handles[i].session = g_part_handles[0].session;
        g_handles[i].object = g_part_handles[0].object;
        g_handles[i].nparts = ix->parts;
        g_handles[i].parts = g_part_handles;
        g_handles[i].part_sizes = g_part_sizes;
        g_handles[i].base = bases[i];
    }
    return true;
}

/* The packed read path against stdio, on the first file whose first
   CHECK_BYTES lie in one data part (pack: the folder, "sdmc:/..."). */
static bool pack_check(const char *pack, const Walk *w, const uint64_t *bases,
                       const O2nRomfsPackIndex *ix)
{
    for (uint32_t i = 0; i < w->n; i++) {
        uint32_t k;
        uint64_t in, left;
        if (w->e[i].dir || w->e[i].size < CHECK_BYTES ||
            !o2n_romfs_part_at(ix->sizes, ix->parts, bases[i], &k, &in, &left) ||
            left < CHECK_BYTES) {
            continue;
        }
        uint8_t *raw = (uint8_t *)malloc(CHECK_BYTES), want[CHECK_BYTES];
        char full[O2N_PATH_MAX + 16];
        snprintf(full, sizeof(full), "%s/%u", pack, k);
        FILE *f = fopen(full, "rb");
        bool have = f && fseek(f, (long)in, SEEK_SET) == 0 && fread(want, 1, CHECK_BYTES, f) == CHECK_BYTES;
        if (f) {
            fclose(f);
        }
        o2n_romfs_io_set(&g_img, g_handles, g_names, NULL);
        uint32_t rc = raw ? o2n_romfs_io_read_file(i, 0, (uint64_t)(uintptr_t)raw, CHECK_BYTES) : 1;
        bool same = have && rc == 0 && memcmp(raw, want, CHECK_BYTES) == 0;
        O2N_INFO("romfs: packed read check on %s (part %u at 0x%lx): result 0x%x, %s",
                 w->e[i].path, k, (unsigned long)in, rc,
                 same ? "same as stdio" : "DIFFERENT from stdio");
        free(raw);
        return same;
    }
    O2N_INFO("romfs: no file of %u bytes to check the packed read path with", CHECK_BYTES);
    return true;
}

bool o2n_romfs_start(const char *dir, const char *const *hide, uint32_t nhide)
{
    if (!dir || !dir[0]) {
        O2N_INFO("romfs: the dump has no romfs folder; fsp-srv 200 goes to the service");
        return false;
    }
    const char *dev = "sdmc:";
    if (strncmp(dir, dev, strlen(dev)) != 0) {
        O2N_ERR("romfs: %s is not on the SD card; not served", dir);
        return false;
    }
    u64 t0 = armGetSystemTick();
    Walk w = {0};
    w.hide = hide;
    w.nhide = nhide < O2N_ROMFS_HIDE_MAX ? nhide : O2N_ROMFS_HIDE_MAX;
    /* A packed RomFS beside the folder's name is served in its place. */
    char pack[O2N_PATH_MAX], index[O2N_PATH_MAX + 16];
    snprintf(pack, sizeof(pack), "%s%s", dir, O2N_ROMFS_PACK_SUFFIX);
    snprintf(index, sizeof(index), "%s/%s", pack, O2N_ROMFS_PACK_INDEX);
    struct stat ist;
    bool packed = stat(index, &ist) == 0;
    uint64_t *bases = NULL;
    O2nRomfsPackIndex ix = {0};
    char err[160] = "";
    if (packed) {
        if (!pack_read(index, &w, &bases, &ix)) {
            free(bases);
            free_walk(&w);
            return false;
        }
    } else {
        w.e = (O2nRomfsEntry *)calloc(ROMFS_MAX_ENTRIES, sizeof(O2nRomfsEntry));
        w.nparts = (uint8_t *)calloc(ROMFS_MAX_ENTRIES, 1);
        if (!w.e || !w.nparts) {
            O2N_ERR("romfs: out of memory; not served");
            free_walk(&w);
            return false;
        }
        if (!walk(&w, dir, "")) {
            if (w.full) {
                O2N_ERR("romfs: more than %u files and folders; not served (a packed RomFS has "
                        "no such limit: scripts/sdftp.py push-romfs --pack)",
                        ROMFS_MAX_ENTRIES);
            }
            free_walk(&w);
            return false;
        }
    }
    for (uint32_t i = 0; i < w.nhide; i++) {
        if (!w.hit[i]) {
            O2N_ERR("romfs: romfs_hide %s matches nothing in %s", w.hide[i], packed ? pack : dir);
        }
    }
    if (o2n_romfs_build(w.e, w.n, &g_img, err, sizeof(err)) != 0) {
        O2N_ERR("romfs: %s; not served", err);
        free(bases);
        free_walk(&w);
        return false;
    }
    FsFileSystem *sd = fsdevGetDeviceFileSystem("sdmc");
    g_handles = (O2nRomfsHandle *)calloc(w.n ? w.n : 1, sizeof(O2nRomfsHandle));
    g_files = (FsFile *)calloc(w.n && !packed ? w.n : 1, sizeof(FsFile));
    uint32_t np = packed ? ix.parts : w.parts ? w.parts : 1, parts_open = 0;
    g_part_files = (FsFile *)calloc(np, sizeof(FsFile));
    g_part_handles = (O2nRomfsHandle *)calloc(np, sizeof(O2nRomfsHandle));
    g_part_sizes = (uint64_t *)calloc(np, sizeof(uint64_t));
    /* More files (and parts) than O2N_ROMFS_OPEN_AT_BOOT: the rest are
       opened when first read, as objects of the SD card's domain session,
       by their path in the folder (the read log's names). */
    uint32_t want = 0;
    for (uint32_t i = 0; !packed && i < w.n; i++) {
        want += w.e[i].dir ? 0 : w.nparts[i] ? w.nparts[i] : 1;
    }
    bool lazy = want > O2N_ROMFS_OPEN_AT_BOOT;
    if (lazy) {
        g_lazy = (O2nRomfsLazy *)calloc(w.n ? w.n : 1, sizeof(O2nRomfsLazy));
        g_root = strdup(dir + strlen(dev));
    }
    /* For the read log and those opens: each file's path, the walk's until
       the romfs is served, and its counters. Without them the reads are
       only counted in total. */
    g_names = (const char **)calloc(w.n ? w.n : 1, sizeof(char *));
    g_fstat = (O2nRomfsFileStat *)calloc(w.n ? w.n : 1, sizeof(O2nRomfsFileStat));
    if (g_names && g_fstat) {
        for (uint32_t i = 0; i < w.n; i++) {
            g_names[i] = w.e[i].path;
        }
    } else {
        if (!lazy) {
            O2N_ERR("romfs: out of memory for the per-file read log; reads are counted in total");
        }
        free(g_names);
        free(g_fstat);
        g_names = NULL;
        g_fstat = NULL;
    }
    bool ok = sd && g_handles && g_files && g_part_files && g_part_handles && g_part_sizes &&
              (!lazy || (g_lazy && g_root && g_names));
    if (ok && lazy && sd->s.object_id == 0) {
        O2N_ERR("romfs: %u files, and the SD card's session is not a domain to open those past "
                "%u on; not served",
                want, O2N_ROMFS_OPEN_AT_BOOT);
        ok = false;
    } else if (!ok) {
        O2N_ERR("romfs: %s; not served", sd ? "out of memory" : "no SD card file system");
    }
    uint32_t opened = 0, later = 0;
    if (ok && packed) {
        ok = pack_open(sd, pack + strlen(dev), &ix, &w, bases, &parts_open);
        opened = parts_open;
    }
    for (uint32_t i = 0; ok && !packed && i < w.n; i++) {
        if (w.e[i].dir) {
            continue;
        }
        char path[FS_MAX_PATH];
        snprintf(path, sizeof(path), "%s/%s", dir + strlen(dev), w.e[i].path);
        if (w.nparts[i]) {
            ok = open_parts(sd, path, &w, i, &parts_open);
            opened += ok ? w.nparts[i] : 0;
            continue;
        }
        if (lazy && opened >= O2N_ROMFS_OPEN_AT_BOOT) {
            g_lazy[i].lazy = 1;
            later++;
            continue;
        }
        Result rc = fsFsOpenFile(sd, path, FsOpenMode_Read, &g_files[i]);
        if (R_FAILED(rc)) {
            O2N_ERR("romfs: open %s: 0x%x; not served", path, rc);
            ok = false;
            break;
        }
        g_handles[i].session = g_files[i].s.session;
        g_handles[i].object = g_files[i].s.object_id;
        if (opened++ == 0) {
            O2N_INFO("romfs: file objects on session 0x%x (own handle %u), first object %u",
                     g_files[i].s.session, g_files[i].s.own_handle, g_files[i].s.object_id);
        }
    }
    if (ok && !(packed ? pack_check(pack, &w, bases, &ix) : self_check(dir, &w))) {
        O2N_ERR("romfs: the raw read path does not match stdio; not served");
        ok = false;
    }
    if (ok && lazy) {
        o2n_romfs_io_set_lazy(g_lazy, sd->s.session, sd->s.object_id, g_root);
        o2n_romfs_io_set(&g_img, g_handles, g_names, NULL);
        if (!lazy_check(dir, &w)) {
            O2N_ERR("romfs: opening files at their first read does not work; not served");
            ok = false;
        }
    }
    if (!ok) {
        o2n_romfs_io_set(NULL, NULL, NULL, NULL);
        o2n_romfs_io_set_lazy(NULL, 0, 0, NULL);
        free(g_lazy);
        free(g_root);
        free(g_names); /* its paths are the walk's */
        free(g_fstat);
        g_lazy = NULL;
        g_root = NULL;
        g_names = NULL;
        g_fstat = NULL;
        for (uint32_t i = 0; g_files && !packed && i < w.n; i++) {
            if (!w.e[i].dir && serviceIsActive(&g_files[i].s)) {
                fsFileClose(&g_files[i]);
            }
        }
        for (uint32_t k = 0; g_part_files && k < parts_open; k++) {
            fsFileClose(&g_part_files[k]);
        }
        free(g_files);
        free(g_handles);
        free(g_part_files);
        free(g_part_handles);
        free(g_part_sizes);
        g_files = NULL;
        g_handles = NULL;
        g_part_files = NULL;
        g_part_handles = NULL;
        g_part_sizes = NULL;
        o2n_romfs_free(&g_img);
        free(bases);
        free_walk(&w);
        return false;
    }
    free(bases);
    /* The names take the walk's paths over. */
    for (uint32_t i = 0; g_names && i < w.n; i++) {
        w.e[i].path = NULL;
    }
    free_walk(&w);
    o2n_romfs_io_set(&g_img, g_handles, g_names, g_fstat);
    g_storage.size = g_img.size;
    g_storage.read = o2n_romfs_io_read;
    o2n_ipc_set_rom_storage(&g_storage);
    char more[96] = "";
    if (later) {
        snprintf(more, sizeof(more), " (%u more opened at their first read, at most %u at once)",
                 later, O2N_ROMFS_LAZY_OPEN);
    } else if (packed) {
        snprintf(more, sizeof(more), " (the data parts of the packed RomFS in %s%s)", "romfs",
                 O2N_ROMFS_PACK_SUFFIX);
    }
    O2N_INFO("romfs: %u files, %u directories, image 0x%lx bytes (metadata 0x%x at 0x%lx), "
             "%u files open%s, %lu ms; served for fsp-srv 200",
             g_img.file_count, g_img.dir_count, (unsigned long)g_img.size, g_img.meta_size,
             (unsigned long)g_img.meta_offset, opened, more,
             (unsigned long)(armTicksToNs(armGetSystemTick() - t0) / 1000000));
    return true;
}

/* The image file of entry e (its size), or NULL. */
static const O2nRomfsFile *file_of_entry(uint32_t e)
{
    for (uint32_t j = 0; j < g_img.file_count; j++) {
        if (g_img.files[j].entry == e) {
            return &g_img.files[j];
        }
    }
    return NULL;
}

/* Whether range r (file entry e) still holds the bytes the pack was made
   over: the file's size and the hash of the range's first bytes. */
static bool overlay_check(const O2nRovlEntry *r, uint32_t e, uint8_t *buf)
{
    const O2nRomfsFile *f = file_of_entry(e);
    if (!f || f->size != r->file_size) {
        O2N_ERR("romfs: %s: %s is 0x%lx bytes, the pack was made for 0x%lx; its range at "
                "+0x%lx is left out",
                O2N_ROVL_NAME, r->path, (unsigned long)(f ? f->size : 0),
                (unsigned long)r->file_size, (unsigned long)r->offset);
        return false;
    }
    uint64_t n = r->length < O2N_ROVL_CHECK ? r->length : O2N_ROVL_CHECK;
    uint32_t rc = o2n_romfs_io_read_file(e, r->offset, (uint64_t)(uintptr_t)buf, n);
    if (rc || o2n_fnv64(O2N_FNV64_INIT, buf, n) != r->check) {
        O2N_ERR("romfs: %s: the bytes of %s at +0x%lx are not the ones the pack was made over "
                "(read 0x%x); the range is left out",
                O2N_ROVL_NAME, r->path, (unsigned long)r->offset, rc);
        return false;
    }
    return true;
}

void o2n_romfs_overlay_start(const char *path)
{
    const char *dev = "sdmc:";
    if (!g_handles || !g_names || strncmp(path, dev, strlen(dev)) != 0) {
        return;
    }
    FsFileSystem *sd = fsdevGetDeviceFileSystem("sdmc");
    struct stat st;
    if (!sd || stat(path, &st) != 0) {
        return; /* no pack: the game's own bytes */
    }
    s64 size = 0;
    Result rc = fsFsOpenFile(sd, path + strlen(dev), FsOpenMode_Read, &g_ovl_file);
    if (R_SUCCEEDED(rc)) {
        rc = fsFileGetSize(&g_ovl_file, &size);
    }
    if (R_FAILED(rc)) {
        O2N_ERR("romfs: open %s: 0x%x; the game's own bytes are served", path, rc);
        return;
    }
    size_t tab = O2N_ROVL_HEADER + (size_t)O2N_ROVL_MAX * O2N_ROVL_ENTRY;
    if ((uint64_t)size < tab) {
        tab = (size_t)size;
    }
    uint8_t *buf = (uint8_t *)malloc(tab > O2N_ROVL_CHECK ? tab : O2N_ROVL_CHECK);
    O2nRovlEntry *ents = (O2nRovlEntry *)calloc(O2N_ROVL_MAX, sizeof(O2nRovlEntry));
    g_ovl = (O2nRovl *)calloc(O2N_ROVL_MAX, sizeof(O2nRovl));
    u64 got = 0;
    char err[128] = "";
    int n = -1;
    if (buf && ents && g_ovl &&
        R_SUCCEEDED(fsFileRead(&g_ovl_file, 0, buf, tab, FsReadOption_None, &got)) &&
        got == tab) {
        n = o2n_rovl_parse(buf, tab, (uint64_t)size, ents, O2N_ROVL_MAX, err, sizeof(err));
    } else {
        snprintf(err, sizeof(err), "cannot read its entry table");
    }
    uint32_t kept = 0, files = 0, last = UINT32_MAX;
    uint64_t bytes = 0;
    for (int i = 0; i < n; i++) {
        uint32_t e = UINT32_MAX;
        for (uint32_t k = 0; k < g_img.file_count && e == UINT32_MAX; k++) {
            uint32_t ek = g_img.files[k].entry;
            if (g_names[ek] && strcmp(g_names[ek], ents[i].path) == 0) {
                e = ek;
            }
        }
        if (e == UINT32_MAX) {
            O2N_ERR("romfs: %s names %s, which the RomFS does not have; left out", O2N_ROVL_NAME,
                    ents[i].path);
            continue;
        }
        if (!overlay_check(&ents[i], e, buf)) {
            continue;
        }
        /* Sorted by entry, then offset (the pack sorts by path). */
        uint32_t at = kept;
        while (at && (g_ovl[at - 1].entry > e ||
                      (g_ovl[at - 1].entry == e && g_ovl[at - 1].offset > ents[i].offset))) {
            g_ovl[at] = g_ovl[at - 1];
            at--;
        }
        g_ovl[at] = (O2nRovl){e, ents[i].offset, ents[i].length, ents[i].data};
        kept++;
        files += e != last;
        last = e;
        bytes += ents[i].length;
    }
    free(ents);
    free(buf);
    if (n < 0) {
        O2N_ERR("romfs: %s: %s; the game's own bytes are served", path, err);
    }
    if (!kept) {
        fsFileClose(&g_ovl_file);
        free(g_ovl);
        g_ovl = NULL;
        return;
    }
    O2nRomfsHandle h = {.session = g_ovl_file.s.session, .object = g_ovl_file.s.object_id};
    o2n_romfs_io_set_overlay(g_ovl, kept, &h);
    O2N_INFO("romfs: %s: %u of %d ranges over %u file(s) are served from it (0x%lx bytes of "
             "the files)",
             O2N_ROVL_NAME, kept, n, files, (unsigned long)bytes);
}
