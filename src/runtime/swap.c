/* Swap of the lazy heap: compressed in memory, then on the SD card. See
   o2n/swap.h. Runtime threads. */

#include <switch.h>

#include <stdlib.h>
#include <string.h>

#include "o2n/codec.h"
#include "o2n/commit.h"
#include "o2n/commit_boot.h"
#include "o2n/gate.h"
#include "o2n/log.h"
#include "o2n/reclaim.h"
#include "o2n/swap.h"
#include "o2n/util.h"

/* Chunks go out while less than SWAP_LOW is free, or a game thread waits
   for memory, until SWAP_HIGH is free. The NVN service keeps 128 MiB for
   the game's heap when it maps GPU memory, and the reclaim starts below
   512 MiB: this sits between the two. */
#define SWAP_LOW (256ull << 20)
#define SWAP_HIGH (320ull << 20)
/* Chunks taken out in one pause, and moved on to the file at once. */
#define SWAP_BATCH 32u
/* Failures logged one by one; later ones are only counted. */
#define SWAP_LOG_FAILS 8u
/* Requests of o2n_commit_range's callers, at once. */
#define SWAP_REQS 16u
/* A caller of o2n_commit_range waits up to SWAP_WAIT_NS per WaitForAddress
   (woken immediately by done_ring), and gives up after SWAP_GIVE_UP_STEPS
   (30 s, as the exception entry does). */
#define SWAP_WAIT_NS 1000000ull
#define SWAP_GIVE_UP_STEPS 30000u
/* o2n_commit_range's callers wait for memory up to 30 s with a swap
   (O2nCommit oom_tries, 5 ms each). */
#define SWAP_OOM_TRIES 6000u
#define SWAP_IDLE_NS (20ull * 1000000ull)
/* The compressor keeps an 8 KiB table on the stack. */
#define SWAP_STACK 0x10000
/* Above the game's threads (28 and lower in priority, its main thread 44),
   below the graphics service (26); on any of the application's cores. */
#define SWAP_PRIORITY 27
#define SWAP_CORES 0x7
/* Compressed chunks are kept in pages of this size (the kernel's step for
   svcMapPhysicalMemory), and placed in the file likewise. */
#define PAGE 0x1000u
/* Once past the compressed memory's cap (ram_cap), compressed chunks go on
   to the file until this much below it. */
#define Z_SLACK (64ull << 20)
/* Compressed copies in memory of clean (already mapped) chunks are kept up
   to this cap (clamped to ram_cap / 4), then the oldest are forgotten down
   by Z_CLEAN_SLACK so clean duplicates do not shrink the active heap. */
#define Z_CLEAN_CAP (128ull << 20)
#define Z_CLEAN_SLACK (32ull << 20)
/* The file thread writes at most this much at once, and before each piece
   waits up to WRITE_YIELD_NS while the swap thread reads the file or a
   game thread waits for a chunk: those reads do not queue behind a long
   write on the SD card. Not while compressed chunks are far past ram_cap,
   or the swap thread asked for room. */
#define WRITE_PIECE (256u << 10)
#define WRITE_YIELD_NS (20ull * 1000000ull)
/* Places of chunks no longer swapped or dirtied since read-back are looked
   for at most this often while chunks go out. */
#define COLLECT_NS 250000000ull
/* Chunks that did not compress are tried again after this long (one run
   tried 115034 times, 7 GiB, while the game loaded). */
#define PACKED_NS (30ull * 1000000000ull)
#define NONE UINT32_MAX
#define RC_TIMED_OUT 0xea01u /* KERNELRESULT(TimedOut) */
/* Chunks read back at once: the one asked for and those after it in memory
   that went out with it (the game reads on where it read). A fault that
   goes on where a stream of faults left off doubles its stream's window up
   to SWAP_AHEAD (Mewgenics' loaders copy out of whole files read into
   memory, which the swap took out meanwhile); a run read from the file
   stops at SWAP_AHEAD_FILE chunks, one read of the card. */
#define SWAP_AHEAD 32u
#define SWAP_AHEAD_FILE 8u
/* Streams of faults followed at once (Mewgenics loads on four threads). */
#define SWAP_STREAMS 8u

/* Pages in the compressed range or in the file. */
typedef struct {
    uint64_t *used; /* one bit per page */
    uint32_t n, hint, nfree;
} Runs;

static struct {
    bool on;     /* the thread runs: chunks come back */
    bool sd_off; /* a write failed: nothing more goes to the file */
    bool going;  /* between SWAP_LOW and SWAP_HIGH: still going out */
    bool urgent; /* game threads wait for memory, or under SWAP_LOW / 2 free */
    bool z_going; /* past ram_cap, until Z_SLACK below it */
    bool f_going; /* clean copies in memory past clean_cap, until Z_CLEAN_SLACK below it */
    uint64_t ram_cap;      /* bytes of compressed chunks kept in memory (game.ini swap_ram_mib) */
    uint64_t clean_cap;    /* bytes of clean copies kept in compressed memory */
    FsFile file;
    uint64_t chunk; /* bytes */
    uint32_t chunk_pages;
    uint64_t nchunks;
    uint64_t zbase;        /* the compressed range; 0: none (chunks go to the file as they are) */
    uint64_t zbytes;       /* mapped there */
    uint64_t zclean_bytes; /* subset of zbytes held for clean (already mapped) chunks */
    Runs z, sd;
    uint32_t *z_at;  /* per chunk: its first page in the compressed range, or NONE */
    uint32_t *sd_at; /* per chunk: its first page in the file, or NONE */
    uint32_t *zlen;  /* per chunk, where it is kept: its compressed bytes, 0 if as it is */
    /* Per chunk: the sweep it was first seen mapped in, or went out in
       (0: neither). The oldest go out first, from memory and from the
       compressed range alike; a chunk read back is the youngest. */
    uint32_t *born;
    uint32_t epoch;            /* sweeps so far (one per batch out of memory) */
    uint32_t floor, z_floor, f_floor;   /* chunks born at or before go first */
    uint64_t cursor, z_cursor, f_cursor; /* chunk indices the next looks start at */
    uint64_t collected;        /* tick of the last look for places no longer wanted */
    /* Per chunk: it did not compress when it last went out and stayed;
       passed over until it is unmapped, an urgent need, or PACKED_NS. */
    uint64_t *packed;
    uint64_t packed_reset; /* tick the bits were last cleared */
    uint8_t *out_buf; /* SWAP_BATCH chunks: the copies one pause takes */
    uint8_t *wr_buf;  /* SWAP_BATCH chunks: one write of chunks as they are */
    uint8_t *on_buf;  /* SWAP_BATCH chunks: one move on to the file */
    uint8_t *in_buf; /* SWAP_AHEAD chunks: read back */
    uint8_t *z_buf;  /* SWAP_AHEAD_FILE chunks: compressed, read from the file */
    /* Per-stream sequential read-ahead tracker (LRU): keeps concurrent worker
       threads (e.g. Mewgenics' 4 SWF loaders) from resetting each other's run. */
    struct {
        uint64_t end;    /* chunk index right after the stream's last swap_in batch (0: empty) */
        uint64_t stamp;  /* monotonic LRU counter */
        uint32_t window; /* adaptive sequential read-ahead window (1..SWAP_AHEAD) */
    } streams[SWAP_STREAMS];
    uint64_t stream_stamp;
    uint64_t req[SWAP_REQS]; /* index + 1 asked for by o2n_commit_range's callers */
    uint64_t oom_seen;       /* g_o2n_commit.oom_waits at the last look */
    uint64_t room;           /* bytes o2n_swap_room's callers want free (0: none) */
    /* The swap thread (out, in, and chunks to the file as they are), the
       file thread (compressed chunks on to the file) and the compressing
       helper (half of each batch out). The places (the runs z and sd, z_at,
       sd_at, zlen, zbytes) and busy change only with the lock held. */
    Thread thread, on_thread, z_thread;
    bool helper;               /* the compressing helper runs */
    Mutex lock;
    uint64_t busy[SWAP_AHEAD]; /* index + 1 of chunks being read back: their places stay */
    uint32_t busy_n;           /* entries of busy in use (0 outside swap_in) */
    uint32_t on_bell;          /* rung when compressed chunks pile up */
    bool on_now;               /* the swap thread wants room: move on below ram_cap too */
    uint32_t reading;          /* the swap thread reads chunks back (the file thread yields) */
    Semaphore z_go, z_done;    /* the helper's job, and its end */
    struct ZJob *zjob;
    char path[128];
} g_sw;

static struct {
    uint64_t z_out;   /* chunks compressed into memory */
    uint64_t raw_out; /* chunks to the file as they are */
    uint64_t z_on;    /* compressed chunks moved on to the file */
    uint64_t z_bytes; /* the compressed size of z_out */
    uint64_t z_peak;
    uint64_t in_z, in_sd, waits_in, dropped, refused, kept, gc, full, z_nomem;
    uint64_t ahead; /* chunks read back with another (SWAP_AHEAD) */
    /* Chunks a fault read back, by the batches out since they went out (up
       to 64, 256, 1024, more): how soon what goes out is wanted again. */
    uint64_t back_after[4];
    uint64_t sd_reads; /* reads of the file */
    uint64_t reused;   /* chunks that went out again unchanged: their copy served */
    uint64_t forgot;   /* copies of clean chunks given back for room */
    uint64_t write_in; /* chunks read back writable directly (write fault or SVC/GPU range) */
    uint64_t z_nosave, z_noroom, z_norun; /* why chunks went to the file as they were */
    uint64_t z_stayed; /* chunks that did not shrink and stayed in memory */
    uint64_t failed_out, failed_in, pauses;
    uint64_t room_asked, room_failed; /* o2n_swap_room: calls that waited, and in vain */
    uint64_t pack_ns, unpack_ns, write_ns, read_ns;
    uint32_t last_rc;
    uint32_t logged; /* failures logged */
} g_st;

