#include "o2n/romfs.h"

#include <stdlib.h>
#include <string.h>

#include "o2n/util.h"

#define DIR_ENTRY 0x18u
#define FILE_ENTRY 0x20u

typedef struct {
    char *path; /* full path, leading '/'; "" for the root */
    uint32_t name_off, name_len;
    uint32_t parent; /* index into the sorted directories */
    uint32_t entry_offset;
    uint32_t child, sibling, file; /* indices, UINT32_MAX = none */
    uint32_t src;
    uint64_t size, data; /* files */
} Node;

#define NONE UINT32_MAX

uint32_t o2n_romfs_hash(uint32_t parent, const char *name, size_t len)
{
    uint32_t h = parent ^ 123456789u;
    for (size_t i = 0; i < len; i++) {
        h = (h >> 5) | (h << 27);
        h ^= (uint32_t)(uint8_t)name[i];
    }
    return h;
}

uint32_t o2n_romfs_buckets(uint32_t n)
{
    if (n < 3) {
        return 3;
    }
    if (n < 19) {
        return n | 1;
    }
    uint32_t c = n;
    while (c % 2 == 0 || c % 3 == 0 || c % 5 == 0 || c % 7 == 0 || c % 11 == 0 || c % 13 == 0 ||
           c % 17 == 0) {
        c++;
    }
    return c;
}

static int by_path(const void *a, const void *b)
{
    return strcmp(((const Node *)a)->path, ((const Node *)b)->path);
}

static uint32_t align4(uint32_t v)
{
    return (v + 3) & ~3u;
}

