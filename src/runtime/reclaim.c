/* Memory reclaim: gives back all-zero pages of the game's heap when the
   process runs short. See o2n/reclaim.h. Runtime threads only. */

#include <switch.h>

#include <malloc.h>

#include <stdlib.h>
#include <string.h>

#include "o2n/commit.h"
#include "o2n/commit_boot.h"
#include "o2n/gate.h"
#include "o2n/log.h"
#include "o2n/boot.h"
#include "o2n/gfx.h"
#include "o2n/giveback.h"
#include "o2n/loader.h"
#include "o2n/reclaim.h"
#include "o2n/swap.h"

/* A pass runs when less than this is free in the process. The NVN service
   keeps 128 MiB free for the game's own heap when it maps GPU memory
   (GPU_MAP_HEADROOM), so this leaves room for GPU memory on top. */
#define RECLAIM_BELOW (512ull << 20)
/* At most this much per pass, and passes at least this far apart (ns). */
#define RECLAIM_MAX_PASS (512ull << 20)
#define RECLAIM_EVERY_NS (2000ull * 1000000ull)
#define RECLAIM_NOW_EVERY_NS (250ull * 1000000ull)
/* Runs shorter than this many pages are left: each run the kernel unmaps
   splits its memory blocks, which come from the title's system resource. */
#define RECLAIM_MIN_PAGES 4
/* Stop when the system resource has less than this left. */
#define RECLAIM_RESOURCE_SPARE (8ull << 20)
/* The game is paused at most this long at a time (ns), and runs at least
   this long between two pauses of a pass. A background pass (the supervisor's,
   with more than RECLAIM_URGENT free) uses the short pause and the long gap,
   so a frame sees at most one pause: with 8 ms pauses 2 ms apart a pass of
   four to six pauses fell into one frame, which then took 104-190 ms
   (a pass every ~60 frames). */
#define RECLAIM_PAUSE_NS (8ull * 1000000ull)
#define RECLAIM_GAP_NS (2ull * 1000000ull)
#define RECLAIM_BG_PAUSE_NS (4ull * 1000000ull)
#define RECLAIM_BG_GAP_NS (25ull * 1000000ull)
/* Below this free, the supervisor's pass runs as before: at the supervisor's
   priority and with the long pauses. */
#define RECLAIM_URGENT (256ull << 20)
/* A pass for a failed map wants at least this much on top. */
#define RECLAIM_OOM_WANT (128ull << 20)
/* The short spacing below RECLAIM_URGENT only after a pass that gave back
   at least this much. */
#define RECLAIM_NOW_WORTH (32ull << 20)
/* With swap active, free memory stays around 256..320 MiB (below
   RECLAIM_BELOW): only start periodic zero-page scans below RECLAIM_SWAP_BELOW,
   and back off once passes find less than RECLAIM_SWAP_WORTH. */
#define RECLAIM_SWAP_BELOW (192ull << 20)
#define RECLAIM_SWAP_WORTH (8ull << 20)
#define RECLAIM_SWAP_BACKOFF_NS (30000ull * 1000000ull)
#define RECLAIM_SWAP_NOW_NS (5000ull * 1000000ull)
/* A background pass prescans at this priority, below the game's threads
   (its main thread runs at 44), on any of the application's cores: the
   supervisor (priority 24, core 0, the core the game pins its main thread
   to) read up to 1 GiB while the game waited for that core. */
#define RECLAIM_SCAN_PRIORITY 0x3B
#define RECLAIM_SCAN_CORES 0x7
#define RECLAIM_MAX_RUNS 16384
/* A prescan reads at most this many chunks (1 GiB at 64 KiB); the next one
   goes on from there. */
#define RECLAIM_SCAN_CHUNKS 16384

typedef struct {
    uint64_t addr, size;
} Run;

static Run g_runs[RECLAIM_MAX_RUNS];
static uint32_t g_nruns;
static uint64_t g_run_bytes;
static uint64_t *g_skip;    /* one bit per chunk: in a pool or named by an SVC in flight */
static size_t g_skip_words;
static uint64_t g_cursor; /* chunk index the next prescan starts at */
static uint32_t g_busy;
static uint32_t g_pause_lock;
static bool g_ready;
static u64 g_last_pass, g_last_now;
static uint64_t g_last_got; /* given back by the supervisor's last pass */
static uint32_t g_refused_told; /* O2N_GATE_REFUSED_* reasons logged */
/* The least free memory seen at a tick (every supervisor tick: 100 ms, 5 ms
   while a freeze profile samples), since the last status line and in the
   run, and the frames presented by then. The reclaim lines only showed it
   at a pass (at most every 2 s). */
static uint64_t g_low_win = UINT64_MAX, g_low_run = UINT64_MAX;
static uint32_t g_low_win_frame, g_low_run_frame;
/* The runtime heap (O2N_LAUNCHER_HEAP): the most malloc took from it at a
   tick (newlib keeps no peak), at most every 100 ms; logged when it grew. */
#define HEAP_SAMPLE_NS 100000000ull
static uint64_t g_heap_most, g_heap_logged;
static u64 g_heap_sampled;

static struct {
    uint64_t passes, bytes, runs, busy, not_zero, failed, skipped, refused, pauses;
    uint64_t oom_passes; /* passes for a game thread waiting after a failed map */
    uint64_t pause_ns_max;
    uint64_t pause_ns_total;
    uint64_t last_bytes;
    uint32_t last_rc;
    bool bg_noted;
    /* The game's own memory (own-memory reclaims): runs given back, kept by the
       kernel, written meanwhile, failed unmaps, left out (a pool or an SVC
       names them), batches that left them all out (too many pools or SVC
       ranges), bytes given back. */
    uint64_t own_runs, own_busy, own_not_zero, own_failed, own_skipped, own_refused, own_bytes;
    /* The data finalized pools left (o2n/giveback.h O2nGbKeep): runs given
       back, bytes, runs forgotten because their bytes changed or they are no
       plain memory any more, failed unmaps, runs left (a live pool or an SVC
       names them), batches that could not check them (too many pools or SVC
       ranges) or found the list busy. */
    uint64_t kept_runs, kept_bytes, kept_changed, kept_busy, kept_failed, kept_skipped,
        kept_refused, kept_locked;
    /* Of those given back, runs the game had made a pool over again (only
       for a map that failed), and runs left because of that. */
    uint64_t kept_reused_runs, kept_reused_left;
} g_stat;

void o2n_pause_lock(void)
{
    while (__atomic_exchange_n(&g_pause_lock, 1, __ATOMIC_ACQUIRE)) {
        svcSleepThread(1000000);
    }
}

void o2n_pause_unlock(void)
{
    __atomic_store_n(&g_pause_lock, 0, __ATOMIC_RELEASE);
}

static uint64_t free_bytes(void)
{
    u64 used = 0, total = 0;
    svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    return total > used ? total - used : 0;
}

static uint64_t resource_left(void)
{
    u64 size = 0, used = 0;
    svcGetInfo(&size, InfoType_SystemResourceSizeTotal, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&used, InfoType_SystemResourceSizeUsed, CUR_PROCESS_HANDLE, 0);
    return size > used ? size - used : 0;
}