static uint64_t free_bytes(void)
{
    u64 used = 0, total = 0;
    svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    return total > used ? total - used : 0;
}

static bool bit(const uint64_t *map, uint64_t i)
{
    return (__atomic_load_n(&map[i / 64], __ATOMIC_ACQUIRE) >> (i % 64)) & 1;
}

static uint64_t addr_of(uint64_t idx)
{
    return g_o2n_commit.base + (idx << g_o2n_commit.shift);
}

static uint64_t ms(uint64_t ns)
{
    return ns / 1000000;
}

/* --- pages ----------------------------------------------------------------------- */

static bool runs_init(Runs *r, uint32_t n)
{
    uint32_t words = (n + 63) / 64;
    r->used = (uint64_t *)calloc(words, sizeof(uint64_t));
    if (!r->used) {
        return false;
    }
    /* The bits past the end read as taken. */
    for (uint32_t i = n; i < words * 64; i++) {
        r->used[i / 64] |= 1ull << (i % 64);
    }
    r->n = r->nfree = n;
    r->hint = 0;
    return true;
}

static bool runs_bit(const Runs *r, uint32_t i)
{
    return (r->used[i / 64] >> (i % 64)) & 1;
}

static void runs_mark(Runs *r, uint32_t at, uint32_t p, bool taken)
{
    for (uint32_t i = at; i < at + p; i++) {
        if (taken) {
            r->used[i / 64] |= 1ull << (i % 64);
        } else {
            r->used[i / 64] &= ~(1ull << (i % 64));
        }
    }
    r->nfree = taken ? r->nfree - p : r->nfree + p;
}

/* p pages that follow each other, the first at or after the hint (so runs
   taken one after another follow each other too). NONE if there are none. */
static uint32_t runs_take(Runs *r, uint32_t p)
{
    if (r->nfree < p || p > r->n) {
        return NONE;
    }
    uint32_t at = r->hint < r->n ? r->hint : 0;
    for (uint64_t seen = 0; seen < (uint64_t)r->n + p;) {
        if (at + p > r->n) {
            seen += r->n - at;
            at = 0;
            continue;
        }
        if (at % 64 == 0 && r->used[at / 64] == ~0ull) {
            at += 64;
            seen += 64;
            continue;
        }
        uint32_t k = 0;
        while (k < p && !runs_bit(r, at + k)) {
            k++;
        }
        if (k == p) {
            runs_mark(r, at, p, true);
            r->hint = at + p;
            return at;
        }
        at += k + 1;
        seen += k + 1;
    }
    return NONE;
}

/* The pages a chunk takes where it is kept. */
static uint32_t pages_of(uint32_t len)
{
    return len ? (len + PAGE - 1) / PAGE : g_sw.chunk_pages;
}

static uint64_t z_addr(uint32_t at)
{
    return g_sw.zbase + (uint64_t)at * PAGE;
}

/* Gives back the chunk's compressed copy in memory, if it has one. */
static void z_drop(uint64_t idx)
{
    uint32_t at = g_sw.z_at[idx];
    if (at == NONE) {
        return;
    }
    uint32_t p = pages_of(g_sw.zlen[idx]);
    g_sw.z_at[idx] = NONE;
    uint32_t rc = o2n_commit_svc_unmap(z_addr(at), (uint64_t)p * PAGE);
    if (rc) {
        g_st.last_rc = rc; /* its pages stay taken */
        return;
    }
    runs_mark(&g_sw.z, at, p, false);
    g_sw.zbytes -= (uint64_t)p * PAGE;
}

/* The pages one batch's compressed chunks go to: a run taken for the worst
   case and mapped while the game is still paused, with the memory the
   batch's chunks gave back (mapped later, the game's threads waiting for
   memory took it first: the kernel refused, and the chunks went to the file
   as they were). The chunks are compressed into it one after another; the
   pages left over are given back. */
typedef struct {
    uint32_t at, cur, end; /* NONE: no pages */
    bool mapped;
} ZBatch;

/* The run for a batch of chunks, or a shorter one when the range is too
   fragmented for that (the chunks that find no room then go to the file).
   Lock held. */
static void zb_take(ZBatch *z, uint32_t chunks)
{
    z->at = NONE;
    uint32_t n = chunks * g_sw.chunk_pages;
    for (; g_sw.zbase && n >= g_sw.chunk_pages; n /= 2) {
        z->at = runs_take(&g_sw.z, n);
        if (z->at != NONE) {
            break;
        }
    }
    z->cur = z->at;
    z->end = z->at == NONE ? NONE : z->at + n;
    z->mapped = false;
}

/* With the game paused, after its chunks are unmapped: as many pages as
   those chunks gave back (the rest of the run goes back at once). */
static void zb_map(ZBatch *z, uint32_t chunks)
{
    if (z->at == NONE) {
        return;
    }
    uint32_t end = z->at + chunks * g_sw.chunk_pages;
    end = end < z->end ? end : z->end;
    runs_mark(&g_sw.z, end, z->end - end, false);
    z->end = end;
    if (!chunks) {
        return;
    }
    uint32_t rc = o2n_commit_svc_map(z_addr(z->at), (uint64_t)(z->end - z->at) * PAGE);
    if (rc) {
        g_st.z_nomem++;
        g_st.last_rc = rc;
        return;
    }
    z->mapped = true;
}

/* Compresses a chunk's copy into the batch's pages, from z->cur on. 1 with
   its first page and length in *at and *len, 0 if it does not save a page
   at least, -1 if the batch has no pages, -2 if too few are left in the
   run. Only the batch changes: the compressing helper runs it too. */
static int zb_put(ZBatch *z, const uint8_t *src, uint32_t *at, uint32_t *len, uint64_t *ns)
{
    if (!z->mapped) {
        return -1;
    }
    uint64_t room = (uint64_t)(z->end - z->cur) * PAGE;
    uint64_t cap = g_sw.chunk - PAGE < room ? g_sw.chunk - PAGE : room;
    u64 t0 = armGetSystemTick();
    long zl = o2n_lz4_compress(src, g_sw.chunk, (uint8_t *)(uintptr_t)z_addr(z->cur), cap);
    *ns += armTicksToNs(armGetSystemTick() - t0);
    if (zl <= 0) {
        return cap < g_sw.chunk - PAGE ? -2 : 0;
    }
    *at = z->cur;
    *len = (uint32_t)zl;
    z->cur += pages_of((uint32_t)zl);
    return 1;
}

/* The chunk's compressed copy at page at, len bytes. Lock held. */
static void z_keep(uint64_t idx, uint32_t at, uint32_t len)
{
    g_sw.z_at[idx] = at;
    g_sw.zlen[idx] = len;
    g_sw.zbytes += (uint64_t)pages_of(len) * PAGE;
    if (g_sw.zbytes > g_st.z_peak) {
        g_st.z_peak = g_sw.zbytes;
    }
    g_st.z_bytes += len;
}

/* Gives back the pages left over. */
static void zb_done(ZBatch *z)
{
    if (z->at == NONE || z->cur == z->end) {
        return;
    }
    if (z->mapped) {
        uint32_t rc = o2n_commit_svc_unmap(z_addr(z->cur), (uint64_t)(z->end - z->cur) * PAGE);
        if (rc) {
            g_st.last_rc = rc; /* they stay taken */
            return;
        }
    }
    runs_mark(&g_sw.z, z->cur, z->end - z->cur, false);
}

/* Gives back the chunk's place in the file, if it has one. */
static void sd_drop(uint64_t idx)
{
    uint32_t at = g_sw.sd_at[idx];
    if (at != NONE) {
        runs_mark(&g_sw.sd, at, pages_of(g_sw.zlen[idx]), false);
        g_sw.sd_at[idx] = NONE;
    }
}

/* A chunk being read back. Lock held. */
static bool is_busy(uint64_t idx)
{
    for (uint32_t i = 0; i < g_sw.busy_n; i++) {
        if (g_sw.busy[i] == idx + 1) {
            return true;
        }
    }
    return false;
}

/* Adjusts zclean_bytes under g_sw.lock (clamped at 0; collect() refreshes
   the exact value). */
static void zclean_add(uint64_t bytes)
{
    uint64_t cur = __atomic_load_n(&g_sw.zclean_bytes, __ATOMIC_RELAXED);
    __atomic_store_n(&g_sw.zclean_bytes, cur + bytes, __ATOMIC_RELAXED);
}

static void zclean_sub(uint64_t bytes)
{
    uint64_t cur = __atomic_load_n(&g_sw.zclean_bytes, __ATOMIC_RELAXED);
    __atomic_store_n(&g_sw.zclean_bytes, cur > bytes ? cur - bytes : 0, __ATOMIC_RELAXED);
}

/* The copies and places of chunks that are no longer swapped (a zero fill,
   a drop) or clean (a write since they came back): their content is not
   wanted. Only where no chunk is half way from one place to another. Lock
   held. */
static void collect(void)
{
    const O2nCommit *c = &g_o2n_commit;
    /* A clean chunk's place in the file goes too when the file runs short:
       the chunk is mapped, and goes out compressed again if it must. */
    bool short_file = g_sw.sd.nfree < SWAP_BATCH * g_sw.chunk_pages;
    uint64_t zclean = 0;
    for (uint64_t i = 0; i < g_sw.nchunks; i++) {
        if (g_sw.z_at[i] == NONE && g_sw.sd_at[i] == NONE) {
            continue;
        }
        if (bit(c->clean, i)) {
            if (g_sw.z_at[i] != NONE) {
                zclean += (uint64_t)pages_of(g_sw.zlen[i]) * PAGE;
            }
            if (short_file && g_sw.sd_at[i] != NONE && !is_busy(i)) {
                sd_drop(i);
                g_st.gc++;
            }
            continue;
        }
        if (!bit(c->swapped, i) && !is_busy(i)) {
            z_drop(i);
            sd_drop(i);
            g_st.gc++;
        }
    }
    __atomic_store_n(&g_sw.zclean_bytes, zclean, __ATOMIC_RELAXED);
    g_sw.collected = armGetSystemTick();
}

