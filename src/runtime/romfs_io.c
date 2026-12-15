/* RomFS reads on game threads (GAME_THREAD_OBJS: -mgeneral-regs-only, no
   libnx or libc state). See o2n/romfs_io.h. */

#include <switch/arm/counter.h>
#include <switch/arm/tls.h>
#include <switch/kernel/svc.h>
#include <switch/types.h>

#include "o2n/ipc.h"
#include "o2n/log.h"
#include "o2n/romfs_io.h"
#include "o2n/spin.h"
#include "o2n/util.h"

#define MAGIC_SFCI 0x49434653u
#define IPC_BUFFER 0x100
#define FS_PATH_BUF 0x301 /* FS_MAX_PATH: the path buffer IFileSystem takes */

/* Unusual reads logged, each kind up to this many times. */
#define ODD_LOGS 8

static const O2nRomfsImage *g_img;
static const O2nRomfsHandle *g_handles;
static const char *const *g_names;
static O2nRomfsFileStat *g_fstat;
static uint32_t g_short_logged, g_pad_logged, g_end_logged, g_touched;
static uint64_t g_reads, g_bytes;
static uint64_t g_read_ticks, g_read_max; /* time in reads; the longest since asked */
/* The overlay pack (o2n/romfs.h): its ranges, its file object, which ranges
   were read already (each one's first read is logged), bytes served. */
static const O2nRovl *g_ovl;
static uint32_t g_novl;
static O2nRomfsHandle g_ovl_pack;
static uint8_t g_ovl_seen[O2N_ROVL_MAX];
static uint64_t g_ovl_bytes;
/* Files opened when first read (o2n_romfs_io_set_lazy): their state, the SD
   card's IFileSystem object and the romfs folder; under g_lazy_lock, which
   entry each open slot holds (-1: free), where the sweep for one to close
   goes on, and the opens and closes so far. */
static O2nRomfsLazy *g_lazy;
static uint32_t g_fs_session, g_fs_object;
static const char *g_root;
static O2nSpin g_lazy_lock = O2N_SPIN_INIT;
static int32_t g_slot[O2N_ROMFS_LAZY_OPEN];
static uint32_t g_hand, g_lazy_opens, g_lazy_closes, g_open_failed;

/* Recent reads, a ring indexed by a running count; seq is the count + 1 of
   the read an entry holds, written last, so a reader can skip an entry
   that is being rewritten. */
typedef struct {
    uint64_t addr, off;
    uint32_t size, seq;
} Recent;
static Recent g_recent[O2N_ROMFS_RECENT];
static const char *name_of(uint32_t entry);
static uint32_t g_recent_next;

static void note_recent(uint64_t off, uint64_t addr, uint64_t size)
{
    uint32_t n = __atomic_fetch_add(&g_recent_next, 1, __ATOMIC_RELAXED);
    Recent *r = &g_recent[n % O2N_ROMFS_RECENT];
    __atomic_store_n(&r->seq, 0, __ATOMIC_RELAXED);
    r->addr = addr;
    r->off = off;
    r->size = size > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)size;
    __atomic_store_n(&r->seq, n + 1, __ATOMIC_RELEASE);
}

static void log_one_recent(const O2nRomfsImage *img, const char *why, uint32_t ago,
                           const Recent *r)
{
    O2nRomfsSpan s;
    if (o2n_romfs_span(img, r->off, r->size ? r->size : 1, &s) && s.kind == O2N_ROMFS_SPAN_FILE) {
        O2N_INFO("romfs: %s read %u reads ago: 0x%x bytes of %s at +0x%lx into 0x%lx..0x%lx",
                 why, ago, r->size, name_of(img->files[s.file].entry), (unsigned long)s.file_off,
                 (unsigned long)r->addr, (unsigned long)(r->addr + r->size));
    } else {
        O2N_INFO("romfs: %s read %u reads ago: 0x%x bytes at image 0x%lx (not file data) into "
                 "0x%lx..0x%lx",
                 why, ago, r->size, (unsigned long)r->off, (unsigned long)r->addr,
                 (unsigned long)(r->addr + r->size));
    }
}

