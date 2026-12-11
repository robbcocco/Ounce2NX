/* Swap of the lazy heap to the SD card. See o2n/swap.h. Runtime threads. */

#include <switch.h>

#include <stdlib.h>
#include <string.h>

#include "o2n/commit.h"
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
/* Chunks taken out in one pause, and written in one go when their places
   in the file follow each other. */
#define SWAP_BATCH 32u
/* A chunk read back is passed over by this many sweeps of the chunks
   before it may go out again. */
#define SWAP_HEAT 4u
/* Requests of o2n_commit_range's callers, at once. */
#define SWAP_REQS 16u
/* A caller of o2n_commit_range waits this long between looks, and gives up
   after SWAP_GIVE_UP (as the exception entry does). */
#define SWAP_STEP_NS 200000ull
#define SWAP_GIVE_UP_STEPS 150000u
#define SWAP_IDLE_NS (20ull * 1000000ull)
#define SWAP_STACK 0x8000
/* Above the game's threads (28 and lower in priority, its main thread 44),
   below the graphics service (26). */
#define SWAP_PRIORITY 27
#define SLOT_NONE UINT32_MAX
#define RC_TIMED_OUT 0xea01u /* KERNELRESULT(TimedOut) */

static struct {
    bool on;      /* the thread runs: chunks come back */
    bool out_off; /* a write failed: no chunk goes out any more */
    FsFile file;
    uint64_t chunk; /* bytes */
    uint64_t nchunks;
    uint32_t nslots;
    uint32_t slots_free;
    uint64_t *slot_used; /* one bit per place in the file */
    uint32_t *slot_of;   /* per chunk: its place, SLOT_NONE if none */
    uint8_t *heat;       /* per chunk: sweeps to pass it over */
    uint32_t slot_hint;
    uint64_t cursor; /* chunk index the next sweep starts at */
    uint8_t *out_buf; /* SWAP_BATCH chunks */
    uint8_t *in_buf;  /* one chunk */
    uint64_t req[SWAP_REQS]; /* index + 1 asked for by o2n_commit_range's callers */
    uint64_t oom_seen;       /* g_o2n_commit.oom_waits at the last look */
    bool going;              /* between SWAP_LOW and SWAP_HIGH: still going out */
    Thread thread;
    char path[128];
} g_sw;