static void collect_now_and_then(void)
{
    if (armTicksToNs(armGetSystemTick() - g_sw.collected) >= COLLECT_NS ||
        g_sw.sd.nfree < SWAP_BATCH * g_sw.chunk_pages) {
        collect();
    }
}

/* --- age ------------------------------------------------------------------------- */

/* A new sweep: chunks mapped since the last are born in it, and chunks
   neither mapped nor swapped are not born. */
static void observe(void)
{
    const O2nCommit *c = &g_o2n_commit;
    uint32_t e = ++g_sw.epoch;
    uint64_t words = (g_sw.nchunks + 63) / 64;
    if (armTicksToNs(armGetSystemTick() - g_sw.packed_reset) >= PACKED_NS) {
        memset(g_sw.packed, 0, words * sizeof(uint64_t));
        g_sw.packed_reset = armGetSystemTick();
    }
    for (uint64_t w = 0; w * 64 < g_sw.nchunks; w++) {
        uint64_t m = __atomic_load_n(&c->bitmap[w], __ATOMIC_ACQUIRE);
        uint64_t s = __atomic_load_n(&c->swapped[w], __ATOMIC_ACQUIRE);
        for (uint64_t i = w * 64, j = 0; j < 64 && i < g_sw.nchunks; i++, j++) {
            if ((m >> j) & 1) {
                if (!g_sw.born[i]) {
                    g_sw.born[i] = e;
                }
            } else if (!((s >> j) & 1)) {
                g_sw.born[i] = 0;
                g_sw.packed[w] &= ~(1ull << j); /* new content when it is mapped again */
            }
        }
    }
}

/* Not a chunk being read back: those read ahead and mapped stay until the
   read back ends (the swap thread's own busy, read without the lock). */
static bool may_go_out(uint64_t idx)
{
    const O2nCommit *c = &g_o2n_commit;
    return bit(c->bitmap, idx) && !bit(c->swapped, idx) && !(c->holes && bit(c->holes, idx)) &&
           (g_sw.urgent || !bit(g_sw.packed, idx)) && !is_busy(idx);
}

static bool may_go_on(uint64_t idx)
{
    return g_sw.z_at[idx] != NONE && bit(g_o2n_commit.swapped, idx);
}

/* A clean chunk's copy in memory: given back first when compressed chunks
   take too much (the chunk itself is mapped). */
static bool may_forget(uint64_t idx)
{
    return g_sw.z_at[idx] != NONE && bit(g_o2n_commit.clean, idx);
}

/* The chunk at a is mapped read-only plain memory (a clean chunk). */
static bool plain_read_only(uint64_t a)
{
    MemoryInfo mi;
    u32 pi;
    return R_SUCCEEDED(svcQueryMemory(&mi, &pi, a)) && mi.type == 0x05 && mi.perm == Perm_R &&
           mi.attr == 0 && mi.addr <= a && a + g_sw.chunk <= mi.addr + mi.size;
}

/* O2nCommit writable: a clean chunk made writable again. */
static uint32_t writable(uint64_t addr, uint64_t size)
{
    return svcSetMemoryPermission((void *)(uintptr_t)addr, size, Perm_Rw);
}

/* A chunk a fault reads back at most this many batches after it went out
   is born this many batches late: the next to go out are others. */
#define SWAP_HOT_BATCHES 64u
#define SWAP_HOT_BONUS 256u

/* Up to max chunks that ok takes, the oldest first: those born at or before
   *floor, from *cursor on in address order; when they run out, the floor
   rises to the oldest left. */
static uint32_t pick_oldest(uint64_t n, bool (*ok)(uint64_t), uint64_t *cursor, uint32_t *floor,
                            uint64_t *out, uint32_t max)
{
    uint32_t got = 0;
    for (int pass = 0; pass < 2 && got < max; pass++) {
        uint32_t oldest = UINT32_MAX;
        for (uint64_t k = 0; k < n && got < max; k++) {
            uint64_t idx = (*cursor + k) % n;
            if (!ok(idx)) {
                continue;
            }
            uint32_t b = g_sw.born[idx];
            if (b > *floor) {
                oldest = b < oldest ? b : oldest;
                continue;
            }
            bool twice = false;
            for (uint32_t i = 0; i < got && !twice; i++) {
                twice = out[i] == idx;
            }
            if (!twice) {
                out[got++] = idx;
                *cursor = (idx + 1) % n;
            }
        }
        if (got < max) {
            if (oldest == UINT32_MAX) {
                break;
            }
            *floor = oldest;
        }
    }
    /* Chunks wanted again soon are born ahead (SWAP_HOT_BONUS): when only
       they were left the floor followed them; from the next look on, older
       ones go first again. */
    if (*floor > g_sw.epoch) {
        *floor = g_sw.epoch;
    }
    return got;
}

/* --- the file -------------------------------------------------------------------- */

typedef struct {
    uint64_t idx;
    const uint8_t *src;
    uint32_t len;  /* compressed bytes; 0: a whole chunk as it is */
    uint32_t at;   /* its first page in the file */
    uint32_t from; /* moved on: its first page in the compressed range */
    uint32_t born; /* moved on: g_sw.born when it was picked */
    uint32_t i;    /* the caller's */
    bool ok;
} Put;

/* A chunk moved on is still where it was picked, and not being read back.
   Lock held. */
static bool still_there(const Put *p)
{
    return g_sw.z_at[p->idx] == p->from && g_sw.born[p->idx] == p->born &&
           bit(g_o2n_commit.swapped, p->idx) && !is_busy(p->idx);
}

/* A game thread waits for a chunk, or the swap thread reads chunks back. */
static bool reads_wanted(void)
{
    if (__atomic_load_n(&g_sw.reading, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&g_o2n_commit.swap_fault, __ATOMIC_ACQUIRE)) {
        return true;
    }
    for (uint32_t k = 0; k < SWAP_REQS; k++) {
        if (__atomic_load_n(&g_sw.req[k], __ATOMIC_ACQUIRE)) {
            return true;
        }
    }
    return false;
}

static void yield_to_reads(void)
{
    for (uint64_t t0 = armGetSystemTick();
         reads_wanted() && armTicksToNs(armGetSystemTick() - t0) < WRITE_YIELD_NS;) {
        svcSleepThread(200000);
    }
}

/* Writes each to a place of its own in the file through buf, one write for
   each run of places that follow each other, and sets ok, sd_at and zlen of
   those written. Chunks moved on from the compressed range (moving) are
   copied with the lock held, and kept in the file only if they are still
   there (their compressed copy then goes); the others are the caller's own.
   The writes run without the lock, in pieces of WRITE_PIECE that yield to
   reads first (yield). A failed write leaves the file unused from then
   on. */
static void sd_write(Put *p, uint32_t n, uint8_t *buf, bool moving, bool yield)
{
    uint64_t off[SWAP_BATCH], size = 0;
    mutexLock(&g_sw.lock);
    for (uint32_t i = 0; i < n; i++) {
        p[i].ok = false;
        p[i].at = NONE;
        off[i] = size;
        if (moving) {
            if (!still_there(&p[i])) {
                continue;
            }
            p[i].len = g_sw.zlen[p[i].idx];
            p[i].src = (const uint8_t *)(uintptr_t)z_addr(p[i].from);
        }
        p[i].at = g_sw.sd_off ? NONE : runs_take(&g_sw.sd, pages_of(p[i].len));
        if (p[i].at == NONE) {
            g_st.full += !g_sw.sd_off;
            continue;
        }
        if (moving) {
            memcpy(buf + size, p[i].src, p[i].len);
        }
        size += (uint64_t)pages_of(p[i].len) * PAGE;
    }
    mutexUnlock(&g_sw.lock);
    Result rc = 0;
    for (uint32_t i = 0; i < n && R_SUCCEEDED(rc);) {
        if (p[i].at == NONE) {
            i++;
            continue;
        }
        uint32_t j = i, end = p[i].at;
        while (j < n && p[j].at == end) {
            if (!moving) {
                memcpy(buf + off[j], p[j].src, p[j].len ? p[j].len : g_sw.chunk);
            }
            end += pages_of(p[j].len);
            j++;
        }
        for (u64 at = 0, all = (u64)(end - p[i].at) * PAGE; at < all && R_SUCCEEDED(rc);) {
            u64 piece = all - at < WRITE_PIECE ? all - at : WRITE_PIECE;
            if (yield) {
                yield_to_reads();
            }
            u64 t0 = armGetSystemTick();
            rc = fsFileWrite(&g_sw.file, (s64)p[i].at * PAGE + (s64)at, buf + off[i] + at, piece,
                             FsWriteOption_None);
            __atomic_add_fetch(&g_st.write_ns, armTicksToNs(armGetSystemTick() - t0),
                               __ATOMIC_RELAXED);
            at += piece;
        }
        for (uint32_t k = i; k < j; k++) {
            p[k].ok = R_SUCCEEDED(rc);
        }
        i = j;
    }
    mutexLock(&g_sw.lock);
    for (uint32_t i = 0; i < n; i++) {
        if (p[i].at == NONE) {
            continue;
        }
        if (!p[i].ok || (moving && !still_there(&p[i]))) {
            runs_mark(&g_sw.sd, p[i].at, pages_of(p[i].len), false);
            p[i].ok = false;
            continue;
        }
        g_sw.sd_at[p[i].idx] = p[i].at;
        g_sw.zlen[p[i].idx] = p[i].len;
        if (moving) {
            z_drop(p[i].idx);
        }
    }
    if (R_FAILED(rc)) {
        g_st.last_rc = rc;
        g_st.failed_out++;
        g_sw.sd_off = true;
    }
    mutexUnlock(&g_sw.lock);
    if (R_FAILED(rc)) {
        O2N_ERR("swap: writing %s failed (0x%x); nothing more goes to the file", g_sw.path, rc);
    }
}