void o2n_romfs_io_log_recent(uint64_t lo, uint64_t hi, uint32_t max, uint32_t latest)
{
    const O2nRomfsImage *img = __atomic_load_n(&g_img, __ATOMIC_ACQUIRE);
    if (!img) {
        return;
    }
    uint32_t next = __atomic_load_n(&g_recent_next, __ATOMIC_ACQUIRE);
    uint32_t have = next < O2N_ROMFS_RECENT ? next : O2N_ROMFS_RECENT;
    uint32_t shown = 0;
    for (uint32_t ago = 1; ago <= have && shown < max; ago++) {
        uint32_t n = next - ago;
        Recent r = g_recent[n % O2N_ROMFS_RECENT];
        if (__atomic_load_n(&g_recent[n % O2N_ROMFS_RECENT].seq, __ATOMIC_ACQUIRE) != n + 1 ||
            r.seq != n + 1) {
            continue;
        }
        if (r.addr < hi && r.addr + r.size > lo) {
            log_one_recent(img, "nearby", ago, &r);
            shown++;
        }
    }
    O2N_INFO("romfs: %u of the last %u reads wrote into 0x%lx..0x%lx", shown, have,
             (unsigned long)lo, (unsigned long)hi);
    for (uint32_t ago = 1; ago <= have && ago <= latest; ago++) {
        uint32_t n = next - ago;
        Recent r = g_recent[n % O2N_ROMFS_RECENT];
        if (r.seq == n + 1) {
            log_one_recent(img, "latest", ago, &r);
        }
    }
}

void o2n_romfs_io_stats(uint64_t *reads, uint64_t *bytes)
{
    *reads = __atomic_load_n(&g_reads, __ATOMIC_RELAXED);
    *bytes = __atomic_load_n(&g_bytes, __ATOMIC_RELAXED);
}

uint64_t o2n_romfs_io_ticks(void)
{
    return __atomic_load_n(&g_read_ticks, __ATOMIC_RELAXED);
}

uint64_t o2n_romfs_io_take_max(void)
{
    return __atomic_exchange_n(&g_read_max, 0, __ATOMIC_RELAXED);
}

void o2n_romfs_io_files(uint32_t *read, uint32_t *total)
{
    const O2nRomfsImage *img = __atomic_load_n(&g_img, __ATOMIC_ACQUIRE);
    *read = __atomic_load_n(&g_touched, __ATOMIC_RELAXED);
    *total = img ? img->file_count : 0;
}

void o2n_romfs_io_set(const O2nRomfsImage *img, const O2nRomfsHandle *handles,
                      const char *const *names, O2nRomfsFileStat *stats)
{
    g_handles = handles;
    g_names = names;
    g_fstat = stats;
    __atomic_store_n(&g_img, img, __ATOMIC_RELEASE);
}

static const char *name_of(uint32_t entry)
{
    return g_names && g_names[entry] ? g_names[entry] : "?";
}

void o2n_romfs_io_set_lazy(O2nRomfsLazy *lazy, uint32_t session, uint32_t fs_object,
                           const char *root)
{
    for (uint32_t k = 0; k < O2N_ROMFS_LAZY_OPEN; k++) {
        g_slot[k] = -1;
    }
    g_hand = 0;
    g_fs_session = session;
    g_fs_object = fs_object;
    g_root = root;
    g_lazy = lazy;
}

void o2n_romfs_io_set_overlay(const O2nRovl *ov, uint32_t n, const O2nRomfsHandle *pack)
{
    g_ovl_pack = *pack;
    g_novl = n < O2N_ROVL_MAX ? n : O2N_ROVL_MAX;
    __atomic_store_n(&g_ovl, ov, __ATOMIC_RELEASE);
}

/* The file whose data ends at or before off, nearest to it (for a padding
   read: the file the padding follows), or -1. files[] is sorted by offset. */
static int64_t file_before(const O2nRomfsImage *img, uint64_t off)
{
    uint32_t lo = 0, hi = img->file_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (img->files[mid].offset < off) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo ? (int64_t)img->files[lo - 1].entry : -1;
}