static struct {
    uint64_t out, in, dropped, refused, kept, failed_out, failed_in, write_ns, read_ns, pauses;
    uint64_t waits_in, gc, full;
    uint32_t last_rc;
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

static void slot_free(uint64_t idx)
{
    uint32_t s = g_sw.slot_of[idx];
    if (s != SLOT_NONE) {
        g_sw.slot_used[s / 64] &= ~(1ull << (s % 64));
        g_sw.slot_of[idx] = SLOT_NONE;
        g_sw.slots_free++;
    }
}

/* Places of chunks that are no longer swapped (a zero fill, a drop) and not
   mapped: their content is not wanted. Only between batches, when no chunk
   holds a place it has not been written to yet. */
static void slots_collect(void)
{
    const O2nCommit *c = &g_o2n_commit;
    for (uint64_t i = 0; i < g_sw.nchunks; i++) {
        if (g_sw.slot_of[i] != SLOT_NONE && !bit(c->swapped, i)) {
            slot_free(i);
            g_st.gc++;
        }
    }
}

/* A free place, at or after the hint (the file fills in order, so a batch
   gets places that follow each other). SLOT_NONE if the file is full. */
static uint32_t slot_take(void)
{
    for (uint32_t k = 0; g_sw.slots_free && k < g_sw.nslots; k++) {
        uint32_t s = (g_sw.slot_hint + k) % g_sw.nslots;
        if (!((g_sw.slot_used[s / 64] >> (s % 64)) & 1)) {
            g_sw.slot_used[s / 64] |= 1ull << (s % 64);
            g_sw.slot_hint = s + 1;
            g_sw.slots_free--;
            return s;
        }
    }
    return SLOT_NONE;
}

/* --- out ------------------------------------------------------------------------ */

typedef struct {
    uint64_t idx[SWAP_BATCH];
    bool done[SWAP_BATCH];
    uint32_t n;
} OutBatch;

/* With the game paused: copies each chunk, marks it swapped and unmapped
   and unmaps it. */
static void out_paused(void *ctx)
{
    OutBatch *b = ctx;
    O2nCommit *c = &g_o2n_commit;
    const O2nReclaimOps *ops = o2n_reclaim_ops();
    for (uint32_t i = 0; i < b->n; i++) {
        uint64_t idx = b->idx[i], a = addr_of(idx);
        uint64_t w = 1ull << (idx % 64);
        b->done[i] = false;
        if (!bit(c->bitmap, idx) || (c->holes && bit(c->holes, idx)) || bit(c->swapped, idx) ||
            o2n_reclaim_skipped(a) || !ops->plain(a, g_sw.chunk) ||
            ops->protect(a, g_sw.chunk, false)) {
            g_st.kept++;
            continue;
        }
        memcpy(g_sw.out_buf + (uint64_t)i * g_sw.chunk, (const void *)(uintptr_t)a, g_sw.chunk);
        /* Swapped before unmapped: a thread that faults on it from here on
           waits for it to be read back (commit_asm.s). */
        __atomic_fetch_or(&c->swapped[idx / 64], w, __ATOMIC_ACQ_REL);
        __atomic_fetch_and(&c->bitmap[idx / 64], ~w, __ATOMIC_ACQ_REL);
        if (ops->unmap(a, g_sw.chunk)) {
            __atomic_fetch_or(&c->bitmap[idx / 64], w, __ATOMIC_ACQ_REL);
            __atomic_fetch_and(&c->swapped[idx / 64], ~w, __ATOMIC_ACQ_REL);
            ops->protect(a, g_sw.chunk, true);
            g_st.refused++;
            continue;
        }
        __atomic_fetch_sub(&c->chunks, 1, __ATOMIC_RELAXED);
        b->done[i] = true;
    }
}

/* With the game paused: maps back and fills the chunks of a batch whose
   write failed. */
static void undo_paused(void *ctx)
{
    OutBatch *b = ctx;
    O2nCommit *c = &g_o2n_commit;
    for (uint32_t i = 0; i < b->n; i++) {
        if (!b->done[i] || !o2n_commit_take_swapped(c, b->idx[i])) {
            continue;
        }
        uint64_t a = addr_of(b->idx[i]);
        if (c->map(a, g_sw.chunk) == 0) {
            memcpy((void *)(uintptr_t)a, g_sw.out_buf + (uint64_t)i * g_sw.chunk, g_sw.chunk);
            o2n_commit_mark(c, b->idx[i]);
        }
    }
}

static bool write_slots(const OutBatch *b)
{
    uint32_t i = 0;
    while (i < b->n) {
        if (!b->done[i]) {
            i++;
            continue;
        }
        /* A run of chunks whose places follow each other: one write. */
        uint32_t j = i + 1;
        while (j < b->n && b->done[j] &&
               g_sw.slot_of[b->idx[j]] == g_sw.slot_of[b->idx[i]] + (j - i)) {
            j++;
        }
        u64 t0 = armGetSystemTick();
        Result rc = fsFileWrite(&g_sw.file, (s64)g_sw.slot_of[b->idx[i]] * (s64)g_sw.chunk,
                                g_sw.out_buf + (uint64_t)i * g_sw.chunk,
                                (u64)(j - i) * g_sw.chunk, FsWriteOption_None);
        g_st.write_ns += armTicksToNs(armGetSystemTick() - t0);
        if (R_FAILED(rc)) {
            g_st.last_rc = rc;
            return false;
        }
        i = j;
    }
    return true;
}

/* Takes up to SWAP_BATCH chunks out. Returns the chunks that went. */
static uint32_t swap_out(void)
{
    O2nCommit *c = &g_o2n_commit;
    if (g_sw.out_off) {
        return 0;
    }
    if (g_sw.slots_free < SWAP_BATCH) {
        slots_collect();
    }
    uint64_t n = __atomic_load_n(&c->limit, __ATOMIC_ACQUIRE) >> c->shift;
    if (n > g_sw.nchunks) {
        n = g_sw.nchunks;
    }
    OutBatch b = {.n = 0};
    for (uint64_t k = 0; k < n && b.n < SWAP_BATCH; k++) {
        uint64_t idx = (g_sw.cursor + k) % n;
        if (!bit(c->bitmap, idx) || bit(c->swapped, idx) || (c->holes && bit(c->holes, idx))) {
            continue;
        }
        if (g_sw.heat[idx]) {
            g_sw.heat[idx]--;
            continue;
        }
        /* Its old place, if it was out before; else a new one. */
        if (g_sw.slot_of[idx] == SLOT_NONE) {
            uint32_t s = slot_take();
            if (s == SLOT_NONE) {
                g_st.full++;
                break;
            }
            g_sw.slot_of[idx] = s;
        }
        b.idx[b.n++] = idx;
        g_sw.cursor = (idx + 1) % n;
    }
    if (!b.n) {
        return 0;
    }
    if (!o2n_reclaim_paused(true, out_paused, &b)) {
        return 0;
    }
    g_st.pauses++;
    uint32_t went = 0;
    for (uint32_t i = 0; i < b.n; i++) {
        went += b.done[i];
    }
    if (!went) {
        return 0;
    }
    if (!write_slots(&b)) {
        /* The copies are still here: put them back, and take no more out. */
        g_st.failed_out++;
        o2n_reclaim_paused(false, undo_paused, &b);
        O2N_ERR("swap: writing %s failed (0x%x); the chunks are back in memory and no more "
                "go out",
                g_sw.path, g_st.last_rc);
        g_sw.out_off = true;
        return 0;
    }
    g_st.out += went;
    return went;
}

static bool want_out(void)
{
    uint64_t waits = __atomic_load_n(&g_o2n_commit.oom_waits, __ATOMIC_RELAXED);
    bool waiting = waits != g_sw.oom_seen;
    g_sw.oom_seen = waits;
    uint64_t left = free_bytes();
    if (left < SWAP_LOW || waiting) {
        g_sw.going = true;
    } else if (left >= SWAP_HIGH) {
        g_sw.going = false;
    }
    return g_sw.going;
}

/* --- in -------------------------------------------------------------------------- */

typedef struct {
    uint64_t idx;
    uint32_t rc;
    bool mapped;
} InJob;

/* With the game paused: maps the chunk, fills it and marks it mapped. */
static void in_paused(void *ctx)
{
    InJob *j = ctx;
    O2nCommit *c = &g_o2n_commit;
    uint64_t a = addr_of(j->idx);
    if (!o2n_commit_take_swapped(c, j->idx)) {
        return; /* zero filled or dropped meanwhile */
    }
    j->rc = c->map(a, g_sw.chunk);
    if (j->rc) {
        __atomic_fetch_or(&c->swapped[j->idx / 64], 1ull << (j->idx % 64), __ATOMIC_ACQ_REL);
        return;
    }
    memcpy((void *)(uintptr_t)a, g_sw.in_buf, g_sw.chunk);
    o2n_commit_mark(c, j->idx);
    j->mapped = true;
}

static void swap_in(uint64_t idx)
{
    O2nCommit *c = &g_o2n_commit;
    if (idx >= g_sw.nchunks || !bit(c->swapped, idx) || bit(c->bitmap, idx)) {
        return;
    }
    uint32_t s = g_sw.slot_of[idx];
    if (s == SLOT_NONE) {
        /* Cannot happen: a swapped chunk has a place. It reads zero now. */
        o2n_commit_take_swapped(c, idx);
        g_st.failed_in++;
        return;
    }
    u64 t0 = armGetSystemTick();
    u64 got = 0;
    Result rc = fsFileRead(&g_sw.file, (s64)s * (s64)g_sw.chunk, g_sw.in_buf, g_sw.chunk,
                           FsReadOption_None, &got);
    g_st.read_ns += armTicksToNs(armGetSystemTick() - t0);
    if (R_FAILED(rc) || got != g_sw.chunk) {
        g_st.failed_in++;
        g_st.last_rc = R_FAILED(rc) ? rc : 0xffffffff;
        return; /* the waiting thread gives up after its time */
    }
    for (int tries = 0; tries < 16; tries++) {
        InJob j = {.idx = idx};
        if (!o2n_reclaim_paused(false, in_paused, &j)) {
            svcSleepThread(1000000);
            continue;
        }
        g_st.pauses++;
        if (j.mapped) {
            slot_free(idx);
            g_sw.heat[idx] = SWAP_HEAT;
            g_st.in++;
            return;
        }
        if (!j.rc) {
            g_st.dropped++; /* no longer swapped */
            return;
        }
        if (!o2n_commit_rc_waits(j.rc)) {
            g_st.failed_in++;
            g_st.last_rc = j.rc;
            return;
        }
        /* No memory to map it into: make some. */
        g_sw.going = true;
        swap_out();
    }
    g_st.failed_in++;
}

/* o2n_commit_range's callers (O2nCommit swap_in): ask, then wait for the
   chunk to be mapped or no longer swapped, asking again every 64 looks (the
   swap thread takes a request when it serves it). Any thread but the swap
   thread. */
static uint32_t ask_in(uint64_t idx)
{
    O2nCommit *c = &g_o2n_commit;
    for (uint32_t steps = 0; steps < SWAP_GIVE_UP_STEPS; steps++) {
        if (bit(c->bitmap, idx) || !bit(c->swapped, idx)) {
            return 0;
        }
        if (steps % 64 == 0) {
            for (uint32_t k = 0; k < SWAP_REQS; k++) {
                uint64_t none = 0;
                if (__atomic_compare_exchange_n(&g_sw.req[k], &none, idx + 1, false,
                                                __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                    break;
                }
            }
            __atomic_add_fetch(&c->swap_bell, 1, __ATOMIC_ACQ_REL);
            svcSignalToAddress(&c->swap_bell, SignalType_Signal, 0, 1);
        }
        svcSleepThread(SWAP_STEP_NS);
    }
    return RC_TIMED_OUT;
}

/* --- the thread -------------------------------------------------------------------- */

static bool serve_requests(void)
{
    O2nCommit *c = &g_o2n_commit;
    bool any = false;
    uint64_t f = __atomic_exchange_n(&c->swap_fault, 0, __ATOMIC_ACQ_REL);
    if (f) {
        g_st.waits_in++;
        swap_in(f - 1);
        any = true;
    }
    for (uint32_t k = 0; k < SWAP_REQS; k++) {
        uint64_t r = __atomic_exchange_n(&g_sw.req[k], 0, __ATOMIC_ACQ_REL);
        if (r) {
            swap_in(r - 1);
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
        if (want_out() && swap_out()) {
            continue;
        }
        svcWaitForAddress(&c->swap_bell, ArbitrationType_WaitIfEqual, bell, SWAP_IDLE_NS);
    }
}

bool o2n_swap_start(const char *path, uint32_t mib)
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
    const char *dev = "sdmc:";
    FsFileSystem *sd = fsdevGetDeviceFileSystem("sdmc");
    if (!sd || strncmp(path, dev, strlen(dev)) != 0) {
        O2N_ERR("swap: %s is not on the SD card; no swap", path);
        return false;
    }
    o2n_strlcpy(g_sw.path, path, sizeof(g_sw.path));
    const char *fpath = path + strlen(dev);
    g_sw.chunk = 1ull << c->shift;
    g_sw.nchunks = c->cap >> c->shift;
    uint64_t size = (uint64_t)mib << 20;
    size -= size % g_sw.chunk;
    g_sw.nslots = (uint32_t)(size / g_sw.chunk);
    g_sw.slots_free = g_sw.nslots;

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
    g_sw.slot_used = (uint64_t *)calloc((g_sw.nslots + 63) / 64, sizeof(uint64_t));
    g_sw.slot_of = (uint32_t *)malloc(g_sw.nchunks * sizeof(uint32_t));
    g_sw.heat = (uint8_t *)calloc(g_sw.nchunks, 1);
    g_sw.out_buf = (uint8_t *)aligned_alloc(0x1000, SWAP_BATCH * g_sw.chunk);
    g_sw.in_buf = (uint8_t *)aligned_alloc(0x1000, g_sw.chunk);
    if (!c->swapped || !g_sw.slot_used || !g_sw.slot_of || !g_sw.heat || !g_sw.out_buf ||
        !g_sw.in_buf) {
        O2N_ERR("swap: out of memory for its bookkeeping; no swap");
        fsFileClose(&g_sw.file);
        c->swapped = NULL;
        return false;
    }
    memset(g_sw.slot_of, 0xff, g_sw.nchunks * sizeof(uint32_t));
    c->swap_in = ask_in;
    g_sw.oom_seen = __atomic_load_n(&c->oom_waits, __ATOMIC_RELAXED);
    g_sw.on = true;
    rc = threadCreate(&g_sw.thread, swap_main, NULL, NULL, SWAP_STACK, SWAP_PRIORITY, -2);
    if (R_SUCCEEDED(rc)) {
        rc = threadStart(&g_sw.thread);
    }
    if (R_FAILED(rc)) {
        O2N_ERR("swap: thread: 0x%x; no swap", rc);
        g_sw.on = false;
        c->swap_in = NULL;
        return false;
    }
    O2N_INFO("swap: %s, %lu MiB (%u chunks of %lu KiB)%s in %lu ms; chunks go out below %lu MiB "
             "free",
             path, (unsigned long)(size >> 20), g_sw.nslots, (unsigned long)(g_sw.chunk >> 10),
             made ? ", made" : "", (unsigned long)(armTicksToNs(armGetSystemTick() - t0) / 1000000),
             (unsigned long)(SWAP_LOW >> 20));
    return true;
}

void o2n_swap_log_status(bool final)
{
    static uint64_t last_out, last_in;
    if (!g_sw.slot_of || (!final && g_st.out == last_out && g_st.in == last_in)) {
        return;
    }
    last_out = g_st.out;
    last_in = g_st.in;
    uint64_t kib = g_sw.chunk >> 10;
    O2N_INFO("swap: %lu MiB out, %lu MiB read back (%lu by faults), %lu MiB no longer wanted; "
             "written in %lu ms, read in %lu ms; %lu pauses; passed over %lu, refused by the "
             "kernel %lu; file full %lu times, %lu places collected; failed: %lu out, %lu in "
             "(last 0x%x)%s",
             (unsigned long)(g_st.out * kib >> 10), (unsigned long)(g_st.in * kib >> 10),
             (unsigned long)g_st.waits_in, (unsigned long)(g_st.dropped * kib >> 10),
             (unsigned long)(g_st.write_ns / 1000000), (unsigned long)(g_st.read_ns / 1000000),
             (unsigned long)g_st.pauses, (unsigned long)g_st.kept, (unsigned long)g_st.refused,
             (unsigned long)g_st.full, (unsigned long)g_st.gc, (unsigned long)g_st.failed_out,
             (unsigned long)g_st.failed_in, g_st.last_rc, final ? "; final" : "");
}