/* --- out ------------------------------------------------------------------------ */

/* The file thread moves compressed chunks on: rung once they pile up. */
static void on_ring(void)
{
    __atomic_add_fetch(&g_sw.on_bell, 1, __ATOMIC_ACQ_REL);
    svcSignalToAddress(&g_sw.on_bell, SignalType_Signal, 0, 1);
}

/* Wakes any thread waiting in commit_asm.s or ask_in for a chunk to come back. */
static void done_ring(void)
{
    O2nCommit *c = &g_o2n_commit;
    __atomic_add_fetch(&c->swap_done, 1, __ATOMIC_ACQ_REL);
    svcSignalToAddress(&c->swap_done, SignalType_Signal, 0, -1);
}

/* Part of a batch's compression: the chunks [first, end) of out_buf, into
   a run of its own, but those whose copy is reused. The swap thread runs
   one, the compressing helper the other. */
typedef struct ZJob {
    ZBatch z;
    uint32_t first, end;
    const bool *done, *reuse;
    int put[SWAP_BATCH];
    uint32_t at[SWAP_BATCH], len[SWAP_BATCH];
    uint64_t ns;
} ZJob;

static void zjob_run(ZJob *j)
{
    for (uint32_t i = j->first; i < j->end; i++) {
        j->put[i] = j->done[i] && !j->reuse[i]
                        ? zb_put(&j->z, g_sw.out_buf + (uint64_t)i * g_sw.chunk, &j->at[i],
                                 &j->len[i], &j->ns)
                        : -1;
    }
}

typedef struct {
    uint64_t idx[SWAP_BATCH];
    bool done[SWAP_BATCH];  /* taken out */
    bool back[SWAP_BATCH];  /* to be put back: it found no place */
    bool clean[SWAP_BATCH]; /* it was clean: its copy may still be there */
    bool reuse[SWAP_BATCH]; /* clean, and its copy is there: not compressed */
    uint32_t n;
    ZJob job[2];
} OutBatch;

/* With the game paused: copies each chunk (unless it is clean and still has
   a kept copy), marks it swapped and unmapped and unmaps it; then maps the
   pages for the chunks that need compression. A clean chunk is read-only
   already; taking clean, checking for a kept copy, and setting swapped
   happen together under g_sw.lock so collect() cannot drop the copy in
   between. */
static void out_paused(void *ctx)
{
    OutBatch *b = ctx;
    O2nCommit *c = &g_o2n_commit;
    const O2nReclaimOps *ops = o2n_reclaim_ops();
    for (uint32_t i = 0; i < b->n; i++) {
        uint64_t idx = b->idx[i], a = addr_of(idx);
        uint64_t w = 1ull << (idx % 64);
        bool clean = bit(c->clean, idx);
        b->done[i] = false;
        b->back[i] = false;
        b->clean[i] = false;
        b->reuse[i] = false;
        if (!bit(c->bitmap, idx) || (c->holes && bit(c->holes, idx)) || bit(c->swapped, idx) ||
            o2n_reclaim_skipped(a)) {
            g_sw.born[idx] = g_sw.epoch; /* behind the others now */
            g_st.kept++;
            continue;
        }
        bool reuse = false;
        if (clean) {
            if (!plain_read_only(a)) {
                g_sw.born[idx] = g_sw.epoch;
                g_st.kept++;
                continue;
            }
            mutexLock(&g_sw.lock);
            bool took = o2n_commit_take_clean(c, idx);
            if (took) {
                reuse = g_sw.z_at[idx] != NONE || g_sw.sd_at[idx] != NONE;
                if (reuse && g_sw.z_at[idx] != NONE) {
                    zclean_sub((uint64_t)pages_of(g_sw.zlen[idx]) * PAGE);
                }
                __atomic_fetch_or(&c->swapped[idx / 64], w, __ATOMIC_ACQ_REL);
            }
            mutexUnlock(&g_sw.lock);
            if (!took) {
                g_sw.born[idx] = g_sw.epoch;
                g_st.kept++;
                continue;
            }
            if (!reuse) {
                memcpy(g_sw.out_buf + (uint64_t)i * g_sw.chunk, (const void *)(uintptr_t)a,
                       g_sw.chunk);
            }
        } else {
            if (!ops->plain(a, g_sw.chunk) || ops->protect(a, g_sw.chunk, false)) {
                g_sw.born[idx] = g_sw.epoch;
                g_st.kept++;
                continue;
            }
            memcpy(g_sw.out_buf + (uint64_t)i * g_sw.chunk, (const void *)(uintptr_t)a, g_sw.chunk);
            /* Swapped before unmapped: a thread that faults on it from here on
               waits for it to be read back (commit_asm.s). */
            __atomic_fetch_or(&c->swapped[idx / 64], w, __ATOMIC_ACQ_REL);
        }
        __atomic_fetch_and(&c->bitmap[idx / 64], ~w, __ATOMIC_ACQ_REL);
        if (ops->unmap(a, g_sw.chunk)) {
            __atomic_fetch_or(&c->bitmap[idx / 64], w, __ATOMIC_ACQ_REL);
            if (clean) {
                mutexLock(&g_sw.lock);
                __atomic_fetch_or(&c->clean[idx / 64], w, __ATOMIC_ACQ_REL); /* still read-only */
                __atomic_fetch_and(&c->swapped[idx / 64], ~w, __ATOMIC_ACQ_REL);
                if (reuse && g_sw.z_at[idx] != NONE) {
                    zclean_add((uint64_t)pages_of(g_sw.zlen[idx]) * PAGE);
                }
                mutexUnlock(&g_sw.lock);
            } else {
                __atomic_fetch_and(&c->swapped[idx / 64], ~w, __ATOMIC_ACQ_REL);
                ops->protect(a, g_sw.chunk, true);
            }
            g_sw.born[idx] = g_sw.epoch;
            g_st.refused++;
            continue;
        }
        __atomic_fetch_sub(&c->chunks, 1, __ATOMIC_RELAXED);
        b->done[i] = true;
        b->clean[i] = clean;
        b->reuse[i] = reuse;
    }
    mutexLock(&g_sw.lock);
    for (uint32_t k = 0; k < 2; k++) {
        const ZJob *j = &b->job[k];
        uint32_t pack = 0;
        for (uint32_t i = j->first; i < j->end; i++) {
            pack += b->done[i] && !b->reuse[i];
        }
        zb_map(&b->job[k].z, pack);
    }
    mutexUnlock(&g_sw.lock);
}

/* With the game paused: maps back and fills the chunks that found no
   place. */
static void back_paused(void *ctx)
{
    OutBatch *b = ctx;
    O2nCommit *c = &g_o2n_commit;
    for (uint32_t i = 0; i < b->n; i++) {
        if (!b->back[i] || !o2n_commit_take_swapped(c, b->idx[i])) {
            continue;
        }
        uint64_t a = addr_of(b->idx[i]);
        if (c->map(a, g_sw.chunk) == 0) {
            memcpy((void *)(uintptr_t)a, g_sw.out_buf + (uint64_t)i * g_sw.chunk, g_sw.chunk);
            o2n_commit_mark(c, b->idx[i]);
        }
    }
}

/* Takes up to SWAP_BATCH chunks out of the game's memory, compressed into
   memory (half of them by the compressing helper meanwhile), or as they are
   into the file when they do not get smaller or do not fit. Returns the
   chunks that went. */