/* Counts one read of a file's data, and logs the file's first read. */
static void count_file(const O2nRomfsImage *img, const O2nRomfsSpan *s, bool new_read)
{
    if (!g_fstat) {
        return;
    }
    uint32_t e = img->files[s->file].entry;
    O2nRomfsFileStat *st = &g_fstat[e];
    if (new_read) {
        __atomic_add_fetch(&st->reads, 1, __ATOMIC_RELAXED);
    }
    __atomic_add_fetch(&st->bytes, s->len, __ATOMIC_RELAXED);
    if (__atomic_exchange_n(&st->seen, 1, __ATOMIC_RELAXED) == 0) {
        uint32_t n = __atomic_add_fetch(&g_touched, 1, __ATOMIC_RELAXED);
        O2N_INFO("romfs: first read of %s: 0x%lx bytes at +0x%lx of 0x%lx (file %u of %u "
                 "read)",
                 name_of(e), (unsigned long)s->len, (unsigned long)s->file_off,
                 (unsigned long)img->files[s->file].size, n, img->file_count);
    }
}

void o2n_romfs_io_report(void)
{
    const O2nRomfsImage *img = __atomic_load_n(&g_img, __ATOMIC_ACQUIRE);
    if (!img || !g_fstat) {
        return;
    }
    O2N_INFO("romfs: %u of %u files read so far:", __atomic_load_n(&g_touched, __ATOMIC_RELAXED),
             img->file_count);
    if (g_lazy) {
        O2N_INFO("romfs: %u files opened at a read so far, %u closed for others, %u opens failed",
                 __atomic_load_n(&g_lazy_opens, __ATOMIC_RELAXED),
                 __atomic_load_n(&g_lazy_closes, __ATOMIC_RELAXED),
                 __atomic_load_n(&g_open_failed, __ATOMIC_RELAXED));
    }
    if (g_novl) {
        O2N_INFO("romfs: %lu KiB served from %s so far",
                 (unsigned long)(__atomic_load_n(&g_ovl_bytes, __ATOMIC_RELAXED) >> 10),
                 O2N_ROVL_NAME);
    }
    for (uint32_t i = 0; i < img->file_count; i++) {
        uint32_t e = img->files[i].entry;
        uint64_t n = __atomic_load_n(&g_fstat[e].reads, __ATOMIC_RELAXED);
        if (n) {
            O2N_INFO("romfs:   %s: %lu reads, %lu KiB of %lu KiB", name_of(e), (unsigned long)n,
                     (unsigned long)(__atomic_load_n(&g_fstat[e].bytes, __ATOMIC_RELAXED) >> 10),
                     (unsigned long)(img->files[i].size >> 10));
        }
    }
}

/* The request libnx's fsFileRead sends: IFile command 0 with (u32 option,
   u32 pad, s64 offset, s64 size) and one receive buffer (map alias,
   non-secure allowed), on the domain object if there is one. It is built in
   the thread's message buffer; the caller has read what it needs from it. */
uint32_t o2n_romfs_file_read(const O2nRomfsHandle *h, uint64_t off, uint64_t addr, uint64_t size,
                             uint64_t *got)
{
    uint8_t *m = (uint8_t *)armGetTls();
    bool domain = h->object != 0;
    o2n_memset(m, 0, IPC_BUFFER);
    o2n_wr32(m, 4u | (1u << 24)); /* Request, one receive buffer */
    /* Data words: 16 bytes of alignment slack, the domain header, the CMIF
       header and 24 bytes of arguments. */
    o2n_wr32(m + 4, domain ? 18 : 14);
    o2n_wr32(m + 8, (uint32_t)size);
    o2n_wr32(m + 12, (uint32_t)addr);
    o2n_wr32(m + 16, 1u | (uint32_t)(((addr >> 36) & 0x3FFFFF) << 2) |
                         (uint32_t)(((size >> 32) & 0xF) << 24) |
                         (uint32_t)(((addr >> 32) & 0xF) << 28));
    uint8_t *p = m + 32; /* the data words start at 20; 16-byte aligned */
    if (domain) {
        p[0] = 1;  /* SendMessage */
        p[2] = 40; /* CMIF header and arguments */
        o2n_wr32(p + 4, h->object);
        p += 16;
    }
    o2n_wr32(p, MAGIC_SFCI);
    o2n_wr32(p + 8, 0); /* Read */
    o2n_wr64(p + 24, off);
    o2n_wr64(p + 32, size);
    uint32_t rc = svcSendSyncRequest(h->session);
    if (rc) {
        return rc;
    }
    O2nIpcMsg r;
    if (o2n_ipc_parse(m, IPC_BUFFER, O2N_IPC_RESPONSE_CMIF, &r) != 0 || !r.cmif) {
        return O2N_FS_RC_OUT_OF_RANGE;
    }
    if (r.result) {
        return r.result;
    }
    *got = r.payload && r.payload_size >= 8 ? o2n_rd64(r.payload) : 0;
    return 0;
}