static void skip_range(void *ctx, uint64_t addr, uint64_t size)
{
    (void)ctx;
    const O2nCommit *c = &g_o2n_commit;
    uint64_t limit = c->limit;
    if (!size || addr >= c->base + limit || addr + size <= c->base || addr + size < addr) {
        return;
    }
    uint64_t lo = addr > c->base ? addr - c->base : 0;
    uint64_t hi = addr + size - c->base;
    if (hi > limit) {
        hi = limit;
    }
    for (uint64_t idx = lo >> c->shift; idx <= (hi - 1) >> c->shift; idx++) {
        g_skip[idx / 64] |= 1ull << (idx % 64);
    }
}

static bool skipped(uint64_t addr)
{
    uint64_t idx = (addr - g_o2n_commit.base) >> g_o2n_commit.shift;
    return (g_skip[idx / 64] >> (idx % 64)) & 1;
}

static void add_run(void *ctx, uint64_t addr, uint64_t size)
{
    (void)ctx;
    if (g_nruns < RECLAIM_MAX_RUNS) {
        g_runs[g_nruns].addr = addr;
        g_runs[g_nruns].size = size;
        g_nruns++;
        g_run_bytes += size;
    }
}

/* What the last prescan saw (logged with the pass). */
static struct {
    uint64_t want, chunks, pooled, zero_pages, unread, queries;
} g_scan;

/* The memory block the last QueryMemory of the prescan returned, and
   whether its pages may be read. */
static uint64_t g_block_lo, g_block_hi;
static bool g_block_readable;

/* The prescan reads only pages that QueryMemory shows mapped (Normal),
   readable and with no attribute (not locked by an IPC request), one call
   per memory block. A page of a chunk with holes used to be read and fault,
   resolved by the exception entry's fix-up: one exception round trip per
   unmapped page, and a wait for the user exception slot, which a game
   thread waiting for memory after a failed map holds for up to 2 s
   (commit_asm.s), while it waits for this very pass. The reads still go
   through o2n_safe_all_zero for a page locked after the query. */
static int scan_all_zero(const void *p, size_t n)
{
    uint64_t a = (uint64_t)(uintptr_t)p;
    if (a < g_block_lo || a + n > g_block_hi) {
        MemoryInfo mi;
        u32 pi;
        g_scan.queries++;
        if (R_FAILED(svcQueryMemory(&mi, &pi, a))) {
            g_block_lo = g_block_hi = 0;
            g_scan.unread++;
            return 0;
        }
        g_block_lo = mi.addr;
        g_block_hi = mi.addr + mi.size;
        g_block_readable = mi.type == 0x05 /* Normal */ && (mi.perm & Perm_R) && mi.attr == 0;
        if (a < g_block_lo || a + n > g_block_hi) {
            g_block_lo = g_block_hi = 0;
            g_scan.unread++;
            return 0;
        }
    }
    if (!g_block_readable) {
        g_scan.unread++;
        return 0;
    }
    return o2n_safe_all_zero(p, n);
}

static bool scan_chunk(void *ctx, uint64_t addr)
{
    (void)ctx;
    if (skipped(addr)) {
        g_scan.pooled++;
        return true;
    }
    g_scan.chunks++;
    int32_t z = o2n_commit_zero_runs(&g_o2n_commit, addr, RECLAIM_MIN_PAGES, scan_all_zero,
                                     add_run, NULL);
    if (z > 0) {
        g_scan.zero_pages += (uint64_t)z;
    }
    return g_nruns < RECLAIM_MAX_RUNS && g_run_bytes < g_scan.want &&
           g_scan.chunks < RECLAIM_SCAN_CHUNKS;
}

/* The game's own memory: what it maps itself with MapPhysicalMemory, in the
   alias region below the runtime's side range (o2n/gate.h lazy_side). A
   title that maps all of its memory this way has no lazy heap, so the scan
   above reads nothing (one title: 0 MiB in 37 passes, with 3.2 GiB mapped
   by the game). Each prescan also counts the all-zero 64 KiB chunks of that
   memory outside the NVN pools and outside what the pools gave back
   (o2n/giveback.h), as far as RECLAIM_SCAN_CHUNKS allows, going on from
   where the last one stopped. They are counted only, not given back: the
   count says what giving them back would gain. */
#define OWN_CHUNK O2N_GB_CHUNK
#define OWN_PAGE 0x1000ull
#define OWN_MAX_SPANS O2N_NVN_MAX_POOLS

/* Runs given back at once are at most this long (the pass reads a run again
   while the game is paused). */
#define OWN_RUN_MAX (16 * OWN_CHUNK)

static Run g_spans[OWN_MAX_SPANS];
static uint32_t g_nspans;
static bool g_spans_full;
static bool g_own_on; /* own-memory reclaims, after their self-test */
static uint64_t g_own_lo, g_own_hi, g_own_cursor;
static struct {
    uint64_t read, pooled, out, unread, zero, queries;
    bool too_many_pools;
} g_own;

static void own_range(void)
{
    u64 alias = 0, size = 0;
    if (R_FAILED(svcGetInfo(&alias, InfoType_AliasRegionAddress, CUR_PROCESS_HANDLE, 0)) ||
        R_FAILED(svcGetInfo(&size, InfoType_AliasRegionSize, CUR_PROCESS_HANDLE, 0)) || !size) {
        return;
    }
    uint64_t hi = alias + size;
    if (g_o2n_gate.lazy) {
        hi = g_o2n_gate.lazy_zpool  ? g_o2n_gate.lazy_zpool
             : g_o2n_gate.lazy_side ? g_o2n_gate.lazy_side
                                    : g_o2n_gate.lazy_base;
    }
    g_own_lo = (alias + OWN_CHUNK - 1) & ~(OWN_CHUNK - 1);
    g_own_hi = hi & ~(OWN_CHUNK - 1);
    if (g_own_hi <= g_own_lo) {
        g_own_lo = g_own_hi = 0;
    }
}

static void add_span(void *ctx, uint64_t addr, uint64_t size)
{
    (void)ctx;
    if (g_nspans < OWN_MAX_SPANS) {
        g_spans[g_nspans].addr = addr;
        g_spans[g_nspans].size = size;
        g_nspans++;
    } else {
        g_spans_full = true;
    }
}

static int span_cmp(const void *a, const void *b)
{
    uint64_t x = ((const Run *)a)->addr, y = ((const Run *)b)->addr;
    return x < y ? -1 : x > y;
}

/* The pools' spans, sorted and merged. False if there are too many. */
static bool own_spans(void)
{
    g_nspans = 0;
    g_spans_full = false;
    o2n_nvn_pool_spans(add_span, NULL);
    if (g_spans_full) {
        return false;
    }
    qsort(g_spans, g_nspans, sizeof(Run), span_cmp);
    uint32_t n = 0;
    for (uint32_t i = 0; i < g_nspans; i++) {
        uint64_t end = g_spans[i].addr + g_spans[i].size;
        if (n && g_spans[i].addr <= g_spans[n - 1].addr + g_spans[n - 1].size) {
            if (end > g_spans[n - 1].addr + g_spans[n - 1].size) {
                g_spans[n - 1].size = end - g_spans[n - 1].addr;
            }
        } else {
            g_spans[n++] = g_spans[i];
        }
    }
    g_nspans = n;
    return true;
}