static uint32_t ram_out(void)
{
    O2nCommit *c = &g_o2n_commit;
    mutexLock(&g_sw.lock);
    collect_now_and_then();
    mutexUnlock(&g_sw.lock);
    uint64_t n = __atomic_load_n(&c->limit, __ATOMIC_ACQUIRE) >> c->shift;
    if (n > g_sw.nchunks) {
        n = g_sw.nchunks;
    }
    observe();
    OutBatch b = {.n = 0};
    b.n = pick_oldest(n, may_go_out, &g_sw.cursor, &g_sw.floor, b.idx, SWAP_BATCH);
    if (!b.n) {
        return 0;
    }
    uint32_t half = g_sw.helper && b.n >= 4 ? b.n / 2 : b.n;
    b.job[0] = (ZJob){.first = 0, .end = half, .done = b.done, .reuse = b.reuse};
    b.job[1] = (ZJob){.first = half, .end = b.n, .done = b.done, .reuse = b.reuse};
    mutexLock(&g_sw.lock);
    zb_take(&b.job[0].z, half);
    zb_take(&b.job[1].z, b.n - half);
    if (g_sw.zbase && b.job[0].z.at == NONE && (b.n == half || b.job[1].z.at == NONE)) {
        g_st.z_norun++;
    }
    mutexUnlock(&g_sw.lock);
    if (!o2n_reclaim_paused(true, out_paused, &b)) {
        mutexLock(&g_sw.lock);
        zb_done(&b.job[0].z);
        zb_done(&b.job[1].z);
        mutexUnlock(&g_sw.lock);
        return 0;
    }
    g_st.pauses++;
    uint32_t pack0 = 0, pack1 = 0;
    for (uint32_t i = 0; i < half; i++) {
        pack0 += b.done[i] && !b.reuse[i];
    }
    for (uint32_t i = half; i < b.n; i++) {
        pack1 += b.done[i] && !b.reuse[i];
    }
    if (pack0 && pack1) {
        g_sw.zjob = &b.job[1];
        semaphoreSignal(&g_sw.z_go);
        zjob_run(&b.job[0]);
        semaphoreWait(&g_sw.z_done);
    } else if (pack0) {
        zjob_run(&b.job[0]);
    } else if (pack1) {
        zjob_run(&b.job[1]);
    }
    g_st.pack_ns += b.job[0].ns + b.job[1].ns;
    Put p[SWAP_BATCH];
    uint32_t np = 0, went = 0;
    mutexLock(&g_sw.lock);
    for (uint32_t i = 0; i < b.n; i++) {
        if (!b.done[i]) {
            continue;
        }
        uint64_t idx = b.idx[i];
        const ZJob *j = &b.job[i < half ? 0 : 1];
        g_sw.born[idx] = g_sw.epoch;
        if (b.reuse[i]) {
            g_st.reused++;
            went++;
            continue;
        }
        /* Places from a time it was out before (zero filled since). */
        z_drop(idx);
        sd_drop(idx);
        int put = j->put[i];
        if (put == -2) {
            g_st.z_noroom++;
            put = -1;
        }
        if (put > 0) {
            z_keep(idx, j->at[i], j->len[i]);
            g_st.z_out++;
            went++;
            continue;
        }
        b.back[i] = true;
        if (put == 0) {
            g_st.z_nosave++;
        }
        if (put == 0 && !g_sw.urgent) {
            /* It does not compress (a file the game read, still packed, which
               it unpacks and frees soon): written to the file as it is at
               16 MB/s it cost more than it gave. It stays, and is passed over
               for a while. */
            g_st.z_stayed++;
            g_sw.packed[idx / 64] |= 1ull << (idx % 64);
            continue;
        }
        p[np++] = (Put){.idx = idx, .src = g_sw.out_buf + (uint64_t)i * g_sw.chunk, .i = i};
    }
    zb_done(&b.job[0].z);
    zb_done(&b.job[1].z);
    bool pile = g_sw.zbytes > g_sw.ram_cap;
    mutexUnlock(&g_sw.lock);
    if (pile) {
        on_ring();
    }
    sd_write(p, np, g_sw.wr_buf, false, false);
    for (uint32_t k = 0; k < np; k++) {
        if (p[k].ok) {
            b.back[p[k].i] = false;
            g_st.raw_out++;
            went++;
        }
    }
    bool back = false;
    for (uint32_t i = 0; i < b.n; i++) {
        back |= b.back[i];
    }
    if (back) {
        o2n_reclaim_paused(false, back_paused, &b);
        g_st.pauses++;
        done_ring(); /* chunks put back mapped: their waiters go on at once */
    }
    return went;
}

/* The file thread: moves up to SWAP_BATCH compressed chunks on to the file,
   those that went out of memory first; urgent (the swap thread wants room)
   writes without yielding to reads. Returns the chunks moved. */
static uint32_t z_on(bool urgent)
{
    if (g_sw.sd_off) {
        return 0;
    }
    mutexLock(&g_sw.lock);
    collect_now_and_then();
    mutexUnlock(&g_sw.lock);
    /* Picked without the lock; sd_write checks each again with it. */
    uint64_t idx[SWAP_BATCH];
    uint32_t n = pick_oldest(g_sw.nchunks, may_go_on, &g_sw.z_cursor, &g_sw.z_floor, idx,
                             SWAP_BATCH);
    if (!n) {
        return 0;
    }
    Put p[SWAP_BATCH];
    for (uint32_t k = 0; k < n; k++) {
        p[k] = (Put){.idx = idx[k],
                     .from = __atomic_load_n(&g_sw.z_at[idx[k]], __ATOMIC_RELAXED),
                     .born = __atomic_load_n(&g_sw.born[idx[k]], __ATOMIC_RELAXED)};
    }
    uint64_t far = g_sw.ram_cap + 2 * Z_SLACK;
    sd_write(p, n, g_sw.on_buf, true, !urgent && g_sw.zbytes <= far);
    uint32_t went = 0;
    for (uint32_t k = 0; k < n; k++) {
        went += p[k].ok;
    }
    __atomic_add_fetch(&g_st.z_on, went, __ATOMIC_RELAXED);
    return went;
}

/* The file thread: gives back up to SWAP_BATCH copies in memory of clean
   chunks, those that came back first. Returns the copies given back. */
static uint32_t z_forget(void)
{
    const O2nCommit *c = &g_o2n_commit;
    uint64_t idx[SWAP_BATCH];
    uint32_t n = pick_oldest(g_sw.nchunks, may_forget, &g_sw.f_cursor, &g_sw.f_floor, idx,
                             SWAP_BATCH);
    uint32_t went = 0;
    mutexLock(&g_sw.lock);
    for (uint32_t k = 0; k < n; k++) {
        if (g_sw.z_at[idx[k]] != NONE && bit(c->clean, idx[k]) && !is_busy(idx[k])) {
            zclean_sub((uint64_t)pages_of(g_sw.zlen[idx[k]]) * PAGE);
            z_drop(idx[k]);
            g_st.forgot++;
            went++;
        }
    }
    mutexUnlock(&g_sw.lock);
    return went;
}

static bool want_out(void)
{
    uint64_t waits = __atomic_load_n(&g_o2n_commit.oom_waits, __ATOMIC_RELAXED);
    bool waiting = waits != g_sw.oom_seen;
    g_sw.oom_seen = waits;
    uint64_t left = free_bytes();
    uint64_t asked = __atomic_load_n(&g_sw.room, __ATOMIC_ACQUIRE);
    if (asked && left >= asked) {
        __atomic_compare_exchange_n(&g_sw.room, &asked, 0, false, __ATOMIC_ACQ_REL,
                                    __ATOMIC_RELAXED);
        asked = 0;
    }
    if (left < SWAP_LOW || waiting || asked) {
        g_sw.going = true;
    } else if (left >= SWAP_HIGH) {
        g_sw.going = false;
    }
    g_sw.urgent = waiting || asked || left < SWAP_LOW / 2;
    return g_sw.going;
}

bool o2n_swap_active(void)
{
    return g_sw.on;
}