/* Index of the directory with this full path in the sorted array, or NONE. */
static uint32_t find_dir(const Node *dirs, uint32_t n, const char *path, size_t len)
{
    uint32_t lo = 0, hi = n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        const char *p = dirs[mid].path;
        int c = strncmp(p, path, len);
        if (c == 0 && p[len] != 0) {
            c = 1;
        }
        if (c == 0) {
            return mid;
        }
        if (c < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return NONE;
}

static char *full_path(const char *rel, size_t len)
{
    char *p = (char *)malloc(len + 2);
    if (p) {
        p[0] = '/';
        memcpy(p + 1, rel, len);
        p[len + 1] = 0;
    }
    return p;
}

static void set_name(Node *n)
{
    const char *slash = strrchr(n->path, '/');
    n->name_off = slash ? (uint32_t)(slash - n->path + 1) : 0;
    n->name_len = (uint32_t)strlen(n->path) - n->name_off;
}

static void free_nodes(Node *v, uint32_t n)
{
    for (uint32_t i = 0; v && i < n; i++) {
        free(v[i].path);
    }
    free(v);
}

void o2n_romfs_free(O2nRomfsImage *img)
{
    free(img->meta);
    free(img->files);
    memset(img, 0, sizeof(*img));
}

int o2n_romfs_build(const O2nRomfsEntry *entries, uint32_t count, O2nRomfsImage *img, char *err,
                    size_t errsz)
{
    memset(img, 0, sizeof(*img));
    /* Upper bounds: every file, and every path component of every entry. */
    uint32_t max_dirs = 1, nf = 0;
    for (uint32_t i = 0; i < count; i++) {
        const char *p = entries[i].path;
        size_t len = strlen(p);
        if (!len || p[0] == '/' || p[len - 1] == '/' || strstr(p, "//") || len + 1 > O2N_ROMFS_PATH_MAX) {
            o2n_snprintf(err, errsz, "bad RomFS path \"%s\"", p);
            return -1;
        }
        for (size_t k = 0; k < len; k++) {
            max_dirs += p[k] == '/';
        }
        max_dirs += entries[i].dir;
        nf += !entries[i].dir;
    }
    Node *dirs = (Node *)calloc(max_dirs, sizeof(Node));
    Node *files = (Node *)calloc(nf ? nf : 1, sizeof(Node));
    if (!dirs || !files) {
        free(dirs);
        free(files);
        o2n_snprintf(err, errsz, "out of memory for %u RomFS entries", count);
        return -1;
    }
    uint32_t nd = 0;
    int rc = -1;
    dirs[nd++].path = full_path("", 0);
    dirs[0].path[0] = 0;
    nf = 0;
    for (uint32_t i = 0; i < count; i++) {
        const char *p = entries[i].path;
        size_t len = strlen(p);
        for (size_t k = 0; k <= len; k++) {
            if ((k < len && p[k] == '/') || (k == len && entries[i].dir)) {
                dirs[nd++].path = full_path(p, k);
                if (!dirs[nd - 1].path) {
                    goto out;
                }
            }
        }
        if (!entries[i].dir) {
            files[nf].path = full_path(p, len);
            if (!files[nf].path) {
                goto out;
            }
            files[nf].src = i;
            files[nf].size = entries[i].size;
            nf++;
        }
    }
    /* Sort, then drop repeated directories. */
    qsort(dirs, nd, sizeof(Node), by_path);
    uint32_t u = 0;
    for (uint32_t i = 0; i < nd; i++) {
        if (u && strcmp(dirs[u - 1].path, dirs[i].path) == 0) {
            free(dirs[i].path);
            continue;
        }
        dirs[u++] = dirs[i];
    }
    nd = u;
    qsort(files, nf, sizeof(Node), by_path);
    for (uint32_t i = 1; i < nf; i++) {
        if (strcmp(files[i - 1].path, files[i].path) == 0) {
            o2n_snprintf(err, errsz, "RomFS path \"%s\" twice", files[i].path);
            goto out;
        }
    }
    for (uint32_t i = 0; i < nf; i++) {
        if (find_dir(dirs, nd, files[i].path, strlen(files[i].path)) != NONE) {
            o2n_snprintf(err, errsz, "RomFS path \"%s\" is a file and a directory", files[i].path);
            goto out;
        }
    }

    /* Names, parents, entry offsets, data offsets. */
    uint32_t dir_table = 0, file_table = 0;
    uint64_t part = 0;
    for (uint32_t i = 0; i < nd; i++) {
        Node *d = &dirs[i];
        set_name(d);
        d->child = d->sibling = d->file = NONE;
        d->parent = i == 0 ? 0 : find_dir(dirs, nd, d->path, d->name_off - 1);
        if (d->parent == NONE) {
            o2n_snprintf(err, errsz, "RomFS directory \"%s\" has no parent", d->path);
            goto out;
        }
        d->entry_offset = dir_table;
        dir_table += DIR_ENTRY + align4(d->name_len);
    }
    for (uint32_t i = 0; i < nf; i++) {
        Node *f = &files[i];
        set_name(f);
        f->sibling = NONE;
        f->parent = find_dir(dirs, nd, f->path, f->name_off - 1);
        if (f->parent == NONE) {
            o2n_snprintf(err, errsz, "RomFS file \"%s\" has no parent", f->path);
            goto out;
        }
        f->entry_offset = file_table;
        file_table += FILE_ENTRY + align4(f->name_len);
        part = (part + 15) & ~(uint64_t)15;
        f->data = part;
        part += f->size;
    }
    /* Children in path order: link from the back. */
    for (uint32_t i = nf; i-- > 0;) {
        files[i].sibling = dirs[files[i].parent].file;
        dirs[files[i].parent].file = i;
    }
    for (uint32_t i = nd; i-- > 1;) {
        dirs[i].sibling = dirs[dirs[i].parent].child;
        dirs[dirs[i].parent].child = i;
    }

    uint32_t dbk = o2n_romfs_buckets(nd), fbk = o2n_romfs_buckets(nf);
    uint64_t dir_hash_ofs = (O2N_ROMFS_PARTITION + part + 3) & ~(uint64_t)3;
    uint64_t meta_size = (uint64_t)dbk * 4 + dir_table + (uint64_t)fbk * 4 + file_table;
    if (meta_size > UINT32_MAX) {
        o2n_snprintf(err, errsz, "RomFS metadata too large");
        goto out;
    }
    img->meta = (uint8_t *)malloc(meta_size);
    img->files = (O2nRomfsFile *)calloc(nf ? nf : 1, sizeof(O2nRomfsFile));
    if (!img->meta || !img->files) {
        o2n_snprintf(err, errsz, "out of memory for RomFS metadata (%lu bytes)",
                     (unsigned long)meta_size);
        goto out;
    }
    uint8_t *dh = img->meta, *dt = dh + dbk * 4, *fh = dt + dir_table, *ft = fh + fbk * 4;
    memset(dh, 0xFF, dbk * 4);
    memset(fh, 0xFF, fbk * 4);
    memset(dt, 0, dir_table);
    memset(ft, 0, file_table);
    for (uint32_t i = 0; i < nf; i++) {
        const Node *f = &files[i];
        uint8_t *e = ft + f->entry_offset;
        uint32_t parent = dirs[f->parent].entry_offset;
        uint32_t b = o2n_romfs_hash(parent, f->path + f->name_off, f->name_len) % fbk;
        o2n_wr32(e, parent);
        o2n_wr32(e + 4, f->sibling == NONE ? O2N_ROMFS_EMPTY : files[f->sibling].entry_offset);
        o2n_wr64(e + 8, f->data);
        o2n_wr64(e + 16, f->size);
        o2n_wr32(e + 24, o2n_rd32(fh + b * 4));
        o2n_wr32(fh + b * 4, f->entry_offset);
        o2n_wr32(e + 28, f->name_len);
        memcpy(e + FILE_ENTRY, f->path + f->name_off, f->name_len);
        img->files[i].offset = O2N_ROMFS_PARTITION + f->data;
        img->files[i].size = f->size;
        img->files[i].entry = f->src;
    }
    for (uint32_t i = 0; i < nd; i++) {
        const Node *d = &dirs[i];
        uint8_t *e = dt + d->entry_offset;
        uint32_t parent = dirs[d->parent].entry_offset;
        uint32_t b = o2n_romfs_hash(parent, d->path + d->name_off, d->name_len) % dbk;
        o2n_wr32(e, parent);
        o2n_wr32(e + 4, d->sibling == NONE ? O2N_ROMFS_EMPTY : dirs[d->sibling].entry_offset);
        o2n_wr32(e + 8, d->child == NONE ? O2N_ROMFS_EMPTY : dirs[d->child].entry_offset);
        o2n_wr32(e + 12, d->file == NONE ? O2N_ROMFS_EMPTY : files[d->file].entry_offset);
        o2n_wr32(e + 16, o2n_rd32(dh + b * 4));
        o2n_wr32(dh + b * 4, d->entry_offset);
        o2n_wr32(e + 20, d->name_len);
        memcpy(e + DIR_ENTRY, d->path + d->name_off, d->name_len);
    }
    uint8_t *h = img->header;
    memset(h, 0, sizeof(img->header));
    o2n_wr64(h + 0x00, O2N_ROMFS_HEADER_SIZE);
    o2n_wr64(h + 0x08, dir_hash_ofs);
    o2n_wr64(h + 0x10, (uint64_t)dbk * 4);
    o2n_wr64(h + 0x18, dir_hash_ofs + dbk * 4);
    o2n_wr64(h + 0x20, dir_table);
    o2n_wr64(h + 0x28, dir_hash_ofs + dbk * 4 + dir_table);
    o2n_wr64(h + 0x30, (uint64_t)fbk * 4);
    o2n_wr64(h + 0x38, dir_hash_ofs + dbk * 4 + dir_table + fbk * 4);
    o2n_wr64(h + 0x40, file_table);
    o2n_wr64(h + 0x48, O2N_ROMFS_PARTITION);
    img->meta_offset = dir_hash_ofs;
    img->meta_size = (uint32_t)meta_size;
    img->file_count = nf;
    img->dir_count = nd;
    img->data_end = O2N_ROMFS_PARTITION + part;
    img->size = dir_hash_ofs + meta_size;
    rc = 0;
out:
    if (rc != 0) {
        if (!err[0]) {
            o2n_snprintf(err, errsz, "out of memory building the RomFS");
        }
        o2n_romfs_free(img);
    }
    free_nodes(dirs, nd);
    free_nodes(files, nf);
    return rc;
}

bool o2n_romfs_span(const O2nRomfsImage *img, uint64_t off, uint64_t len, O2nRomfsSpan *s)
{
    if (off >= img->size || len == 0) {
        return false;
    }
    o2n_memset(s, 0, sizeof(*s));
    uint64_t end;
    if (off < O2N_ROMFS_HEADER_SIZE) {
        s->kind = O2N_ROMFS_SPAN_MEM;
        s->mem = img->header + off;
        end = O2N_ROMFS_HEADER_SIZE;
    } else if (off < O2N_ROMFS_PARTITION) {
        s->kind = O2N_ROMFS_SPAN_ZERO;
        end = O2N_ROMFS_PARTITION;
    } else if (off < img->data_end) {
        /* The last file that starts at or before off. */
        uint32_t lo = 0, hi = img->file_count;
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2;
            if (img->files[mid].offset <= off) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        const O2nRomfsFile *f = lo ? &img->files[lo - 1] : NULL;
        if (f && off < f->offset + f->size) {
            s->kind = O2N_ROMFS_SPAN_FILE;
            s->file = lo - 1;
            s->file_off = off - f->offset;
            end = f->offset + f->size;
        } else {
            s->kind = O2N_ROMFS_SPAN_ZERO;
            end = lo < img->file_count ? img->files[lo].offset : img->data_end;
        }
    } else if (off < img->meta_offset) {
        s->kind = O2N_ROMFS_SPAN_ZERO;
        end = img->meta_offset;
    } else {
        s->kind = O2N_ROMFS_SPAN_MEM;
        s->mem = img->meta + (off - img->meta_offset);
        end = img->size;
    }
    s->len = end - off < len ? end - off : len;
    return true;
}

size_t o2n_romfs_parts_base(const char *name)
{
    size_t n = o2n_strlen(name), s = sizeof(O2N_ROMFS_PARTS_SUFFIX) - 1;
    return n > s && o2n_strcmp(name + n - s, O2N_ROMFS_PARTS_SUFFIX) == 0 ? n - s : 0;
}

int o2n_romfs_part_index(const char *name)
{
    int v = 0;
    size_t n = o2n_strlen(name);
    if (n == 0 || n > 2 || (n == 2 && name[0] == '0')) {
        return -1;
    }
    for (size_t i = 0; i < n; i++) {
        if (name[i] < '0' || name[i] > '9') {
            return -1;
        }
        v = v * 10 + (name[i] - '0');
    }
    return v < (int)O2N_ROMFS_PART_MAX ? v : -1;
}

bool o2n_romfs_part_at(const uint64_t *sizes, uint32_t n, uint64_t off, uint32_t *part,
                       uint64_t *in_part, uint64_t *left)
{
    for (uint32_t k = 0; k < n; k++) {
        if (off < sizes[k]) {
            *part = k;
            *in_part = off;
            *left = sizes[k] - off;
            return true;
        }
        off -= sizes[k];
    }
    return false;
}

uint64_t o2n_fnv64(uint64_t h, const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    for (size_t i = 0; i < n; i++) {
        h = (h ^ b[i]) * 0x100000001b3ull;
    }
    return h;
}

/* A path of a packed RomFS: relative, no empty, "." or ".." component. */
static bool pack_path_ok(const char *p, uint32_t n)
{
    if (n == 0 || n >= O2N_ROMFS_PATH_MAX) {
        return false;
    }
    uint32_t start = 0;
    for (uint32_t i = 0; i <= n; i++) {
        if (i < n && p[i] == 0) {
            return false;
        }
        if (i == n || p[i] == '/') {
            uint32_t len = i - start;
            if (len == 0 || (len == 1 && p[start] == '.') ||
                (len == 2 && p[start] == '.' && p[start + 1] == '.')) {
                return false;
            }
            start = i + 1;
        }
    }
    return true;
}

int o2n_romfs_pack_open(const uint8_t *d, size_t len, O2nRomfsPackIndex *ix, char *err,
                        size_t errsz)
{
    o2n_memset(ix, 0, sizeof(*ix));
    if (len < 0x18 || o2n_memcmp(d, O2N_ROMFS_PACK_MAGIC, 8) != 0) {
        o2n_snprintf(err, errsz, "not a packed RomFS index (magic)");
        return -1;
    }
    ix->count = o2n_rd32(d + 8);
    ix->parts = o2n_rd32(d + 12);
    ix->data_size = o2n_rd64(d + 16);
    if (ix->count > O2N_ROMFS_PACK_MAX_ENTRIES) {
        o2n_snprintf(err, errsz, "%u entries, more than %u", ix->count,
                     O2N_ROMFS_PACK_MAX_ENTRIES);
        return -1;
    }
    if (ix->parts == 0 || ix->parts > O2N_ROMFS_PART_MAX || len < 0x18 + 8ull * ix->parts) {
        o2n_snprintf(err, errsz, "%u data parts (1 to %u)", ix->parts, O2N_ROMFS_PART_MAX);
        return -1;
    }
    uint64_t sum = 0;
    for (uint32_t k = 0; k < ix->parts; k++) {
        ix->sizes[k] = o2n_rd64(d + 0x18 + 8 * k);
        if (ix->sizes[k] == 0 || ix->sizes[k] >= (1ull << 32) || sum + ix->sizes[k] < sum) {
            o2n_snprintf(err, errsz, "data part %u of 0x%lx bytes (1 byte to below 4 GiB)", k,
                         (unsigned long)ix->sizes[k]);
            return -1;
        }
        sum += ix->sizes[k];
    }
    if (sum != ix->data_size) {
        o2n_snprintf(err, errsz, "the data parts add up to 0x%lx bytes, the index says 0x%lx",
                     (unsigned long)sum, (unsigned long)ix->data_size);
        return -1;
    }
    ix->next = 0x18 + 8 * (size_t)ix->parts;
    return 0;
}

int o2n_romfs_pack_next(const uint8_t *d, size_t len, O2nRomfsPackIndex *ix,
                        O2nRomfsPackItem *it, char *err, size_t errsz)
{
    size_t at = (ix->next + 7) & ~(size_t)7;
    if (ix->taken == ix->count) {
        if (ix->next != len) {
            o2n_snprintf(err, errsz, "0x%lx bytes after the last of %u entries",
                         (unsigned long)(len - (ix->next < len ? ix->next : len)), ix->count);
            return -1;
        }
        return 0;
    }
    if (at > len || len - at < 20) {
        o2n_snprintf(err, errsz, "entry %u is cut short", ix->taken);
        return -1;
    }
    it->offset = o2n_rd64(d + at);
    it->size = o2n_rd64(d + at + 8);
    uint32_t flags = (uint32_t)d[at + 16] | (uint32_t)d[at + 17] << 8;
    it->path_len = (uint32_t)d[at + 18] | (uint32_t)d[at + 19] << 8;
    it->path = (const char *)d + at + 20;
    it->dir = (flags & O2N_ROMFS_PACK_DIR) != 0;
    if (len - at - 20 < it->path_len) {
        o2n_snprintf(err, errsz, "entry %u is cut short", ix->taken);
        return -1;
    }
    if (flags & ~O2N_ROMFS_PACK_DIR || !pack_path_ok(it->path, it->path_len)) {
        o2n_snprintf(err, errsz, "entry %u has a bad path or flags", ix->taken);
        return -1;
    }
    if (it->dir ? it->offset || it->size
                : it->offset > ix->data_size || it->size > ix->data_size - it->offset) {
        o2n_snprintf(err, errsz, "entry %u: 0x%lx bytes at 0x%lx lie outside the 0x%lx of data",
                     ix->taken, (unsigned long)it->size, (unsigned long)it->offset,
                     (unsigned long)ix->data_size);
        return -1;
    }
    ix->next = at + 20 + it->path_len;
    ix->taken++;
    return 1;
}

static int rovl_err(char *err, size_t errsz, const char *what, uint32_t i)
{
    if (i == UINT32_MAX) {
        o2n_snprintf(err, errsz, "%s", what);
    } else {
        o2n_snprintf(err, errsz, "%s (entry %u)", what, i);
    }
    return -1;
}

int o2n_rovl_parse(const uint8_t *d, size_t n, uint64_t pack_size, O2nRovlEntry *out,
                   uint32_t max, char *err, size_t errsz)
{
    if (n < O2N_ROVL_HEADER || o2n_memcmp(d, O2N_ROVL_MAGIC, 8) != 0) {
        return rovl_err(err, errsz, "not a RomFS overlay pack", UINT32_MAX);
    }
    uint32_t count = o2n_rd32(d + 8), esz = o2n_rd32(d + 12);
    if (esz != O2N_ROVL_ENTRY) {
        return rovl_err(err, errsz, "unknown entry size", UINT32_MAX);
    }
    if (count > max || count > O2N_ROVL_MAX) {
        return rovl_err(err, errsz, "too many entries", UINT32_MAX);
    }
    uint64_t table_end = O2N_ROVL_HEADER + (uint64_t)count * O2N_ROVL_ENTRY;
    if (table_end > n || table_end > pack_size) {
        return rovl_err(err, errsz, "the entry table is cut short", UINT32_MAX);
    }
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *e = d + O2N_ROVL_HEADER + (size_t)i * O2N_ROVL_ENTRY;
        O2nRovlEntry *o = &out[i];
        size_t pl = 0;
        while (pl < O2N_ROVL_PATH && e[pl]) {
            pl++;
        }
        if (pl == 0 || pl == O2N_ROVL_PATH || e[0] == '/') {
            return rovl_err(err, errsz, "bad path", i);
        }
        o2n_memset(o->path, 0, sizeof(o->path));
        o2n_memcpy(o->path, e, pl);
        o->file_size = o2n_rd64(e + 0x100);
        o->offset = o2n_rd64(e + 0x108);
        o->length = o2n_rd64(e + 0x110);
        o->data = o2n_rd64(e + 0x118);
        o->check = o2n_rd64(e + 0x120);
        if (!o->length || o->offset > o->file_size || o->length > o->file_size - o->offset) {
            return rovl_err(err, errsz, "a range outside its file", i);
        }
        if (o->data < table_end || o->data > pack_size || o->length > pack_size - o->data) {
            return rovl_err(err, errsz, "a range's bytes outside the pack", i);
        }
        if (i) {
            int c = o2n_strcmp(out[i - 1].path, o->path);
            if (c > 0 || (c == 0 && out[i - 1].offset + out[i - 1].length > o->offset)) {
                return rovl_err(err, errsz, "entries not sorted, or ranges overlapping", i);
            }
        }
    }
    return (int)count;
}

uint64_t o2n_rovl_piece(const O2nRovl *ov, uint32_t n, uint32_t entry, uint64_t off, uint64_t len,
                        uint64_t *pack, uint32_t *index)
{
    *pack = UINT64_MAX;
    *index = UINT32_MAX;
    for (uint32_t i = 0; i < n; i++) {
        const O2nRovl *r = &ov[i];
        if (r->entry < entry || (r->entry == entry && r->offset + r->length <= off)) {
            continue;
        }
        if (r->entry > entry || r->offset >= off + len) {
            break; /* the rest of the read is the file's own */
        }
        if (r->offset > off) {
            return r->offset - off;
        }
        uint64_t in = off - r->offset, left = r->length - in;
        *pack = r->data + in;
        *index = i;
        return left < len ? left : len;
    }
    return len;
}