/* True if [addr, addr + size) overlaps a pool. */
static bool in_spans(uint64_t addr, uint64_t size)
{
    uint32_t lo = 0, hi = g_nspans;
    while (lo < hi) { /* the first span that ends after addr */
        uint32_t mid = (lo + hi) / 2;
        if (g_spans[mid].addr + g_spans[mid].size <= addr) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo < g_nspans && g_spans[lo].addr < addr + size;
}

/* 1 if the chunk reads all zero, 0 if not, -1 if a page could not be read. */
static int own_chunk_zero(uint64_t addr)
{
    for (uint64_t off = 0; off < OWN_CHUNK; off += OWN_PAGE) {
        int z = o2n_safe_all_zero((const void *)(uintptr_t)(addr + off), OWN_PAGE);
        if (z != 1) {
            return z;
        }
    }
    return 1;
}

/* With own-memory reclaims: consecutive all-zero chunks become runs of at most
   OWN_RUN_MAX for the pass, while there is room and the pass wants more. */
static uint64_t g_own_run, g_own_run_size;

static void own_run_end(void)
{
    if (g_own_run_size && g_nruns < RECLAIM_MAX_RUNS && g_run_bytes < g_scan.want) {
        add_run(NULL, g_own_run, g_own_run_size);
    }
    g_own_run_size = 0;
}

static void own_run_add(uint64_t c)
{
    if (!g_own_on) {
        return;
    }
    if (g_own_run_size && (g_own_run + g_own_run_size != c || g_own_run_size >= OWN_RUN_MAX)) {
        own_run_end();
    }
    if (!g_own_run_size) {
        g_own_run = c;
    }
    g_own_run_size += OWN_CHUNK;
}

/* Reads [from, to) of the game's own memory, at most *budget chunks. Returns
   where it stopped (to if it got there). */
static uint64_t own_scan_part(uint64_t from, uint64_t to, uint32_t *budget)
{
    uint64_t at = from;
    while (at < to && *budget) {
        MemoryInfo mi;
        u32 pi;
        g_own.queries++;
        if (R_FAILED(svcQueryMemory(&mi, &pi, at)) || mi.addr + mi.size <= at) {
            return to;
        }
        uint64_t bend = mi.addr + mi.size < to ? mi.addr + mi.size : to;
        if (mi.type == 0x05 /* Normal: MapPhysicalMemory's */ && mi.perm == Perm_Rw &&
            mi.attr == 0) {
            uint64_t c = (at + OWN_CHUNK - 1) & ~(OWN_CHUNK - 1);
            for (; c + OWN_CHUNK <= bend; c += OWN_CHUNK) {
                if (!*budget) {
                    return c;
                }
                (*budget)--;
                if (in_spans(c, OWN_CHUNK)) {
                    g_own.pooled += OWN_CHUNK;
                    own_run_end();
                    continue;
                }
                if (o2n_gb_is_out(&g_o2n_gb, c)) {
                    g_own.out += OWN_CHUNK;
                    own_run_end();
                    continue;
                }
                g_own.read += OWN_CHUNK;
                int z = own_chunk_zero(c);
                if (z < 0) {
                    g_own.unread += OWN_CHUNK;
                } else if (z) {
                    g_own.zero += OWN_CHUNK;
                    own_run_add(c);
                    continue;
                }
                own_run_end();
            }
        }
        own_run_end();
        at = mi.addr + mi.size;
    }
    return at < to ? at : to;
}

static void own_scan(void)
{
    memset(&g_own, 0, sizeof(g_own));
    if (!g_own_hi) {
        return;
    }
    if (!own_spans()) {
        g_own.too_many_pools = true;
        return;
    }
    uint32_t budget = RECLAIM_SCAN_CHUNKS;
    uint64_t start = g_own_cursor >= g_own_lo && g_own_cursor < g_own_hi ? g_own_cursor : g_own_lo;
    g_own_run_size = 0;
    uint64_t at = own_scan_part(start, g_own_hi, &budget);
    if (at >= g_own_hi && budget && start > g_own_lo) {
        at = own_scan_part(g_own_lo, start, &budget);
    }
    own_run_end();
    g_own_cursor = at >= g_own_hi ? g_own_lo : at;
}

/* While the game is paused (batch): the ranges SVCs in flight name, for the
   own runs (the lazy heap's go into g_skip). */
#define OWN_MAX_HELD 512
static Run g_held_own[OWN_MAX_HELD];
static uint32_t g_nheld_own;
static bool g_held_full;

static void held_range(void *ctx, uint64_t addr, uint64_t size)
{
    skip_range(ctx, addr, size);
    if (!g_own_on || !size) {
        return;
    }
    if (g_nheld_own < OWN_MAX_HELD) {
        g_held_own[g_nheld_own].addr = addr;
        g_held_own[g_nheld_own].size = size;
        g_nheld_own++;
    } else {
        g_held_full = true;
    }
}

static bool held_by_svc(uint64_t addr, uint64_t size)
{
    for (uint32_t i = 0; i < g_nheld_own; i++) {
        const Run *h = &g_held_own[i];
        if (h->addr < addr + size && addr < h->addr + h->size) {
            return true;
        }
    }
    return false;
}

/* Runs of zero pages outside the pools, while the game runs (a page may be
   written after this; the pass checks again with the page read-only). Goes
   on from where the last one stopped. */
static void prescan(uint64_t want)
{
    g_nruns = 0;
    g_run_bytes = 0;
    memset(&g_scan, 0, sizeof(g_scan));
    g_scan.want = want;
    g_block_lo = g_block_hi = 0; /* the memory map changed since the last prescan */
    memset(g_skip, 0, g_skip_words * sizeof(uint64_t));
    o2n_nvn_pool_spans(skip_range, NULL);
    o2n_commit_scan(&g_o2n_commit, &g_cursor, scan_chunk, NULL);
    own_scan();
}

static void log_scan(void)
{
    O2N_INFO("memory reclaim: last scan read %lu chunks (%lu in NVN pools passed over; %lu pages "
             "not mapped or not readable, %lu memory queries): %lu MiB in all-zero pages, %lu "
             "MiB of them in %u runs of %u pages or more (wanted %lu MiB)",
             (unsigned long)g_scan.chunks, (unsigned long)g_scan.pooled,
             (unsigned long)g_scan.unread, (unsigned long)g_scan.queries,
             (unsigned long)((g_scan.zero_pages * O2N_COMMIT_PAGE) >> 20),
             (unsigned long)(g_run_bytes >> 20), g_nruns, RECLAIM_MIN_PAGES,
             (unsigned long)(g_scan.want >> 20));
    if (g_own.too_many_pools) {
        O2N_INFO("memory reclaim: the game's own memory was not read (more than %u NVN pools)",
                 OWN_MAX_SPANS);
    } else if (g_own.read || g_own.pooled || g_own.out) {
        O2N_INFO_LONG("memory reclaim: the game's own memory (MapPhysicalMemory): the last scan read "
                 "%lu MiB outside the NVN pools (%lu MiB in pools passed over, %lu MiB given "
                 "back already, %lu MiB not readable, %lu memory queries): %lu MiB in all-zero "
                 "64 KiB chunks (%s)",
                 (unsigned long)(g_own.read >> 20), (unsigned long)(g_own.pooled >> 20),
                 (unsigned long)(g_own.out >> 20), (unsigned long)(g_own.unread >> 20),
                 (unsigned long)g_own.queries, (unsigned long)(g_own.zero >> 20),
                 g_own_on ? "own-memory reclaims: given back" : "counted, not given back");
    }
    if (g_own_on) {
        O2N_INFO_LONG("memory reclaim: own memory: %lu MiB of the game's own memory given back in all "
                 "(%lu runs; %lu kept by the kernel, %lu written meanwhile, %lu failed unmaps, "
                 "%lu in a pool or named by an SVC, %lu left out by a batch that could not list "
                 "them); %lu chunks touched and mapped again so far (all give-backs)",
                 (unsigned long)(g_stat.own_bytes >> 20), (unsigned long)g_stat.own_runs,
                 (unsigned long)g_stat.own_busy, (unsigned long)g_stat.own_not_zero,
                 (unsigned long)g_stat.own_failed, (unsigned long)g_stat.own_skipped,
                 (unsigned long)g_stat.own_refused,
                 (unsigned long)__atomic_load_n(&g_o2n_gb.faults, __ATOMIC_RELAXED));
        if (g_stat.kept_runs || g_stat.kept_changed || g_stat.kept_busy || g_stat.kept_failed ||
            g_stat.kept_refused || g_stat.kept_locked || g_stat.kept_reused_left) {
            O2N_INFO_LONG("memory reclaim: data finalized pools left: %lu MiB given back in all "
                          "(%lu runs, %lu of them made over again before, for a map that "
                          "failed; %lu passed over because a pool was made over them again; "
                          "%lu forgotten because their bytes changed, %lu because "
                          "they are no plain memory now, %lu failed unmaps, %lu passed over in "
                          "a live pool or named by an SVC, %lu batches that could not check "
                          "them, %lu that found the list busy)",
                          (unsigned long)(g_stat.kept_bytes >> 20),
                          (unsigned long)g_stat.kept_runs, (unsigned long)g_stat.kept_reused_runs,
                          (unsigned long)g_stat.kept_reused_left,
                          (unsigned long)g_stat.kept_changed,
                          (unsigned long)g_stat.kept_busy, (unsigned long)g_stat.kept_failed,
                          (unsigned long)g_stat.kept_skipped, (unsigned long)g_stat.kept_refused,
                          (unsigned long)g_stat.kept_locked);
        }
    }
}

static bool plain(uint64_t addr, uint64_t size)
{
    MemoryInfo mi;
    u32 pi;
    if (R_FAILED(svcQueryMemory(&mi, &pi, addr))) {
        return false;
    }
    return mi.type == 0x05 /* Normal: MapPhysicalMemory's (self-test) */ &&
           mi.perm == Perm_Rw && mi.attr == 0 && mi.addr <= addr &&
           addr + size <= mi.addr + mi.size;
}

static uint32_t protect(uint64_t addr, uint64_t size, bool writable)
{
    return svcSetMemoryPermission((void *)(uintptr_t)addr, size, writable ? Perm_Rw : Perm_R);
}

/* Plain reads: the range was checked mapped and readable, and nothing can
   unmap it meanwhile. A fault here would wait for the user exception slot,
   which a paused game thread may hold. */
static int plain_all_zero(const void *p, size_t n)
{
    const volatile uint64_t *w = p;
    for (size_t i = 0; i < n / 8; i++) {
        if (w[i]) {
            return 0;
        }
    }
    return 1;
}

static const O2nReclaimOps k_ops = {plain, protect, o2n_commit_svc_unmap, plain_all_zero};

const O2nReclaimOps *o2n_reclaim_ops(void)
{
    return &k_ops;
}

/* With the game paused (batch): gives back the data finalized pools left
   (o2n/giveback.h O2nGbKeep), oldest first from run *next, until want is met
   or the time is up. A run a live pool covers or an SVC names stays noted;
   one whose bytes changed, or that is no plain memory any more, is forgotten
   (the game uses that memory again); a failed unmap leaves it noted. A run
   the game made a pool over again before (o2n/giveback.h reused) goes only
   with reused (a map failed): the game makes its pools again over what it
   left, and such a pool would read zero. Returns 1 if runs are left to try,
   2 if the list was busy (the service thread notes a pool), 0 if not. */
static int kept_batch(uint32_t *next, uint64_t want, uint64_t *got, u64 t0, uint64_t pause_ns,
                      bool reused)
{
    if (!o2n_nvn_kept_trylock()) {
        g_stat.kept_locked++;
        return 2;
    }
    O2nGbKeep *k = &g_o2n_gb_keep;
    uint32_t i = *next;
    int more = 0;
    while (i < k->n && *got < want) {
        const O2nGbKept e = k->e[i];
        if (in_spans(e.addr, e.size) || held_by_svc(e.addr, e.size)) {
            g_stat.kept_skipped++;
            i++;
            continue;
        }
        bool was_reused = o2n_gb_kept_reused(k, &g_o2n_gb, e.addr, e.size);
        if (was_reused && !reused) {
            g_stat.kept_reused_left++;
            i++;
            continue;
        }
        switch (o2n_gb_reclaim_kept(k, &g_o2n_gb, &e, &k_ops, o2n_gb_hash)) {
        case O2N_RECLAIM_DONE:
            *got += e.size;
            g_stat.kept_runs++;
            g_stat.kept_reused_runs += was_reused;
            g_stat.kept_bytes += e.size;
            o2n_nvn_kept_given(e.size);
            o2n_gb_keep_remove(k, &g_o2n_gb, i);
            break;
        case O2N_RECLAIM_NOT_ZERO:
            g_stat.kept_changed++;
            o2n_gb_keep_remove(k, &g_o2n_gb, i);
            break;
        case O2N_RECLAIM_BUSY:
            g_stat.kept_busy++;
            o2n_gb_keep_remove(k, &g_o2n_gb, i);
            break;
        case O2N_RECLAIM_FAILED:
            g_stat.kept_failed++;
            i++;
            break;
        }
        if (armTicksToNs(armGetSystemTick() - t0) >= pause_ns) {
            more = i < k->n && *got < want;
            break;
        }
    }
    o2n_nvn_kept_unlock();
    *next = i;
    return more;
}

/* The game's threads, paused for a batch. */
typedef struct {
    uint32_t handles[O2N_GATE_MAX_THREADS];
    bool paused[O2N_GATE_MAX_THREADS];
    uint32_t n;
    u64 t0;
} Paused;

/* Takes the pause lock and pauses every game thread. Returns false if one
   could not be paused safely (resume_game still undoes the rest). */
static bool pause_game(Paused *p)
{
    p->n = o2n_gate_threads(p->handles, O2N_GATE_MAX_THREADS);
    bool ok = true;
    u64 self = 0;
    svcGetThreadId(&self, CUR_THREAD_HANDLE);
    o2n_pause_lock();
    p->t0 = armGetSystemTick();
    for (uint32_t i = 0; i < p->n; i++) {
        u64 tid = 0;
        p->paused[i] = false;
        if (R_SUCCEEDED(svcGetThreadId(&tid, p->handles[i])) && tid == self) {
            g_stat.last_rc = 0xffffffff; /* a game thread cannot pause the game */
            ok = false;
            continue;
        }
        Result rc = svcSetThreadActivity(p->handles[i], ThreadActivity_Paused);
        p->paused[i] = R_SUCCEEDED(rc);
        if (p->paused[i] || rc == KERNELRESULT(InvalidHandle)) {
            continue; /* a closed handle: the thread exited */
        }
        /* A thread that has exited (its handle is signalled) cannot be
           paused, and does not run; anything else (a thread not started yet,
           or paused by someone else) stops the pass. */
        s32 idx = -1;
        if (R_FAILED(svcWaitSynchronization(&idx, &p->handles[i], 1, 0))) {
            g_stat.last_rc = rc;
            ok = false;
        }
    }
    return ok;
}

static void resume_game(Paused *p)
{
    for (uint32_t i = 0; i < p->n; i++) {
        if (p->paused[i]) {
            svcSetThreadActivity(p->handles[i], ThreadActivity_Runnable);
        }
    }
    uint64_t ns = armTicksToNs(armGetSystemTick() - p->t0);
    o2n_pause_unlock();
    __atomic_add_fetch(&g_stat.pause_ns_total, ns, __ATOMIC_RELAXED);
    if (ns > g_stat.pause_ns_max) {
        g_stat.pause_ns_max = ns;
    }
}

/* With the game paused: the chunks of NVN pools and of the ranges SVCs in
   flight name, in g_skip. False if an SVC in flight could not be read. */
static bool fresh_skips(void)
{
    memset(g_skip, 0, g_skip_words * sizeof(uint64_t));
    o2n_nvn_pool_spans(skip_range, NULL);
    g_nheld_own = 0;
    g_held_full = false;
    if (!o2n_gate_inflight(held_range, NULL)) {
        g_stat.refused++;
        return false;
    }
    return true;
}

bool o2n_reclaim_paused(bool skips, void (*fn)(void *ctx), void *ctx)
{
    if (!g_ready) {
        return false;
    }
    Paused p;
    bool ok = pause_game(&p) && (!skips || fresh_skips());
    if (ok) {
        g_stat.pauses++;
        fn(ctx);
    }
    resume_game(&p);
    return ok;
}

bool o2n_reclaim_skipped(uint64_t addr)
{
    return skipped(addr);
}

/* One pause: the game's threads stopped, the runs from *next on reclaimed
   until the time is up or want is met (kept: the data finalized pools left
   instead, 1 without the reused runs and 2 with them, *more as kept_batch
   returns). Returns false if the game could not be paused safely (the pass
   stops). */
static bool batch(uint32_t *next, uint64_t want, uint64_t *got, uint64_t pause_ns, int kept,
                  int *more)
{
    Paused p;
    bool ok = pause_game(&p);
    u64 t0 = p.t0;
    bool own_ok = false;
    if (ok) {
        ok = fresh_skips();
        /* The pools as they are now, for the own runs (sorted, no lock). */
        own_ok = ok && g_own_on && !g_held_full && own_spans();
    }
    if (ok && kept) {
        g_stat.pauses++;
        if (own_ok) {
            *more = kept_batch(next, want, got, t0, pause_ns, kept == 2);
        } else {
            g_stat.kept_refused++;
            *more = 0;
        }
    } else if (ok) {
        g_stat.pauses++;
        while (*next < g_nruns && *got < want) {
            const Run *r = &g_runs[(*next)++];
            if (!o2n_commit_inside(&g_o2n_commit, r->addr)) {
                /* The game's own memory (own-memory reclaims). */
                if (!own_ok) {
                    g_stat.own_refused++;
                    continue;
                }
                if (in_spans(r->addr, r->size) || held_by_svc(r->addr, r->size)) {
                    g_stat.own_skipped++;
                    continue;
                }
                switch (o2n_gb_reclaim(&g_o2n_gb, r->addr, r->size, &k_ops)) {
                case O2N_RECLAIM_DONE:
                    *got += r->size;
                    g_stat.own_runs++;
                    g_stat.own_bytes += r->size;
                    break;
                case O2N_RECLAIM_BUSY:
                    g_stat.own_busy++;
                    break;
                case O2N_RECLAIM_NOT_ZERO:
                    g_stat.own_not_zero++;
                    break;
                case O2N_RECLAIM_FAILED:
                    g_stat.own_failed++;
                    break;
                }
                if (armTicksToNs(armGetSystemTick() - t0) >= pause_ns) {
                    break;
                }
                continue;
            }
            if (skipped(r->addr)) {
                g_stat.skipped++;
                continue;
            }
            switch (o2n_commit_reclaim(&g_o2n_commit, r->addr, r->size, &k_ops)) {
            case O2N_RECLAIM_DONE:
                *got += r->size;
                g_stat.runs++;
                break;
            case O2N_RECLAIM_BUSY:
                g_stat.busy++;
                break;
            case O2N_RECLAIM_NOT_ZERO:
                g_stat.not_zero++;
                break;
            case O2N_RECLAIM_FAILED:
                g_stat.failed++;
                break;
            }
            if (armTicksToNs(armGetSystemTick() - t0) >= pause_ns) {
                break;
            }
        }
    }
    resume_game(&p);
    return ok;
}

/* The prescan of a background pass: at a low priority on any application
   core, then the thread's priority and cores as they were. */
static void prescan_low(uint64_t want)
{
    s32 prio = -1, ideal = 0;
    u64 mask = 0;
    bool have_prio = R_SUCCEEDED(svcGetThreadPriority(&prio, CUR_THREAD_HANDLE));
    bool have_mask = R_SUCCEEDED(svcGetThreadCoreMask(&ideal, &mask, CUR_THREAD_HANDLE));
    bool low = have_prio &&
               R_SUCCEEDED(svcSetThreadPriority(CUR_THREAD_HANDLE, RECLAIM_SCAN_PRIORITY));
    /* -3: keep the ideal core, widen the mask. */
    bool wide = have_mask && R_SUCCEEDED(svcSetThreadCoreMask(CUR_THREAD_HANDLE, -3,
                                                              RECLAIM_SCAN_CORES));
    prescan(want);
    if (wide) {
        svcSetThreadCoreMask(CUR_THREAD_HANDLE, -3, mask);
    }
    if (low) {
        svcSetThreadPriority(CUR_THREAD_HANDLE, (u32)prio);
    }
    if (!g_stat.bg_noted) {
        g_stat.bg_noted = true;
        O2N_INFO("memory reclaim: background passes prescan at priority 0x%x on cores 0x%lx "
                 "(%s, %s) and pause the game %lu ms at a time, %lu ms apart; below %lu MiB "
                 "free they run as before",
                 RECLAIM_SCAN_PRIORITY, (unsigned long)RECLAIM_SCAN_CORES,
                 low ? "priority set" : "priority unchanged",
                 wide ? "cores set" : "cores unchanged",
                 (unsigned long)(RECLAIM_BG_PAUSE_NS / 1000000ull),
                 (unsigned long)(RECLAIM_BG_GAP_NS / 1000000ull),
                 (unsigned long)(RECLAIM_URGENT >> 20));
    }
}

/* failed: a map has failed (the game's, or the runtime's own of given-back
   memory): the reused runs of the kept data may go too, last. */
static uint64_t pass(uint64_t want, bool background, bool failed)
{
    if (!g_ready || !g_o2n_commit.enabled || !want ||
        __atomic_exchange_n(&g_busy, 1, __ATOMIC_ACQUIRE)) {
        return 0;
    }
    if (want > RECLAIM_MAX_PASS) {
        want = RECLAIM_MAX_PASS;
    }
    uint64_t got = 0;
    if (background) {
        prescan_low(want + want / 4);
    } else {
        prescan(want + want / 4);
    }
    uint64_t pause_ns = background ? RECLAIM_BG_PAUSE_NS : RECLAIM_PAUSE_NS;
    uint64_t gap_ns = background ? RECLAIM_BG_GAP_NS : RECLAIM_GAP_NS;
    uint32_t next = 0;
    bool stopped = false;
    int more = 0;
    while (next < g_nruns && got < want && resource_left() > RECLAIM_RESOURCE_SPARE) {
        if (!batch(&next, want, &got, pause_ns, 0, &more)) {
            stopped = true;
            break;
        }
        svcSleepThread(gap_ns); /* let the game run between pauses */
    }
    /* Then the data finalized pools left (o2n/giveback.h O2nGbKeep): only
       when memory must be found (below RECLAIM_URGENT, a failed map, the
       runtime's own map), never in a background pass. A game may make a pool
       over that data again and use it, so it goes last: first the runs it
       never made a pool over again, then, only for a map that failed, the
       others. No pause when nothing is noted. */
    for (int kind = 1; kind <= (failed ? 2 : 1); kind++) {
        if (background || !g_own_on || stopped ||
            !__atomic_load_n(&g_o2n_gb_keep.n, __ATOMIC_RELAXED)) {
            break;
        }
        uint32_t knext = 0, locked = 0;
        more = 1;
        while (more && got < want && resource_left() > RECLAIM_RESOURCE_SPARE) {
            if (!batch(&knext, want, &got, pause_ns, kind, &more)) {
                stopped = true;
                break;
            }
            if (more == 2 && ++locked > 8) {
                break;
            }
            if (more) {
                svcSleepThread(gap_ns);
            }
        }
    }
    g_stat.passes++;
    g_stat.bytes += got;
    g_stat.last_bytes = got;
    __atomic_store_n(&g_busy, 0, __ATOMIC_RELEASE);
    return got;
}

void o2n_reclaim_tick(void)
{
    u64 t = armGetSystemTick();
    if (!g_heap_sampled || armTicksToNs(t - g_heap_sampled) >= HEAP_SAMPLE_NS) {
        g_heap_sampled = t;
        struct mallinfo mi = mallinfo();
        if ((uint64_t)mi.arena > g_heap_most) {
            g_heap_most = (uint64_t)mi.arena;
        }
    }
    uint64_t left = free_bytes();
    uint32_t frame = __atomic_load_n(&g_o2n_gfx.frames, __ATOMIC_RELAXED);
    if (left < g_low_win) {
        g_low_win = left;
        g_low_win_frame = frame;
    }
    if (left < g_low_run) {
        g_low_run = left;
        g_low_run_frame = frame;
    }
    /* A map failed and a game thread waits for memory (o2n/commit.h): a
       pass now, whatever the free memory reads (the kernel's limit is what
       failed). */
    bool oom = __atomic_exchange_n(&g_o2n_commit.oom_want, 0, __ATOMIC_ACQ_REL) != 0;
    bool sw = o2n_swap_active();
    uint64_t below = sw ? RECLAIM_SWAP_BELOW : RECLAIM_BELOW;
    if (!g_ready || (left >= below && !oom)) {
        if (oom) {
            __atomic_add_fetch(&g_o2n_commit.oom_empty, 1, __ATOMIC_RELEASE);
        }
        return;
    }
    u64 now = armGetSystemTick();
    /* Under RECLAIM_URGENT the 2 s spacing let a save's buffers take the
       rest before the next pass: then every RECLAIM_NOW_EVERY_NS, but only
       while passes give back RECLAIM_NOW_WORTH or more (an urgent pass
       prescans at the supervisor's priority, up to 1 GiB, so four a second
       that find nothing would be the old periodic stutter again). With swap
       active, back off to 30 s once a pass finds little: swap already handles
       memory pressure, and free_drop/memset prevent most zero-page bloat. */
    uint64_t every = sw && g_stat.passes && g_last_got < RECLAIM_SWAP_WORTH
                         ? RECLAIM_SWAP_BACKOFF_NS
                     : left < RECLAIM_URGENT && g_last_got >= RECLAIM_NOW_WORTH
                         ? RECLAIM_NOW_EVERY_NS
                         : RECLAIM_EVERY_NS;
    if (!oom && g_last_pass && armTicksToNs(now - g_last_pass) < every) {
        return;
    }
    g_last_pass = now;
    if (oom) {
        g_stat.oom_passes++;
    }
    uint64_t want = left < RECLAIM_BELOW ? RECLAIM_BELOW - left : 0;
    want += oom ? RECLAIM_OOM_WANT : (64ull << 20);
    uint64_t passes0 = g_stat.passes, refused0 = g_stat.refused;
    uint32_t rc0 = g_stat.last_rc; /* kept for its log line, unless this pass sets one */
    g_stat.last_rc = 0;
    uint64_t got = pass(want, left >= RECLAIM_URGENT && !oom, oom);
    bool cut = g_stat.last_rc != 0;
    if (!cut) {
        g_stat.last_rc = rc0;
    }
    g_last_got = got;
    uint32_t why = g_stat.refused != refused0 ? o2n_gate_inflight_why() & ~g_refused_told : 0;
    g_refused_told |= why;
    if (why & O2N_GATE_REFUSED_NO_SLOT) {
        O2N_INFO("memory reclaim: pass refused: a game thread was in the gate without an "
                 "in-flight slot (all %u taken)",
                 O2N_GATE_MAX_THREADS);
    }
    if (why & O2N_GATE_REFUSED_THREADS) {
        O2N_ERR("memory reclaim: pass refused: the game has a thread the runtime's list of %u "
                "could not hold; no pass runs from here on",
                O2N_GATE_MAX_THREADS);
    }
    if (why & O2N_GATE_REFUSED_IPC) {
        O2N_INFO("memory reclaim: pass refused: a game thread's IPC message in flight could not "
                 "be read");
    }
    if (oom) {
        /* The waiting thread set it again every 5 ms during this pass; one
           that still fails sets it again within 5 ms, so the next tick runs
           no second urgent pass for a map that has succeeded meanwhile. */
        __atomic_store_n(&g_o2n_commit.oom_want, 0, __ATOMIC_RELEASE);
        /* Nothing to give back: a pass that ran whole, or none possible. A
           pass refused or cut short by a thread it could not pause says
           nothing. */
        bool ran = g_stat.passes != passes0 && g_stat.refused == refused0 && !cut;
        if (!got && (ran || !g_o2n_commit.enabled)) {
            __atomic_add_fetch(&g_o2n_commit.oom_empty, 1, __ATOMIC_RELEASE);
        }
    }
    if (got < (1ull << 20) && (g_stat.passes & (g_stat.passes - 1))) {
        return; /* little to say: logged at passes 1, 2, 4, 8, ... */
    }
    O2N_INFO("memory reclaim: %lu MiB free, %lu MiB of zero pages given back (%lu runs so far: %lu "
             "kept by the kernel, %lu written meanwhile, %lu failed, %lu named by SVCs; %lu "
             "passes refused); longest pause %lu us",
             (unsigned long)(left >> 20), (unsigned long)(got >> 20), (unsigned long)g_stat.runs,
             (unsigned long)g_stat.busy, (unsigned long)g_stat.not_zero,
             (unsigned long)g_stat.failed, (unsigned long)g_stat.skipped,
             (unsigned long)g_stat.refused, (unsigned long)(g_stat.pause_ns_max / 1000));
    log_scan();
    if (g_stat.last_rc) {
        O2N_INFO("memory reclaim: a game thread could not be paused (0x%x); that pass stopped",
                 g_stat.last_rc);
        g_stat.last_rc = 0;
    }
}

uint64_t o2n_reclaim_pause_ns(void)
{
    return __atomic_load_n(&g_stat.pause_ns_total, __ATOMIC_RELAXED);
}

uint64_t o2n_reclaim_pauses(void)
{
    return __atomic_load_n(&g_stat.pauses, __ATOMIC_RELAXED);
}

uint64_t o2n_reclaim_now(uint64_t want, bool failed)
{
    if (!g_ready) {
        return 0;
    }
    u64 now = armGetSystemTick();
    uint64_t cooldown = o2n_swap_active() && g_stat.passes && g_last_got < RECLAIM_SWAP_WORTH
                            ? RECLAIM_SWAP_NOW_NS
                            : RECLAIM_NOW_EVERY_NS;
    if (g_last_now && armTicksToNs(now - g_last_now) < cooldown) {
        return 0;
    }
    g_last_now = now;
    uint64_t passes = g_stat.passes;
    uint64_t got = pass(want, false, failed);
    if (g_stat.passes != passes) {
        g_last_got = got; /* a pass that did not run (one under way, a refused pause) says nothing */
    }
    return got;
}

void o2n_reclaim_log_status(bool final)
{
    if (g_low_win != UINT64_MAX && (g_low_win < RECLAIM_BELOW || final)) {
        O2N_INFO("memory: least free %lu MiB since the last status line (at %u frames "
                 "presented); least in the run %lu MiB (at %u frames)",
                 (unsigned long)(g_low_win >> 20), g_low_win_frame,
                 (unsigned long)(g_low_run >> 20), g_low_run_frame);
    }
    g_low_win = UINT64_MAX;
    if (g_heap_most > g_heap_logged || final) {
        g_heap_logged = g_heap_most;
        O2N_INFO("memory: the runtime heap had at most %lu KiB taken (of %lu MiB)",
                 (unsigned long)(g_heap_most >> 10), (unsigned long)(O2N_LAUNCHER_HEAP >> 20));
    }
    if (!g_ready || !g_stat.passes) {
        return;
    }
    O2N_INFO("memory reclaim: %lu MiB given back in %lu passes (%lu pauses, longest %lu us; %lu "
             "for a failed map); %lu MiB free, system resource %lu KiB left%s",
             (unsigned long)(g_stat.bytes >> 20), (unsigned long)g_stat.passes,
             (unsigned long)g_stat.pauses, (unsigned long)(g_stat.pause_ns_max / 1000),
             (unsigned long)g_stat.oom_passes, (unsigned long)(free_bytes() >> 20),
             (unsigned long)(resource_left() >> 10), final ? "; final" : "");
    log_scan();
}

typedef struct {
    uint64_t addr;
    uint32_t rc;
} RestoreArg;

static void restore_later(void *p)
{
    RestoreArg *a = p;
    svcSleepThread(5000000);
    a->rc = svcSetMemoryPermission((void *)(uintptr_t)a->addr, O2N_COMMIT_PAGE, Perm_Rw);
}

/* At boot, on the first two chunks of the heap range: a part of a chunk and
   a whole chunk given back and touched again (the exception entry maps the
   hole, or the chunk), and a write to a read-only page that another thread
   makes writable 5 ms later (the entry retries the permission fault).
   Everything is undone. A failure turns reclaims off; a broken exception
   entry stops the boot here (the summary says so). */
static bool self_test(void)
{
    O2nCommit *c = &g_o2n_commit;
    uint64_t chunk = 1ull << c->shift, base = c->base, page = O2N_COMMIT_PAGE;
    if (chunk < 16 * page || c->limit || !c->enabled) {
        O2N_INFO("memory reclaim self-test: skipped (chunk 0x%lx, limit 0x%lx, enabled %u)",
                 (unsigned long)chunk, (unsigned long)c->limit, c->enabled);
        return false;
    }
    o2n_summary_write("Stopped in the memory reclaim self-test at boot (a touch of a page it gave "
                      "back did not resume). See last.log.");
    O2N_INFO("memory reclaim self-test: on 0x%lx (if the log ends here, the exception entry does "
             "not map a reclaimed page again)",
             (unsigned long)base);
    o2n_logfile_pump();
    __atomic_store_n(&c->limit, 2 * chunk, __ATOMIC_RELEASE);
    bool ok = o2n_commit_range(c, base, 2 * chunk) == 0;
    volatile uint64_t *w = (volatile uint64_t *)(uintptr_t)base;
    MemoryInfo mi;
    u32 pi;
    uint64_t rep0 = c->repeats;
    O2nReclaimResult part = O2N_RECLAIM_BUSY, whole = O2N_RECLAIM_BUSY, again = O2N_RECLAIM_BUSY;
    uint32_t hole_type = 0xff, perm_rc = 0xffffffff;
    uint64_t back = 1;
    if (ok) {
        w[0] = 0x0123456789abcdefull; /* page 0 is not zero */
        part = o2n_commit_reclaim(c, base + 4 * page, 4 * page, &k_ops);
        svcQueryMemory(&mi, &pi, base + 5 * page);
        hole_type = mi.type;
        back = w[(5 * page) / 8 + 1];            /* a hole: mapped again by the entry */
        w[(6 * page) / 8] = 6;                    /* and written */
        again = o2n_commit_reclaim(c, base + 12 * page, 4 * page, &k_ops);
        whole = o2n_commit_reclaim(c, base + chunk, chunk, &k_ops);
        back |= *(volatile uint64_t *)(uintptr_t)(base + chunk + 64); /* mapped again */
        /* A permission fault the entry retries. */
        RestoreArg ra = {base + 8 * page, 0xffffffff};
        Thread t;
        if (R_SUCCEEDED(svcSetMemoryPermission((void *)(uintptr_t)ra.addr, page, Perm_R)) &&
            R_SUCCEEDED(threadCreate(&t, restore_later, &ra, NULL, 0x2000, 0x2c, -2))) {
            threadStart(&t);
            w[(8 * page) / 8] = 8;
            threadWaitForExit(&t);
            threadClose(&t);
            perm_rc = ra.rc;
        }
        ok = part == O2N_RECLAIM_DONE && hole_type == MemType_Unmapped && back == 0 &&
             w[(6 * page) / 8] == 6 && again == O2N_RECLAIM_DONE && whole == O2N_RECLAIM_DONE &&
             perm_rc == 0 && w[(8 * page) / 8] == 8 && w[0] == 0x0123456789abcdefull;
    }
    O2N_INFO("memory reclaim self-test: part of a chunk %d (then state 0x%x), touched again reads "
             "%s; whole chunk %d; read-only write retried (restore 0x%x); %lu retries -> %s",
             part, hole_type, back ? "not zero" : "zero", whole, perm_rc,
             (unsigned long)(c->repeats - rep0), ok ? "ok" : "FAILED");
    __atomic_store_n(&c->limit, 0, __ATOMIC_RELEASE);
    o2n_commit_release(c, o2n_commit_svc_unmap);
    svcQueryMemory(&mi, &pi, base);
    return ok && mi.type == MemType_Unmapped;
}

/* With own-memory reclaims, at boot, on two chunks near the top of the side range
   (inside the give-back's range, below the NVN self-test's 4 MiB, before any
   queue uses the range): a run that is not all zero is kept and stays
   writable; a zero chunk is given back and touched (the exception entry maps
   it again, it reads zero, its bit is cleared); a write to a read-only page
   that another thread makes writable 5 ms later is retried (`own` set).
   Everything is undone, the counters too. A failure leaves own-memory reclaims off;
   a broken exception entry stops the boot here (the summary says so). */
static bool own_self_test(void)
{
    O2nGiveback *g = &g_o2n_gb;
    uint64_t side = g_o2n_gate.lazy_side, page = O2N_COMMIT_PAGE;
    uint64_t a = side ? side + O2N_SIDE_SIZE - (4ull << 20) - 4 * OWN_CHUNK : 0;
    if (!a || !g->bits || a < g->base || a + 2 * OWN_CHUNK > g->base + g->size) {
        O2N_INFO("memory reclaim: own-memory self-test: skipped (side range 0x%lx, give-back "
                 "range 0x%lx+0x%lx)",
                 (unsigned long)side, (unsigned long)g->base, (unsigned long)g->size);
        return false;
    }
    uint32_t mrc = o2n_commit_svc_map(a, 2 * OWN_CHUNK);
    if (mrc) {
        O2N_INFO("memory reclaim: own-memory self-test: MapPhysicalMemory(0x%lx) -> 0x%x",
                 (unsigned long)a, mrc);
        return false;
    }
    uint64_t given0 = g->given, peak0 = g->peak, taken0 = g->taken, faults0 = g->faults,
             reclaimed0 = g->reclaimed, rep0 = g_o2n_commit.repeats;
    o2n_summary_write("Stopped in the own-memory self-test at boot (a touch of a chunk it gave "
                      "back did not resume). See last.log.");
    O2N_INFO("memory reclaim: own-memory self-test on 0x%lx (if the log ends here, the exception "
             "entry does not map a chunk given back again)",
             (unsigned long)a);
    o2n_logfile_pump();
    __atomic_store_n(&g->own, 1, __ATOMIC_RELEASE);
    volatile uint64_t *w = (volatile uint64_t *)(uintptr_t)a;
    const uint64_t second = OWN_CHUNK / 8;
    w[second + 3] = 0x5a5a5a5a; /* the second chunk is not zero */
    O2nReclaimResult nz = o2n_gb_reclaim(g, a, 2 * OWN_CHUNK, &k_ops);
    w[second + 4] = 4; /* writable again */
    O2nReclaimResult done = o2n_gb_reclaim(g, a, OWN_CHUNK, &k_ops);
    MemoryInfo mi;
    u32 pi;
    svcQueryMemory(&mi, &pi, a);
    uint32_t gone = mi.type;
    bool marked = o2n_gb_is_out(g, a);
    uint64_t back = w[7]; /* the entry maps it again: reads zero */
    bool cleared = !o2n_gb_is_out(g, a) && g->faults == faults0 + 1;
    RestoreArg ra = {a + 2 * page, 0xffffffff};
    Thread t;
    if (R_SUCCEEDED(svcSetMemoryPermission((void *)(uintptr_t)ra.addr, page, Perm_R)) &&
        R_SUCCEEDED(threadCreate(&t, restore_later, &ra, NULL, 0x2000, 0x2c, -2))) {
        threadStart(&t);
        w[(2 * page) / 8] = 8;
        threadWaitForExit(&t);
        threadClose(&t);
    }
    bool ok = nz == O2N_RECLAIM_NOT_ZERO && done == O2N_RECLAIM_DONE &&
              gone == MemType_Unmapped && marked && back == 0 && cleared && ra.rc == 0 &&
              w[(2 * page) / 8] == 8 && w[second + 3] == 0x5a5a5a5a && w[second + 4] == 4;
    O2N_INFO("memory reclaim: own-memory self-test: not zero %d, zero chunk %d (then state 0x%x, "
             "%s), touched again reads %s (%s); read-only write retried (restore 0x%x); %lu "
             "retries -> %s",
             nz, done, gone, marked ? "marked" : "not marked", back ? "not zero" : "zero",
             cleared ? "mark cleared" : "mark kept", ra.rc,
             (unsigned long)(g_o2n_commit.repeats - rep0), ok ? "ok" : "FAILED");
    uint32_t urc = o2n_commit_svc_unmap(a, 2 * OWN_CHUNK);
    (void)o2n_gb_forget(g, a, 2 * OWN_CHUNK);
    g->given = given0;
    g->peak = peak0;
    g->taken = taken0;
    g->faults = faults0;
    g->reclaimed = reclaimed0;
    svcQueryMemory(&mi, &pi, a);
    ok = ok && urc == 0 && mi.type == MemType_Unmapped;
    if (!ok) {
        __atomic_store_n(&g->own, 0, __ATOMIC_RELEASE);
    }
    return ok;
}

void o2n_reclaim_own(void)
{
    /* Here rather than at the reclaim's start: the swap's range is kept
       out of it (o2n_swap_start runs in between). */
    own_range();
    if (!g_ready || !g_own_hi) {
        O2N_INFO("memory reclaim: the memory the game maps itself is not given back (reclaims "
                 "are off, or there is no range for it)");
        return;
    }
    if (!o2n_nvn_gb_ready()) {
        O2N_INFO("memory reclaim: the memory the game maps itself is not given back (the "
                 "give-back cannot cover the alias region)");
        return;
    }
    if (!own_self_test()) {
        O2N_ERR("memory reclaim: own-memory self-test failed; the memory the game maps itself "
                "is only counted");
        return;
    }
    g_own_on = true;
    O2N_INFO("memory reclaim: own memory: passes also give back all-zero 64 KiB chunks of the "
             "memory the game maps itself (0x%lx..0x%lx) outside the NVN pools, in runs of at "
             "most %lu KiB",
             (unsigned long)g_own_lo, (unsigned long)g_own_hi,
             (unsigned long)(OWN_RUN_MAX >> 10));
}

bool o2n_reclaim_init(void)
{
    O2nCommit *c = &g_o2n_commit;
    if (!c->bitmap) {
        return false;
    }
    size_t words = o2n_commit_bitmap_words(c->cap, c->shift);
    uint64_t *holes = calloc(words, sizeof(uint64_t));
    g_skip = calloc(words, sizeof(uint64_t));
    if (!holes || !g_skip) {
        free(holes);
        free(g_skip);
        g_skip = NULL;
        O2N_ERR("memory reclaim: no memory for its bitmaps (%zu words); reclaims are off", words);
        return false;
    }
    g_skip_words = words;
    o2n_commit_set_holes(c, holes);
    if (!self_test()) {
        o2n_commit_set_holes(c, NULL);
        free(holes);
        O2N_ERR("memory reclaim: self-test failed; reclaims are off");
        return false;
    }
    g_ready = true;
    return true;
}