bool o2n_swap_room(uint64_t bytes, uint32_t timeout_ms)
{
    O2nCommit *c = &g_o2n_commit;
    if (!g_sw.on) {
        return false;
    }
    for (uint32_t ms = 0;; ms++) {
        if (free_bytes() >= bytes) {
            return true;
        }
        uint64_t asked = __atomic_load_n(&g_sw.room, __ATOMIC_ACQUIRE);
        while (asked < bytes && !__atomic_compare_exchange_n(&g_sw.room, &asked, bytes, false,
                                                             __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        }
        if (ms == 0) {
            __atomic_add_fetch(&g_st.room_asked, 1, __ATOMIC_RELAXED);
        }
        __atomic_add_fetch(&c->swap_bell, 1, __ATOMIC_ACQ_REL);
        svcSignalToAddress(&c->swap_bell, SignalType_Signal, 0, 1);
        if (ms >= timeout_ms) {
            if (timeout_ms) {
                __atomic_add_fetch(&g_st.room_failed, 1, __ATOMIC_RELAXED);
            }
            return false;
        }
        svcSleepThread(1000000);
    }
}

static bool want_on(void)
{
    uint64_t cap = g_sw.ram_cap;
    if (g_sw.zbytes > cap) {
        g_sw.z_going = true;
    } else if (g_sw.zbytes + Z_SLACK <= cap) {
        g_sw.z_going = false;
    }
    return g_sw.z_going && !g_sw.sd_off;
}

static bool want_forget(void)
{
    uint64_t zc = __atomic_load_n(&g_sw.zclean_bytes, __ATOMIC_RELAXED);
    if (zc > g_sw.clean_cap) {
        g_sw.f_going = true;
    } else if (zc + Z_CLEAN_SLACK <= g_sw.clean_cap) {
        g_sw.f_going = false;
    }
    return g_sw.f_going;
}

/* --- in -------------------------------------------------------------------------- */

typedef struct {
    uint64_t idx[SWAP_AHEAD];
    uint32_t rc[SWAP_AHEAD];
    bool ok[SWAP_AHEAD];     /* read into in_buf (the k-th at k chunks) */
    bool mapped[SWAP_AHEAD];
    bool clean[SWAP_AHEAD];  /* mapped read-only: its places stay */
    bool gone[SWAP_AHEAD];   /* no longer swapped meanwhile */
    bool write;              /* k == 0 was a write fault or SVC/GPU range: keep writable */
    uint32_t n;
} InJob;

/* Where a chunk read back is kept, as it was when it was marked busy. */
typedef struct {
    uint32_t z_at, sd_at, len;
} Place;

/* With the game paused: maps each chunk read, fills it, makes it read-only
   and marks it clean (the swap keeps its copy), marks it mapped and only
   then takes its swapped bit. A runtime thread waiting for it (ask_in,
   commit_asm.s) goes on once it is mapped, and so sees it clean too:
   o2n_commit_try_range then makes it writable, and a write faults. */
static void in_paused(void *ctx)
{
    InJob *j = ctx;
    O2nCommit *c = &g_o2n_commit;
    for (uint32_t k = 0; k < j->n; k++) {
        if (!j->ok[k] || j->mapped[k] || j->gone[k]) {
            continue;
        }
        uint64_t idx = j->idx[k], a = addr_of(idx), w = 1ull << (idx % 64);
        if (!bit(c->swapped, idx)) {
            j->gone[k] = true; /* zero filled or dropped meanwhile */
            continue;
        }
        j->rc[k] = c->map(a, g_sw.chunk);
        if (j->rc[k]) {
            if (k == 0) {
                return; /* no memory for the chunks read ahead either */
            }
            continue;
        }
        memcpy((void *)(uintptr_t)a, g_sw.in_buf + (uint64_t)k * g_sw.chunk, g_sw.chunk);
        if (!(k == 0 && j->write) &&
            R_SUCCEEDED(svcSetMemoryPermission((void *)(uintptr_t)a, g_sw.chunk, Perm_R))) {
            __atomic_fetch_or(&c->clean[idx / 64], w, __ATOMIC_ACQ_REL);
            j->clean[k] = true;
        }
        o2n_commit_mark(c, idx);
        j->mapped[k] = true;
        if (!o2n_commit_take_swapped(c, idx)) {
            /* Dropped meanwhile (an NVN drop, before the mark): dropped
               again, without writing it. */
            if (o2n_commit_drop(c, a, o2n_commit_svc_unmap) == 0) {
                j->mapped[k] = false;
                j->clean[k] = false;
                j->gone[k] = true;
            }
        }
    }
}

static bool unpack(const uint8_t *src, uint32_t len, uint8_t *dst)
{
    if (!len) {
        memcpy(dst, src, g_sw.chunk);
        return true;
    }
    u64 t0 = armGetSystemTick();
    long got = o2n_lz4_decompress(src, len, dst, g_sw.chunk);
    g_st.unpack_ns += armTicksToNs(armGetSystemTick() - t0);
    if (got != (long)g_sw.chunk) {
        g_st.last_rc = 0xfffffffeu;
        return false;
    }
    return true;
}

/* The chunks' content into in_buf, from memory or from the file (places
   that follow each other there in one read), setting ok. A chunk read
   ahead from the file comes only in the read of one before it (no seek of
   its own). Returns what failed for the first, or NULL. Busy chunks: their
   places stay. */
static const char *fetch(InJob *j, const Place *pl)
{
    for (uint32_t k = 0; k < j->n;) {
        if (pl[k].z_at != NONE) {
            j->ok[k] = unpack((const uint8_t *)(uintptr_t)z_addr(pl[k].z_at), pl[k].len,
                              g_sw.in_buf + (uint64_t)k * g_sw.chunk);
            k++;
            continue;
        }
        if (k > 0) {
            k++;
            continue;
        }
        uint32_t m = k + 1, end = pl[k].sd_at + pages_of(pl[k].len);
        while (m < j->n && pl[m].z_at == NONE && pl[m].sd_at == end) {
            end += pages_of(pl[m].len);
            m++;
        }
        u64 want = (u64)(end - pl[k].sd_at) * PAGE, got = 0;
        u64 t0 = armGetSystemTick();
        Result rc = fsFileRead(&g_sw.file, (s64)pl[k].sd_at * PAGE, g_sw.z_buf, want,
                               FsReadOption_None, &got);
        g_st.read_ns += armTicksToNs(armGetSystemTick() - t0);
        g_st.sd_reads++;
        if (R_FAILED(rc) || got != want) {
            g_st.last_rc = R_FAILED(rc) ? rc : 0xffffffffu;
            if (k == 0) {
                return "reading the file";
            }
            break; /* the chunks read ahead stay out */
        }
        uint64_t off = 0;
        for (uint32_t q = k; q < m; q++) {
            j->ok[q] = unpack(g_sw.z_buf + off, pl[q].len, g_sw.in_buf + (uint64_t)q * g_sw.chunk);
            off += (uint64_t)pages_of(pl[q].len) * PAGE;
        }
        k = m;
    }
    return j->ok[0] ? NULL : "decompressing";
}

static void in_failed(uint64_t idx, const char *what)
{
    g_st.failed_in++;
    if (g_st.logged < SWAP_LOG_FAILS) {
        g_st.logged++;
        O2N_ERR("swap: chunk 0x%lx did not come back: %s (0x%x; compressed at page %d, in the "
                "file at page %d, %u bytes)",
                (unsigned long)addr_of(idx), what, g_st.last_rc, (int)g_sw.z_at[idx],
                (int)g_sw.sd_at[idx], g_sw.zlen[idx]);
    }
}

/* Reads the chunk back, with adaptive sequential read-ahead while there is
   room, all mapped in one pause. Random RAM faults read back 1 chunk to keep
   the user-exception slot pause short and avoid pulling unused chunks; sequential
   faults ramp 1 -> 2 -> 4 -> ... -> SWAP_AHEAD. SD file faults coalesce contiguous
   on-disk chunks up to SWAP_AHEAD_FILE in one seek-free read. If write is true (a
   write fault or an SVC/GPU range), chunk 0 is left writable and its old copy
   is dropped immediately instead of taking a second fault. */
static void swap_in(uint64_t idx, bool write)
{
    O2nCommit *c = &g_o2n_commit;
    if (idx >= g_sw.nchunks || !bit(c->swapped, idx) || bit(c->bitmap, idx)) {
        done_ring();
        return;
    }
    InJob j = {.write = write, .n = 0};
    Place pl[SWAP_AHEAD];
    uint32_t slot = 0, win = 1;
    bool seq = false;
    for (uint32_t s = 0; s < SWAP_STREAMS; s++) {
        uint64_t end = g_sw.streams[s].end;
        if (end && idx >= end && idx <= end + 2) {
            slot = s;
            seq = true;
            uint32_t next = g_sw.streams[s].window ? g_sw.streams[s].window * 2 : 2;
            win = next > SWAP_AHEAD ? SWAP_AHEAD : next;
            break;
        }
    }
    if (!seq) {
        for (uint32_t s = 0; s < SWAP_STREAMS; s++) {
            if (!g_sw.streams[s].end) {
                slot = s;
                break;
            }
            if (g_sw.streams[s].stamp < g_sw.streams[slot].stamp) {
                slot = s;
            }
        }
    }
    /* Read ahead unless memory is short (g_sw.urgent: under SWAP_LOW / 2, or
       threads wait for it): the swap takes the oldest chunks out for it. */
    bool can_ahead =
        !g_sw.urgent && free_bytes() > SWAP_LOW / 2 + (uint64_t)SWAP_AHEAD * g_sw.chunk;
    mutexLock(&g_sw.lock);
    if (g_sw.z_at[idx] != NONE || g_sw.sd_at[idx] != NONE) {
        uint32_t want = !can_ahead               ? 1u
                        : g_sw.z_at[idx] == NONE ? SWAP_AHEAD_FILE
                                                 : win;
        for (uint64_t x = idx; x < g_sw.nchunks && j.n < want; x++) {
            if (x > idx && (!bit(c->swapped, x) || bit(c->bitmap, x))) {
                break;
            }
            if (g_sw.z_at[x] == NONE && g_sw.sd_at[x] == NONE) {
                break;
            }
            if (x > idx && pl[0].z_at == NONE && g_sw.z_at[x] != NONE && x - idx >= win) {
                break;
            }
            pl[j.n] = (Place){g_sw.z_at[x], g_sw.sd_at[x], g_sw.zlen[x]};
            g_sw.busy[j.n] = x + 1;
            j.idx[j.n++] = x;
        }
    }
    g_sw.busy_n = j.n;
    mutexUnlock(&g_sw.lock);
    if (!j.n) {
        /* Cannot happen: a swapped chunk is kept somewhere. It reads zero now. */
        o2n_commit_take_swapped(c, idx);
        done_ring();
        in_failed(idx, "kept nowhere");
        return;
    }
    __atomic_add_fetch(&g_sw.reading, 1, __ATOMIC_ACQ_REL);
    const char *what = fetch(&j, pl);
    __atomic_sub_fetch(&g_sw.reading, 1, __ATOMIC_ACQ_REL);
    bool done = false;
    for (int tries = 0; !what && !done && tries < 16; tries++) {
        if (!o2n_reclaim_paused(false, in_paused, &j)) {
            svcSleepThread(1000000);
            continue;
        }
        g_st.pauses++;
        /* The chunks read ahead get one try. */
        for (uint32_t k = 1; k < j.n; k++) {
            j.ok[k] = j.ok[k] && j.mapped[k];
        }
        if (j.mapped[0] || j.gone[0]) {
            done = true;
            /* Unblock the faulting game thread immediately, before bookkeeping. */
            done_ring();
            break;
        }
        if (!o2n_commit_rc_waits(j.rc[0])) {
            g_st.last_rc = j.rc[0];
            what = "mapping it";
            break;
        }
        /* No memory to map it into: make some (in_buf holds it meanwhile). */
        g_sw.going = true;
        g_sw.urgent = true;
        if (!ram_out()) {
            /* The file thread moves compressed chunks on, below ram_cap
               too: their pages give room. */
            uint64_t moved = __atomic_load_n(&g_st.z_on, __ATOMIC_ACQUIRE) +
                             __atomic_load_n(&g_st.forgot, __ATOMIC_ACQUIRE);
            __atomic_store_n(&g_sw.on_now, true, __ATOMIC_RELEASE);
            on_ring();
            for (int ms = 0; ms < 200 && __atomic_load_n(&g_st.z_on, __ATOMIC_ACQUIRE) +
                                                 __atomic_load_n(&g_st.forgot, __ATOMIC_ACQUIRE) ==
                                             moved;
                 ms++) {
                svcSleepThread(1000000);
            }
        }
    }
    if (!what && !done) {
        what = "no pause or no memory in 16 tries";
    }
    if (what) {
        in_failed(idx, what); /* the waiting thread gives up after its time */
    }
    uint32_t mapped_n = 0;
    mutexLock(&g_sw.lock);
    g_sw.busy_n = 0;
    for (uint32_t k = 0; k < j.n; k++) {
        g_sw.busy[k] = 0;
        if (j.gone[k]) {
            g_st.dropped++; /* no longer swapped */
        }
        if (!j.mapped[k]) {
            continue;
        }
        if (k == mapped_n) {
            mapped_n++;
        }
        if (!j.clean[k]) {
            z_drop(j.idx[k]);
            sd_drop(j.idx[k]);
        } else if (g_sw.z_at[j.idx[k]] != NONE) {
            zclean_add((uint64_t)pages_of(g_sw.zlen[j.idx[k]]) * PAGE);
        }
        if (k == 0 && write) {
            g_st.write_in++;
        }
        /* Wanted again soon after it went out: younger than the others for
           a while, so the next to go out are others. */
        uint32_t born = g_sw.epoch;
        if (k == 0) {
            uint32_t d = g_sw.epoch - g_sw.born[j.idx[k]];
            g_st.back_after[d <= 64 ? 0 : d <= 256 ? 1 : d <= 1024 ? 2 : 3]++;
            born += d <= SWAP_HOT_BATCHES ? SWAP_HOT_BONUS : 0;
        }
        g_sw.born[j.idx[k]] = born;
        if (pl[k].z_at != NONE) {
            g_st.in_z++;
        } else {
            g_st.in_sd++;
        }
        g_st.ahead += k > 0;
    }
    bool forget = __atomic_load_n(&g_sw.zclean_bytes, __ATOMIC_RELAXED) > g_sw.clean_cap;
    mutexUnlock(&g_sw.lock);
    g_sw.streams[slot].end = idx + (mapped_n ? mapped_n : 1);
    g_sw.streams[slot].window = win;
    g_sw.streams[slot].stamp = ++g_sw.stream_stamp;
    if (forget) {
        on_ring();
    }
}

/* o2n_commit_range's callers (O2nCommit swap_in): ask, then wait on swap_done
   for the chunk to be mapped or no longer swapped, asking again on timeout
   (1 ms). Any thread but the swap thread. */
static uint32_t ask_in(uint64_t idx)
{
    O2nCommit *c = &g_o2n_commit;
    if (bit(c->bitmap, idx) || !bit(c->swapped, idx)) {
        return 0;
    }
    bool ask = true;
    for (uint32_t steps = 0; steps < SWAP_GIVE_UP_STEPS; steps++) {
        if (ask) {
            /* A request still waiting in its slot is not posted again: the
               swap thread may be busy for a while (room for the chunk). */
            bool queued = false;
            for (uint32_t k = 0; k < SWAP_REQS && !queued; k++) {
                queued = __atomic_load_n(&g_sw.req[k], __ATOMIC_ACQUIRE) == idx + 1;
            }
            for (uint32_t k = 0; k < SWAP_REQS && !queued; k++) {
                uint64_t none = 0;
                queued = __atomic_compare_exchange_n(&g_sw.req[k], &none, idx + 1, false,
                                                     __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
            }
            __atomic_add_fetch(&c->swap_bell, 1, __ATOMIC_ACQ_REL);
            svcSignalToAddress(&c->swap_bell, SignalType_Signal, 0, 1);
            ask = false;
        }
        uint32_t done = __atomic_load_n(&c->swap_done, __ATOMIC_ACQUIRE);
        if (bit(c->bitmap, idx) || !bit(c->swapped, idx)) {
            return 0;
        }
        Result rc = svcWaitForAddress(&c->swap_done, ArbitrationType_WaitIfEqual, done,
                                      SWAP_WAIT_NS);
        if (rc == RC_TIMED_OUT) {
            ask = true;
        }
    }
    O2N_ERR("swap: chunk 0x%lx asked for (an SVC's buffer or a GPU block) did not come back in "
            "%u s",
            (unsigned long)addr_of(idx),
            (unsigned)(SWAP_GIVE_UP_STEPS * SWAP_WAIT_NS / 1000000000ull));
    return RC_TIMED_OUT;
}

/* --- the thread -------------------------------------------------------------------- */

static bool serve_requests(void)
{
    O2nCommit *c = &g_o2n_commit;
    bool any = false;
    uint64_t f = __atomic_exchange_n(&c->swap_fault, 0, __ATOMIC_ACQ_REL);
    if (f) {
        bool write = (f & O2N_COMMIT_SWAP_WRITE) != 0;
        f &= ~O2N_COMMIT_SWAP_WRITE;
        g_st.waits_in++;
        swap_in(f - 1, write);
        any = true;
    }
    for (uint32_t k = 0; k < SWAP_REQS; k++) {
        uint64_t r = __atomic_exchange_n(&g_sw.req[k], 0, __ATOMIC_ACQ_REL);
        if (r) {
            swap_in(r - 1, true);
            any = true;
        }
    }
    return any;
}

static void swap_main(void *arg)
{
    (void)arg;
    O2nCommit *c = &g_o2n_commit;
    while (g_sw.on) {
        uint32_t bell = __atomic_load_n(&c->swap_bell, __ATOMIC_ACQUIRE);
        if (serve_requests()) {
            continue;
        }
        if (want_out() && ram_out()) {
            continue;
        }
        svcWaitForAddress(&c->swap_bell, ArbitrationType_WaitIfEqual, bell, SWAP_IDLE_NS);
    }
}

/* The file thread: compressed chunks on to the file past ram_cap, and clean
   in-memory copies forgotten past clean_cap, while the swap thread goes on
   with the game's faults. */
static void on_main(void *arg)
{
    (void)arg;
    while (g_sw.on) {
        uint32_t bell = __atomic_load_n(&g_sw.on_bell, __ATOMIC_ACQUIRE);
        bool now = __atomic_exchange_n(&g_sw.on_now, false, __ATOMIC_ACQ_REL);
        if ((want_on() || now) && (z_forget() || z_on(now))) {
            continue;
        }
        bool was_going = g_sw.f_going;
        if (want_forget()) {
            /* Clean chunks written since they came back (commit_asm.s,
               unclean) still count in zclean_bytes until a collect: at the
               start of each forget run their dead copies go first and the
               count is made exact, so live copies are forgotten only when
               they really are past clean_cap. */
            if (!was_going) {
                mutexLock(&g_sw.lock);
                collect();
                mutexUnlock(&g_sw.lock);
            }
            if (want_forget() && z_forget()) {
                continue;
            }
            mutexLock(&g_sw.lock);
            collect();
            mutexUnlock(&g_sw.lock);
            if (want_forget() && z_forget()) {
                continue;
            }
        }
        svcWaitForAddress(&g_sw.on_bell, ArbitrationType_WaitIfEqual, bell, SWAP_IDLE_NS);
    }
}

/* The compressing helper: the second half of each batch out (ram_out). */
static void z_main(void *arg)
{
    (void)arg;
    for (;;) {
        semaphoreWait(&g_sw.z_go);
        zjob_run(g_sw.zjob);
        semaphoreSignal(&g_sw.z_done);
    }
}

/* A runtime thread of the swap on any of the application's cores, ideal
   core ideal (-3: the default one). */
static Result swap_thread(Thread *t, ThreadFunc fn, int ideal)
{
    Result rc = threadCreate(t, fn, NULL, NULL, SWAP_STACK, SWAP_PRIORITY, -2);
    if (R_SUCCEEDED(rc)) {
        svcSetThreadCoreMask(t->handle, ideal, SWAP_CORES);
        rc = threadStart(t);
    }
    return rc;
}

/* The range for compressed chunks, below the runtime's side range, kept
   from the game (o2n/gate.h lazy_zpool). Without it chunks go to the file
   as they are. */
static void zpool_start(void)
{
    uint64_t side = g_o2n_gate.lazy_side, base = side - O2N_SWAP_ZPOOL_SIZE;
    MemoryInfo mi = {0};
    u32 pi = 0;
    if (!side || base <= g_o2n_gate.lazy_alias || R_FAILED(svcQueryMemory(&mi, &pi, base)) ||
        mi.type != MemType_Unmapped || mi.addr + mi.size < side) {
        O2N_INFO("swap: no free range below the side range (0x%lx); chunks go to the file as "
                 "they are",
                 (unsigned long)side);
        return;
    }
    virtmemLock();
    VirtmemReservation *rv = virtmemAddReservation((void *)(uintptr_t)base, O2N_SWAP_ZPOOL_SIZE);
    virtmemUnlock();
    if (!rv) {
        O2N_INFO("swap: libnx virtmem reservation of the compressed range failed; chunks go to "
                 "the file as they are");
        return;
    }
    /* One page, mapped and given back: the compressed chunks need the
       kernel to map 4 KiB at a time. */
    uint32_t rc = o2n_commit_svc_map(base, PAGE);
    if (!rc) {
        *(volatile uint32_t *)(uintptr_t)base = 1;
        rc = o2n_commit_svc_unmap(base, PAGE);
    }
    if (rc || !runs_init(&g_sw.z, (uint32_t)(O2N_SWAP_ZPOOL_SIZE / PAGE))) {
        O2N_ERR("swap: the compressed range does not work (0x%x); chunks go to the file as "
                "they are",
                rc);
        virtmemLock();
        virtmemRemoveReservation(rv);
        virtmemUnlock();
        return;
    }
    g_sw.zbase = base;
    g_o2n_gate.lazy_zpool = base;
}

bool o2n_swap_start(const char *path, uint32_t mib, uint32_t ram_mib)
{
    O2nCommit *c = &g_o2n_commit;
    if (!mib) {
        return false;
    }
    if (!__atomic_load_n(&c->enabled, __ATOMIC_ACQUIRE)) {
        O2N_ERR("swap: needs lazy memory (memory = lazy); no swap");
        return false;
    }
    if (mib > O2N_SWAP_MIB_MAX) {
        mib = O2N_SWAP_MIB_MAX;
    }
    if (ram_mib < O2N_SWAP_RAM_MIB_MIN || ram_mib > O2N_SWAP_RAM_MIB_MAX) {
        ram_mib = O2N_SWAP_RAM_MIB_DEFAULT;
    }
    g_sw.ram_cap = (uint64_t)ram_mib << 20;
    g_sw.clean_cap = g_sw.ram_cap / 4 < Z_CLEAN_CAP ? g_sw.ram_cap / 4 : Z_CLEAN_CAP;
    const char *dev = "sdmc:";
    FsFileSystem *sd = fsdevGetDeviceFileSystem("sdmc");
    if (!sd || strncmp(path, dev, strlen(dev)) != 0) {
        O2N_ERR("swap: %s is not on the SD card; no swap", path);
        return false;
    }
    o2n_strlcpy(g_sw.path, path, sizeof(g_sw.path));
    const char *fpath = path + strlen(dev);
    g_sw.chunk = 1ull << c->shift;
    g_sw.chunk_pages = (uint32_t)(g_sw.chunk / PAGE);
    g_sw.nchunks = c->cap >> c->shift;
    uint64_t size = (uint64_t)mib << 20;
    size -= size % g_sw.chunk;

    u64 t0 = armGetSystemTick();
    Result rc = fsFsOpenFile(sd, fpath, FsOpenMode_Read | FsOpenMode_Write, &g_sw.file);
    s64 have = -1;
    if (R_SUCCEEDED(rc) && (R_FAILED(fsFileGetSize(&g_sw.file, &have)) || (u64)have != size)) {
        fsFileClose(&g_sw.file);
        fsFsDeleteFile(sd, fpath);
        rc = MAKERESULT(Module_Libnx, LibnxError_NotFound);
    }
    bool made = false;
    if (R_FAILED(rc)) {
        rc = fsFsCreateFile(sd, fpath, (s64)size, 0);
        if (R_SUCCEEDED(rc)) {
            rc = fsFsOpenFile(sd, fpath, FsOpenMode_Read | FsOpenMode_Write, &g_sw.file);
        }
        made = true;
    }
    if (R_FAILED(rc)) {
        O2N_ERR("swap: %s (%lu MiB): 0x%x; no swap", path, (unsigned long)(size >> 20), rc);
        return false;
    }
    uint64_t words = (g_sw.nchunks + 63) / 64;
    c->swapped = (uint64_t *)calloc(words, sizeof(uint64_t));
    g_sw.z_at = (uint32_t *)malloc(g_sw.nchunks * sizeof(uint32_t));
    g_sw.sd_at = (uint32_t *)malloc(g_sw.nchunks * sizeof(uint32_t));
    g_sw.zlen = (uint32_t *)calloc(g_sw.nchunks, sizeof(uint32_t));
    g_sw.born = (uint32_t *)calloc(g_sw.nchunks, sizeof(uint32_t));
    g_sw.packed = (uint64_t *)calloc(words, sizeof(uint64_t));
    c->clean = (uint64_t *)calloc(words, sizeof(uint64_t));
    g_sw.out_buf = (uint8_t *)aligned_alloc(0x1000, SWAP_BATCH * g_sw.chunk);
    g_sw.wr_buf = (uint8_t *)aligned_alloc(0x1000, SWAP_BATCH * g_sw.chunk);
    g_sw.on_buf = (uint8_t *)aligned_alloc(0x1000, SWAP_BATCH * g_sw.chunk);
    g_sw.in_buf = (uint8_t *)aligned_alloc(0x1000, SWAP_AHEAD * g_sw.chunk);
    g_sw.z_buf = (uint8_t *)aligned_alloc(0x1000, SWAP_AHEAD_FILE * g_sw.chunk);
    if (!c->swapped || !c->clean || !g_sw.z_at || !g_sw.sd_at || !g_sw.zlen || !g_sw.born ||
        !g_sw.packed ||
        !g_sw.out_buf || !g_sw.wr_buf || !g_sw.on_buf || !g_sw.in_buf || !g_sw.z_buf ||
        !runs_init(&g_sw.sd, (uint32_t)(size / PAGE))) {
        O2N_ERR("swap: out of memory for its bookkeeping; no swap");
        fsFileClose(&g_sw.file);
        c->swapped = NULL;
        c->clean = NULL;
        return false;
    }
    memset(g_sw.z_at, 0xff, g_sw.nchunks * sizeof(uint32_t));
    memset(g_sw.sd_at, 0xff, g_sw.nchunks * sizeof(uint32_t));
    mutexInit(&g_sw.lock);
    semaphoreInit(&g_sw.z_go, 0);
    semaphoreInit(&g_sw.z_done, 0);
    zpool_start();
    c->writable = writable;
    c->swap_in = ask_in;
    g_sw.oom_seen = __atomic_load_n(&c->oom_waits, __ATOMIC_RELAXED);
    g_sw.collected = armGetSystemTick();
    g_sw.on = true;
    /* The helper prefers core 2, which the game's threads leave idle while
       they wait for the swap; without it the swap thread compresses all. */
    g_sw.helper = R_SUCCEEDED(swap_thread(&g_sw.z_thread, z_main, 2));
    rc = swap_thread(&g_sw.on_thread, on_main, -3);
    if (R_SUCCEEDED(rc)) {
        rc = swap_thread(&g_sw.thread, swap_main, -3); /* keep the ideal core */
    }
    if (R_FAILED(rc)) {
        O2N_ERR("swap: thread: 0x%x; no swap", rc);
        g_sw.on = false;
        c->swap_in = NULL;
        return false;
    }
    /* The swap makes room in the end: an SVC's buffer waits for it (a 44 MiB
       RomFS read found too little in 2 s and the game stopped). */
    c->oom_tries = SWAP_OOM_TRIES;
    O2N_INFO("swap: %s, %lu MiB%s in %lu ms; chunks of %lu KiB go out below %lu MiB free, "
             "compressed into 0x%lx+0x%lx up to %u MiB, then on to the file",
             path, (unsigned long)(size >> 20), made ? ", made" : "",
             (unsigned long)ms(armTicksToNs(armGetSystemTick() - t0)),
             (unsigned long)(g_sw.chunk >> 10), (unsigned long)(SWAP_LOW >> 20),
             (unsigned long)g_sw.zbase, (unsigned long)(g_sw.zbase ? O2N_SWAP_ZPOOL_SIZE : 0),
             ram_mib);
    return true;
}

void o2n_swap_log_status(bool final)
{
    static uint64_t last_out, last_in, last_on;
    uint64_t out = g_st.z_out + g_st.raw_out, in = g_st.in_z + g_st.in_sd;
    if (!g_sw.z_at || (!final && out == last_out && in == last_in && g_st.z_on == last_on)) {
        return;
    }
    last_out = out;
    last_in = in;
    last_on = g_st.z_on;
    uint64_t kib = g_sw.chunk >> 10;
    O2N_INFO("swap: out %lu MiB: %lu MiB compressed to %lu MiB, %lu MiB to the file as it is; "
             "%lu MiB moved on to the file",
             (unsigned long)(out * kib >> 10), (unsigned long)(g_st.z_out * kib >> 10),
             (unsigned long)(g_st.z_bytes >> 20), (unsigned long)(g_st.raw_out * kib >> 10),
             (unsigned long)(g_st.z_on * kib >> 10));
    O2N_INFO("swap: compressed in memory %lu MiB (peak %lu), file %lu of %lu MiB used; read back "
             "%lu MiB from memory, %lu MiB from the file (%lu by faults, %lu read ahead)",
             (unsigned long)(g_sw.zbytes >> 20), (unsigned long)(g_st.z_peak >> 20),
             (unsigned long)((uint64_t)(g_sw.sd.n - g_sw.sd.nfree) * PAGE >> 20),
             (unsigned long)((uint64_t)g_sw.sd.n * PAGE >> 20),
             (unsigned long)(g_st.in_z * kib >> 10), (unsigned long)(g_st.in_sd * kib >> 10),
             (unsigned long)g_st.waits_in, (unsigned long)g_st.ahead);
    O2N_INFO("swap: ms compressing %lu, decompressing %lu, writing %lu, reading %lu; %lu pauses; "
             "%lu MiB no longer wanted; room asked for %lu times, not made %lu",
             (unsigned long)ms(g_st.pack_ns), (unsigned long)ms(g_st.unpack_ns),
             (unsigned long)ms(g_st.write_ns), (unsigned long)ms(g_st.read_ns),
             (unsigned long)g_st.pauses, (unsigned long)(g_st.dropped * kib >> 10),
             (unsigned long)g_st.room_asked, (unsigned long)g_st.room_failed);
    O2N_INFO("swap: passed over %lu, refused by the kernel %lu, file full %lu, collected %lu, "
             "no memory for a compressed chunk %lu; failed %lu out, %lu in (last 0x%x)%s",
             (unsigned long)g_st.kept, (unsigned long)g_st.refused, (unsigned long)g_st.full,
             (unsigned long)g_st.gc, (unsigned long)g_st.z_nomem, (unsigned long)g_st.failed_out,
             (unsigned long)g_st.failed_in, g_st.last_rc, final ? "; final" : "");
    O2N_INFO("swap: faults read back chunks that went out %lu MiB ago or less: %lu, %lu MiB: "
             "%lu, %lu MiB: %lu, more: %lu; %lu reads of the file; %lu out again unchanged, "
             "%lu copies given back (%lu MiB clean in memory, %lu read back writable)",
             (unsigned long)(64 * SWAP_BATCH * kib >> 10), (unsigned long)g_st.back_after[0],
             (unsigned long)(256 * SWAP_BATCH * kib >> 10), (unsigned long)g_st.back_after[1],
             (unsigned long)(1024 * SWAP_BATCH * kib >> 10), (unsigned long)g_st.back_after[2],
             (unsigned long)g_st.back_after[3], (unsigned long)g_st.sd_reads,
             (unsigned long)g_st.reused, (unsigned long)g_st.forgot,
             (unsigned long)(__atomic_load_n(&g_sw.zclean_bytes, __ATOMIC_RELAXED) >> 20),
             (unsigned long)g_st.write_in);
    O2N_INFO("swap: %lu chunks did not shrink (%lu of them stayed in memory); to the file as "
             "they were for want of room: %lu, and %lu batches with no run",
             (unsigned long)g_st.z_nosave, (unsigned long)g_st.z_stayed,
             (unsigned long)g_st.z_noroom, (unsigned long)g_st.z_norun);
}