/* One read of a file's data, within one part for a file in parts (the
   caller reads on from where it ends). */
static uint32_t file_read(const O2nRomfsHandle *h, uint64_t off, uint64_t addr, uint64_t size,
                          uint64_t *got)
{
    off += h->base;
    if (!h->nparts) {
        return o2n_romfs_file_read(h, off, addr, size, got);
    }
    uint32_t k;
    uint64_t in, left;
    if (!o2n_romfs_part_at(h->part_sizes, h->nparts, off, &k, &in, &left)) {
        *got = 0;
        return 0;
    }
    return o2n_romfs_file_read(&h->parts[k], in, addr, size < left ? size : left, got);
}

/* The request libnx's fsFsOpenFile sends: IFileSystem command 8 with (u32
   mode) and the path in one pointer (X) buffer of FS_MAX_PATH bytes, on the
   SD card's domain object. The new file object's ID into *obj. Built in the
   thread's message buffer, like o2n_romfs_file_read. */
static uint32_t raw_open(const char *path, uint32_t *obj)
{
    uint8_t *m = (uint8_t *)armGetTls();
    uint64_t a = (uint64_t)(uintptr_t)path;
    o2n_memset(m, 0, IPC_BUFFER);
    o2n_wr32(m, 4u | (1u << 16)); /* Request, one pointer (X) buffer */
    /* Data words: 16 bytes of alignment slack, the domain header, the CMIF
       header and 4 bytes of arguments. */
    o2n_wr32(m + 4, 13);
    /* The X descriptor: index 0, address bits 36..41 and 32..35, size. */
    o2n_wr32(m + 8, (uint32_t)(((a >> 36) & 0x3F) << 6) | (uint32_t)(((a >> 32) & 0xF) << 12) |
                        ((uint32_t)FS_PATH_BUF << 16));
    o2n_wr32(m + 12, (uint32_t)a);
    uint8_t *p = m + 16; /* the data words start at 16: aligned */
    p[0] = 1;            /* SendMessage */
    p[2] = 20;           /* CMIF header and arguments */
    o2n_wr32(p + 4, g_fs_object);
    p += 16;
    o2n_wr32(p, MAGIC_SFCI);
    o2n_wr32(p + 8, 8);  /* OpenFile */
    o2n_wr32(p + 16, 1); /* FsOpenMode_Read */
    uint32_t rc = svcSendSyncRequest(g_fs_session);
    if (rc) {
        return rc;
    }
    O2nIpcMsg r;
    if (o2n_ipc_parse(m, IPC_BUFFER, O2N_IPC_RESPONSE_CMIF, &r) != 0 || !r.cmif) {
        return O2N_FS_RC_OUT_OF_RANGE;
    }
    if (r.result) {
        return r.result;
    }
    /* The object's ID follows the (empty) reply data. */
    *obj = r.domain && r.num_out_objects >= 1 && r.payload && r.payload_size >= 4
               ? o2n_rd32(r.payload)
               : 0;
    return *obj ? 0 : O2N_FS_RC_OUT_OF_RANGE;
}

/* A domain Close of object on the SD card's session (the domain header
   only, as libnx's cmifMakeCloseRequest); its reply is not read. */
static void raw_close(uint32_t object)
{
    uint8_t *m = (uint8_t *)armGetTls();
    o2n_memset(m, 0, IPC_BUFFER);
    o2n_wr32(m, 4u);    /* Request */
    o2n_wr32(m + 4, 8); /* 16 bytes of alignment slack and the domain header */
    uint8_t *p = m + 16;
    p[0] = 2; /* Close */
    o2n_wr32(p + 4, object);
    svcSendSyncRequest(g_fs_session);
}

/* root/name of file entry into buf (FS_PATH_BUF bytes, zero-filled after
   the path); false without a name or when it is too long. */
static bool lazy_path(uint32_t entry, char *buf)
{
    const char *parts[3] = {g_root, "/", g_names ? g_names[entry] : NULL};
    o2n_memset(buf, 0, FS_PATH_BUF);
    size_t n = 0;
    for (int i = 0; i < 3; i++) {
        if (!parts[i]) {
            return false;
        }
        for (const char *s = parts[i]; *s; s++) {
            if (n + 1 >= FS_PATH_BUF) {
                return false;
            }
            buf[n++] = *s;
        }
    }
    return true;
}

/* A free slot for one more file opened when first read; when all are
   taken, closes the least recently read one no read uses now (a clock
   sweep: a file read since the hand last passed it gets another round).
   -1 if each is in use. Under g_lazy_lock. */
static int lazy_slot(void)
{
    for (uint32_t k = 0; k < O2N_ROMFS_LAZY_OPEN; k++) {
        if (g_slot[k] < 0) {
            return (int)k;
        }
    }
    for (uint32_t n = 0; n < 3 * O2N_ROMFS_LAZY_OPEN; n++) {
        uint32_t k = g_hand;
        g_hand = (g_hand + 1) % O2N_ROMFS_LAZY_OPEN;
        O2nRomfsLazy *z = &g_lazy[g_slot[k]];
        if (__atomic_exchange_n(&z->used, 0, __ATOMIC_RELAXED) ||
            __atomic_load_n(&z->refs, __ATOMIC_SEQ_CST)) {
            continue;
        }
        /* Taken away first, then checked again: a read takes its reference
           before it loads the object, so one that got the object before it
           went still holds a reference here, and gets it back. */
        uint32_t obj = __atomic_exchange_n(&z->object, 0, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&z->refs, __ATOMIC_SEQ_CST)) {
            __atomic_store_n(&z->object, obj, __ATOMIC_SEQ_CST);
            continue;
        }
        raw_close(obj);
        g_lazy_closes++;
        g_slot[k] = -1;
        return (int)k;
    }
    return -1;
}

/* Opens file entry (one opened when first read) unless another read did
   meanwhile; its object into *obj. */
static uint32_t lazy_open(uint32_t entry, O2nRomfsLazy *z, uint32_t *obj)
{
    char path[FS_PATH_BUF];
    uint32_t rc = lazy_path(entry, path) ? 0 : O2N_FS_RC_OUT_OF_RANGE;
    if (rc == 0) {
        o2n_spin_lock(&g_lazy_lock);
        *obj = __atomic_load_n(&z->object, __ATOMIC_SEQ_CST);
        if (!*obj) {
            int k = lazy_slot();
            rc = k < 0 ? O2N_FS_RC_OUT_OF_RANGE : raw_open(path, obj);
            if (rc == 0) {
                __atomic_store_n(&z->object, *obj, __ATOMIC_SEQ_CST);
                g_slot[k] = (int32_t)entry;
                g_lazy_opens++;
            }
        }
        o2n_spin_unlock(&g_lazy_lock);
    }
    if (rc && __atomic_fetch_add(&g_open_failed, 1, __ATOMIC_RELAXED) < ODD_LOGS) {
        O2N_ERR("romfs: opening %s at its read: 0x%x (%u files opened so, %u closed for others)",
                name_of(entry), rc, __atomic_load_n(&g_lazy_opens, __ATOMIC_RELAXED),
                __atomic_load_n(&g_lazy_closes, __ATOMIC_RELAXED));
    }
    return rc;
}

void o2n_romfs_io_lazy_close(uint32_t entry)
{
    if (!g_lazy || !g_lazy[entry].lazy) {
        return;
    }
    o2n_spin_lock(&g_lazy_lock);
    uint32_t obj = __atomic_exchange_n(&g_lazy[entry].object, 0, __ATOMIC_SEQ_CST);
    if (obj) {
        raw_close(obj);
        g_lazy_closes++;
        for (uint32_t k = 0; k < O2N_ROMFS_LAZY_OPEN; k++) {
            if (g_slot[k] == (int32_t)entry) {
                g_slot[k] = -1;
            }
        }
    }
    o2n_spin_unlock(&g_lazy_lock);
}

void o2n_romfs_io_lazy_counts(uint32_t *opens, uint32_t *closes)
{
    *opens = __atomic_load_n(&g_lazy_opens, __ATOMIC_RELAXED);
    *closes = __atomic_load_n(&g_lazy_closes, __ATOMIC_RELAXED);
}

/* The handle to read file entry with when it is opened when first read: one
   holding its object, which stays open until the reference taken here is
   given back (lazy_give). */
static uint32_t lazy_take(uint32_t entry, O2nRomfsLazy *z, O2nRomfsHandle *h)
{
    __atomic_add_fetch(&z->refs, 1, __ATOMIC_SEQ_CST);
    uint32_t obj = __atomic_load_n(&z->object, __ATOMIC_SEQ_CST);
    uint32_t rc = obj ? 0 : lazy_open(entry, z, &obj);
    if (rc) {
        __atomic_sub_fetch(&z->refs, 1, __ATOMIC_SEQ_CST);
        return rc;
    }
    __atomic_store_n(&z->used, 1, __ATOMIC_RELAXED);
    o2n_memset(h, 0, sizeof(*h));
    h->session = g_fs_session;
    h->object = obj;
    return 0;
}

static void lazy_give(O2nRomfsLazy *z)
{
    __atomic_sub_fetch(&z->refs, 1, __ATOMIC_SEQ_CST);
}

/* [off, off + size) of file entry's own data into addr, with handle h. */
static uint32_t read_with(const O2nRomfsHandle *h, uint32_t entry, uint64_t off, uint64_t addr,
                          uint64_t size)
{
    uint64_t done = 0;
    while (done < size) {
        uint64_t got = 0;
        uint32_t rc = file_read(h, off + done, addr + done, size - done, &got);
        if (rc) {
            O2N_ERR("romfs: IFile Read of file %u at 0x%lx (0x%lx bytes): 0x%x", entry,
                    (unsigned long)(off + done), (unsigned long)(size - done), rc);
            return rc;
        }
        if (got == 0) {
            if (!__atomic_exchange_n(&g_short_logged, 1, __ATOMIC_RELAXED)) {
                O2N_ERR("romfs: file %u ended at 0x%lx, before its size at boot", entry,
                        (unsigned long)(off + done));
            }
            return O2N_FS_RC_OUT_OF_RANGE;
        }
        done += got;
    }
    return 0;
}

/* [off, off + size) of file entry's own data into addr. */
static uint32_t own_read(uint32_t entry, uint64_t off, uint64_t addr, uint64_t size)
{
    O2nRomfsLazy *z = g_lazy && g_lazy[entry].lazy ? &g_lazy[entry] : NULL;
    if (!z) {
        return read_with(&g_handles[entry], entry, off, addr, size);
    }
    O2nRomfsHandle h;
    uint32_t rc = lazy_take(entry, z, &h);
    if (rc == 0) {
        rc = read_with(&h, entry, off, addr, size);
        lazy_give(z);
    }
    return rc;
}

/* size bytes of the overlay pack at pack into addr: range k of file entry,
   file offset off. */
static uint32_t pack_read(uint32_t entry, uint32_t k, uint64_t off, uint64_t pack, uint64_t addr,
                          uint64_t size)
{
    if (k < O2N_ROVL_MAX && !__atomic_exchange_n(&g_ovl_seen[k], 1, __ATOMIC_RELAXED)) {
        O2N_INFO("romfs: %s: first read of overlay range %u (at +0x%lx), served from %s",
                 name_of(entry), k, (unsigned long)off, O2N_ROVL_NAME);
    }
    uint64_t done = 0;
    while (done < size) {
        uint64_t got = 0;
        uint32_t rc = o2n_romfs_file_read(&g_ovl_pack, pack + done, addr + done, size - done, &got);
        if (rc || got == 0) {
            O2N_ERR("romfs: %s read at 0x%lx (0x%lx bytes, for %s): 0x%x, %lu bytes",
                    O2N_ROVL_NAME, (unsigned long)(pack + done), (unsigned long)(size - done),
                    name_of(entry), rc, (unsigned long)got);
            return rc ? rc : O2N_FS_RC_OUT_OF_RANGE;
        }
        done += got;
    }
    __atomic_add_fetch(&g_ovl_bytes, size, __ATOMIC_RELAXED);
    return 0;
}

uint32_t o2n_romfs_io_read_file(uint32_t entry, uint64_t off, uint64_t addr, uint64_t size)
{
    return g_handles ? own_read(entry, off, addr, size) : O2N_FS_RC_OUT_OF_RANGE;
}

uint32_t o2n_romfs_io_read(uint64_t off, uint64_t addr, uint64_t size)
{
    const O2nRomfsImage *img = __atomic_load_n(&g_img, __ATOMIC_ACQUIRE);
    if (!img) {
        return O2N_FS_RC_OUT_OF_RANGE;
    }
    const uint64_t asked = size, start = off;
    const uint64_t t0 = armGetSystemTick();
    int64_t last_entry = -1;
    note_recent(off, addr, size);
    while (size) {
        O2nRomfsSpan s;
        if (!o2n_romfs_span(img, off, size, &s)) {
            if (__atomic_fetch_add(&g_end_logged, 1, __ATOMIC_RELAXED) < ODD_LOGS) {
                O2N_ERR("romfs: a read of [0x%lx, +0x%lx) runs past the image end (0x%lx)",
                        (unsigned long)start, (unsigned long)asked, (unsigned long)img->size);
            }
            return O2N_FS_RC_OUT_OF_RANGE;
        }
        if (s.kind == O2N_ROMFS_SPAN_MEM) {
            o2n_memcpy((void *)(uintptr_t)addr, s.mem, s.len);
        } else if (s.kind == O2N_ROMFS_SPAN_ZERO) {
            o2n_memset((void *)(uintptr_t)addr, 0, s.len);
            /* The game's RomFS reader reads a file's exact range; padding
               in a read means an offset the image does not have. */
            if (off >= O2N_ROMFS_PARTITION &&
                __atomic_fetch_add(&g_pad_logged, 1, __ATOMIC_RELAXED) < ODD_LOGS) {
                int64_t e = file_before(img, off);
                O2N_INFO("romfs: a read of [0x%lx, +0x%lx) covers 0x%lx padding bytes at 0x%lx "
                         "(after %s)",
                         (unsigned long)start, (unsigned long)asked, (unsigned long)s.len,
                         (unsigned long)off, e >= 0 ? name_of((uint32_t)e) : "the header");
            }
        } else {
            uint32_t e = img->files[s.file].entry;
            count_file(img, &s, last_entry != (int64_t)e);
            last_entry = e;
            const O2nRovl *ov = __atomic_load_n(&g_ovl, __ATOMIC_ACQUIRE);
            uint64_t done = 0;
            while (done < s.len) {
                uint64_t pack = UINT64_MAX, n = s.len - done;
                uint32_t k = UINT32_MAX;
                if (ov) {
                    n = o2n_rovl_piece(ov, g_novl, e, s.file_off + done, n, &pack, &k);
                }
                uint32_t rc = pack == UINT64_MAX
                                  ? own_read(e, s.file_off + done, addr + done, n)
                                  : pack_read(e, k, s.file_off + done, pack, addr + done, n);
                if (rc) {
                    return rc;
                }
                done += n;
            }
        }
        off += s.len;
        addr += s.len;
        size -= s.len;
    }
    uint64_t dt = armGetSystemTick() - t0;
    __atomic_add_fetch(&g_read_ticks, dt, __ATOMIC_RELAXED);
    uint64_t m = __atomic_load_n(&g_read_max, __ATOMIC_RELAXED);
    while (dt > m &&
           !__atomic_compare_exchange_n(&g_read_max, &m, dt, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
    __atomic_add_fetch(&g_reads, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_bytes, asked, __ATOMIC_RELAXED);
    return 0;
}
