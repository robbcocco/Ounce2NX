/* Lazy memory bookkeeping. See o2n/commit.h. Portable; runs on game threads
   (GAME_THREAD_OBJS: no libc, no SIMD). */

#include "o2n/commit.h"

O2nCommit g_o2n_commit;

size_t o2n_commit_bitmap_words(uint64_t cap, uint32_t shift)
{
    uint64_t chunks = cap >> shift;
    return (size_t)((chunks + 63) / 64);
}

static void clear_pcs(O2nCommit *c)
{
    c->pc_other = 0;
    c->retired_other = 0;
    c->other_seen = 0;
    c->oom_want = 0;
    c->oom_waits = 0;
    for (uint32_t k = 0; k < O2N_COMMIT_TOP_PCS; k++) {
        c->pcs[k] = (O2nCommitPc){0, 0, 0, 0};
        c->retired[k] = (O2nCommitPc){0, 0, 0, 0};
    }
}

bool o2n_commit_init(O2nCommit *c, uint64_t base, uint64_t cap, uint32_t shift,
                     uint64_t *bitmap, O2nCommitMapFn map)
{
    if (shift < O2N_COMMIT_MIN_SHIFT || shift > O2N_COMMIT_MAX_SHIFT || !bitmap || !map) {
        return false;
    }
    uint64_t mask = (1ULL << shift) - 1;
    if ((base & mask) || (cap & mask) || cap == 0 || base + cap < base) {
        return false;
    }
    __atomic_store_n(&c->enabled, 0, __ATOMIC_RELEASE);
    c->base = base;
    c->limit = 0;
    c->bitmap = bitmap;
    c->shift = shift;
    c->chunks = c->faults = c->repeats = 0;
    c->fail_rc = c->fail_count = 0;
    c->fail_addr = 0;
    c->pc_other = 0;
    c->repeat_far = 0;
    c->repeat_run = c->gave_up = 0;
    clear_pcs(c);
    c->cap = cap;
    c->pre = 0;
    c->map = map;
    c->holes = 0;
    c->reclaimed = 0;
    c->swapped = 0;
    c->swap_fault = 0;
    c->swap_bell = 0;
    c->swap_done = 0;
    c->clean = 0;
    c->writable = 0;
    c->swap_in = 0;
    c->oom_tries = O2N_COMMIT_OOM_TRIES;
    return true;
}

void o2n_commit_set_holes(O2nCommit *c, uint64_t *holes)
{
    c->holes = holes;
}

bool o2n_commit_inside(const O2nCommit *c, uint64_t addr)
{
    uint64_t limit = __atomic_load_n(&c->limit, __ATOMIC_ACQUIRE);
    return addr >= c->base && addr - c->base < limit;
}

static bool bit_set(const O2nCommit *c, uint64_t idx)
{
    uint64_t w = __atomic_load_n(&c->bitmap[idx / 64], __ATOMIC_ACQUIRE);
    return (w >> (idx % 64)) & 1;
}

bool o2n_commit_mapped(const O2nCommit *c, uint64_t addr)
{
    return o2n_commit_inside(c, addr) && bit_set(c, (addr - c->base) >> c->shift);
}

static bool hole_set(const O2nCommit *c, uint64_t idx)
{
    return c->holes && ((__atomic_load_n(&c->holes[idx / 64], __ATOMIC_ACQUIRE) >> (idx % 64)) & 1);
}

static void mark_hole(O2nCommit *c, uint64_t idx)
{
    __atomic_fetch_or(&c->holes[idx / 64], 1ULL << (idx % 64), __ATOMIC_ACQ_REL);
}

bool o2n_commit_has_holes(const O2nCommit *c, uint64_t addr)
{
    return o2n_commit_inside(c, addr) && hole_set(c, (addr - c->base) >> c->shift);
}

static bool swapped_set(const O2nCommit *c, uint64_t idx)
{
    return c->swapped &&
           ((__atomic_load_n(&c->swapped[idx / 64], __ATOMIC_ACQUIRE) >> (idx % 64)) & 1);
}

bool o2n_commit_take_swapped(const O2nCommit *c, uint64_t idx)
{
    uint64_t bit = 1ULL << (idx % 64);
    return c->swapped && (__atomic_fetch_and(&c->swapped[idx / 64], ~bit, __ATOMIC_ACQ_REL) & bit);
}

bool o2n_commit_take_clean(const O2nCommit *c, uint64_t idx)
{
    uint64_t bit = 1ULL << (idx % 64);
    return c->clean && (__atomic_load_n(&c->clean[idx / 64], __ATOMIC_ACQUIRE) & bit) &&
           (__atomic_fetch_and(&c->clean[idx / 64], ~bit, __ATOMIC_ACQ_REL) & bit);
}

/* A clean chunk made writable: the bit first, so the swap, which takes the
   bit with the game paused, never finds a writable chunk marked clean. */
static void unclean(O2nCommit *c, uint64_t idx)
{
    if (o2n_commit_take_clean(c, idx) && c->writable &&
        c->writable(c->base + (idx << c->shift), 1ULL << c->shift)) {
        /* Still read-only (no kernel memory block for the change, say): clean
           again if still mapped (not dropped meanwhile), so the next write or
           SVC tries again. */
        if (bit_set(c, idx)) {
            __atomic_fetch_or(&c->clean[idx / 64], 1ULL << (idx % 64), __ATOMIC_ACQ_REL);
        }
    }
}

void o2n_commit_writable(O2nCommit *c, uint64_t addr, uint64_t size)
{
    uint64_t limit = __atomic_load_n(&c->limit, __ATOMIC_ACQUIRE);
    if (!c->clean || !size || !limit) {
        return;
    }
    uint64_t end = addr + size;
    if (end < addr) {
        end = UINT64_MAX;
    }
    uint64_t lo = addr > c->base ? addr : c->base;
    uint64_t hi = end < c->base + limit ? end : c->base + limit;
    if (lo >= hi) {
        return;
    }
    uint64_t first = (lo - c->base) >> c->shift;
    uint64_t last = (hi - 1 - c->base) >> c->shift;
    for (uint64_t idx = first; idx <= last; idx++) {
        unclean(c, idx);
    }
}

bool o2n_commit_mark(O2nCommit *c, uint64_t idx)
{
    uint64_t bit = 1ULL << (idx % 64);
    uint64_t old = __atomic_fetch_or(&c->bitmap[idx / 64], bit, __ATOMIC_ACQ_REL);
    if (old & bit) {
        return false;
    }
    __atomic_fetch_add(&c->chunks, 1, __ATOMIC_RELAXED);
    return true;
}

void o2n_commit_note_fail(O2nCommit *c, uint64_t chunk, uint32_t rc)
{
    uint32_t zero = 0;
    if (__atomic_compare_exchange_n(&c->fail_rc, &zero, rc, false, __ATOMIC_ACQ_REL,
                                    __ATOMIC_RELAXED)) {
        c->fail_addr = chunk;
    }
    __atomic_fetch_add(&c->fail_count, 1, __ATOMIC_RELAXED);
}

uint32_t o2n_commit_range(O2nCommit *c, uint64_t addr, uint64_t size)
{
    uint64_t chunk = 0;
    uint32_t rc = o2n_commit_try_range(c, addr, size, &chunk);
    if (rc) {
        o2n_commit_note_fail(c, chunk, rc);
    }
    return rc;
}

uint32_t o2n_commit_try_range(O2nCommit *c, uint64_t addr, uint64_t size, uint64_t *failed)
{
    uint64_t limit = __atomic_load_n(&c->limit, __ATOMIC_ACQUIRE);
    if (!size || !limit) {
        return 0;
    }
    uint64_t end = addr + size;
    if (end < addr) {
        end = UINT64_MAX;
    }
    uint64_t lo = addr > c->base ? addr : c->base;
    uint64_t hi = end < c->base + limit ? end : c->base + limit;
    if (lo >= hi) {
        return 0;
    }
    uint64_t first = (lo - c->base) >> c->shift;
    uint64_t last = (hi - 1 - c->base) >> c->shift;
    for (uint64_t idx = first; idx <= last; idx++) {
        uint64_t chunk = c->base + (idx << c->shift);
        if (!bit_set(c, idx) && swapped_set(c, idx)) {
            /* Read back first; a chunk no longer swapped meanwhile (a zero
               fill) is mapped fresh below. */
            uint32_t rc = c->swap_in ? c->swap_in(idx) : 0;
            if (rc) {
                *failed = chunk;
                return rc;
            }
        }
        if (bit_set(c, idx)) {
            /* The kernel writes SVC arguments without a fault. */
            unclean(c, idx);
            if (!hole_set(c, idx)) {
                continue;
            }
            /* Cleared first: a reclaim that unmaps pages meanwhile marks the
               chunk again after its unmap. */
            uint64_t bit = 1ULL << (idx % 64);
            __atomic_fetch_and(&c->holes[idx / 64], ~bit, __ATOMIC_ACQ_REL);
            uint32_t rc = c->map(chunk, 1ULL << c->shift);
            if (rc) {
                mark_hole(c, idx);
                *failed = chunk;
                return rc;
            }
            continue;
        }
        uint32_t rc = c->map(chunk, 1ULL << c->shift);
        if (rc) {
            *failed = chunk;
            return rc;
        }
        if (o2n_commit_mark(c, idx)) {
            __atomic_fetch_add(&c->pre, 1, __ATOMIC_RELAXED);
        }
    }
    return 0;
}

uint64_t o2n_commit_unmapped(const O2nCommit *c, uint64_t addr, uint64_t size)
{
    uint64_t limit = __atomic_load_n(&c->limit, __ATOMIC_ACQUIRE);
    if (!size || !limit) {
        return 0;
    }
    uint64_t end = addr + size;
    if (end < addr) {
        end = UINT64_MAX;
    }
    uint64_t lo = addr > c->base ? addr : c->base;
    uint64_t hi = end < c->base + limit ? end : c->base + limit;
    if (lo >= hi) {
        return 0;
    }
    uint64_t first = (lo - c->base) >> c->shift;
    uint64_t last = (hi - 1 - c->base) >> c->shift;
    uint64_t n = 0;
    for (uint64_t idx = first; idx <= last; idx++) {
        n += !bit_set(c, idx) || hole_set(c, idx);
    }
    return n << c->shift;
}

uint32_t o2n_commit_drop(O2nCommit *c, uint64_t addr, O2nCommitMapFn unmap)
{
    if (!o2n_commit_inside(c, addr)) {
        return 0;
    }
    uint64_t idx = (addr - c->base) >> c->shift;
    uint64_t bit = 1ULL << (idx % 64);
    uint64_t old = __atomic_fetch_and(&c->bitmap[idx / 64], ~bit, __ATOMIC_ACQ_REL);
    if (!(old & bit)) {
        o2n_commit_take_swapped(c, idx); /* its content is not needed either */
        return 0;
    }
    /* Its copy is not wanted either; marked clean again if the unmap fails
       (it is still read-only then). */
    bool clean = o2n_commit_take_clean(c, idx);
    uint64_t chunk = c->base + (idx << c->shift);
    uint32_t rc = unmap(chunk, 1ULL << c->shift);
    if (rc) {
        __atomic_fetch_or(&c->bitmap[idx / 64], bit, __ATOMIC_ACQ_REL);
        if (clean) {
            __atomic_fetch_or(&c->clean[idx / 64], bit, __ATOMIC_ACQ_REL);
        }
        return rc;
    }
    __atomic_fetch_sub(&c->chunks, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&c->dropped, 1, __ATOMIC_RELAXED);
    /* o2n_commit_range on another thread may have seen the bit clear while
       the chunk was still mapped: its map then succeeded without mapping
       anything (the kernel skips mapped pages) and it marked the chunk.
       Map it again, so a marked chunk is a mapped one. */
    if (__atomic_load_n(&c->bitmap[idx / 64], __ATOMIC_ACQUIRE) & bit) {
        c->map(chunk, 1ULL << c->shift);
    }
    return 0;
}

int32_t o2n_commit_zero_runs(const O2nCommit *c, uint64_t addr, uint32_t min_pages,
                             O2nAllZeroFn all_zero, O2nCommitRunFn cb, void *ctx)
{
    uint64_t chunk = 1ULL << c->shift;
    addr &= ~(chunk - 1);
    if (!o2n_commit_mapped(c, addr)) {
        return -1;
    }
    if (!min_pages) {
        min_pages = 1;
    }
    int32_t zero = 0;
    uint64_t run = 0, n = 0;
    for (uint64_t p = addr; p < addr + chunk; p += O2N_COMMIT_PAGE) {
        int z = all_zero((const void *)(uintptr_t)p, O2N_COMMIT_PAGE);
        if (z == 1) {
            if (!n) {
                run = p;
            }
            n++;
            zero++;
            continue;
        }
        if (n >= min_pages) {
            cb(ctx, run, n * O2N_COMMIT_PAGE);
        }
        n = 0;
    }
    if (n >= min_pages) {
        cb(ctx, run, n * O2N_COMMIT_PAGE);
    }
    return zero;
}

uint64_t o2n_commit_scan(const O2nCommit *c, uint64_t *cursor, O2nCommitChunkFn fn, void *ctx)
{
    uint64_t chunks = c->limit >> c->shift;
    if (!chunks) {
        return 0;
    }
    uint64_t start = *cursor < chunks ? *cursor : 0;
    uint64_t visited = 0;
    for (uint64_t k = 0; k < chunks; k++) {
        uint64_t idx = start + k < chunks ? start + k : start + k - chunks;
        uint64_t addr = c->base + (idx << c->shift);
        if (!o2n_commit_mapped(c, addr)) {
            continue;
        }
        visited++;
        *cursor = idx + 1 < chunks ? idx + 1 : 0;
        if (!fn(ctx, addr)) {
            break;
        }
    }
    return visited;
}

O2nReclaimResult o2n_commit_reclaim(O2nCommit *c, uint64_t addr, uint64_t size,
                                    const O2nReclaimOps *ops)
{
    uint64_t chunk = 1ULL << c->shift;
    if (!size || ((addr | size) & (O2N_COMMIT_PAGE - 1)) || addr + size < addr ||
        !o2n_commit_mapped(c, addr) || !o2n_commit_inside(c, addr + size - 1) ||
        ((addr - c->base) >> c->shift) != ((addr + size - 1 - c->base) >> c->shift)) {
        return O2N_RECLAIM_BUSY;
    }
    bool whole = size == chunk;
    if ((!whole && !c->holes) || !ops->plain(addr, size)) {
        return O2N_RECLAIM_BUSY;
    }
    if (ops->protect(addr, size, false)) {
        return O2N_RECLAIM_BUSY;
    }
    if (ops->all_zero((const void *)(uintptr_t)addr, size) != 1) {
        ops->protect(addr, size, true);
        return O2N_RECLAIM_NOT_ZERO;
    }
    uint64_t idx = (addr - c->base) >> c->shift;
    if (whole) {
        uint64_t bit = 1ULL << (idx % 64);
        __atomic_fetch_and(&c->bitmap[idx / 64], ~bit, __ATOMIC_ACQ_REL);
        if (ops->unmap(addr, size)) {
            __atomic_fetch_or(&c->bitmap[idx / 64], bit, __ATOMIC_ACQ_REL);
            ops->protect(addr, size, true);
            return O2N_RECLAIM_FAILED;
        }
        __atomic_fetch_sub(&c->chunks, 1, __ATOMIC_RELAXED);
        /* As in o2n_commit_drop: marked again meanwhile means mapped. */
        if (bit_set(c, idx)) {
            c->map(addr, size);
        }
    } else {
        mark_hole(c, idx);
        if (ops->unmap(addr, size)) {
            ops->protect(addr, size, true);
            return O2N_RECLAIM_FAILED;
        }
        mark_hole(c, idx);
    }
    __atomic_fetch_add(&c->reclaimed, size / O2N_COMMIT_PAGE, __ATOMIC_RELAXED);
    return O2N_RECLAIM_DONE;
}

uint64_t o2n_commit_mapped_bytes(const O2nCommit *c, uint64_t addr, uint64_t size)
{
    uint64_t limit = __atomic_load_n(&c->limit, __ATOMIC_ACQUIRE);
    if (!size || !limit) {
        return 0;
    }
    uint64_t end = addr + size;
    if (end < addr) {
        end = UINT64_MAX;
    }
    uint64_t lo = addr > c->base ? addr : c->base;
    uint64_t hi = end < c->base + limit ? end : c->base + limit;
    if (lo >= hi) {
        return 0;
    }
    uint64_t first = (lo - c->base) >> c->shift;
    uint64_t last = (hi - 1 - c->base) >> c->shift;
    uint64_t n = 0;
    for (uint64_t idx = first; idx <= last; idx++) {
        n += bit_set(c, idx);
    }
    return n << c->shift;
}

int32_t o2n_commit_zero_pages(const O2nCommit *c, uint64_t addr, uint32_t page,
                              O2nAllZeroFn all_zero)
{
    uint64_t chunk = 1ULL << c->shift;
    addr &= ~(chunk - 1);
    if (!page || (page & (page - 1)) || page > chunk || page < 8 || !o2n_commit_mapped(c, addr)) {
        return -1;
    }
    int32_t zero = 0;
    for (uint64_t p = addr; p < addr + chunk; p += page) {
        int z = all_zero((const void *)(uintptr_t)p, page);
        if (z < 0) {
            return -1;
        }
        zero += z;
    }
    return zero;
}

uint64_t o2n_commit_zero_fill(const O2nCommit *c, uint64_t addr, uint64_t size,
                              O2nCommitFillFn fill, void *ctx)
{
    if (!size) {
        return 0;
    }
    uint64_t chunk = 1ULL << c->shift;
    uint64_t end = addr + size;
    uint64_t lo = (addr + chunk - 1) & ~(chunk - 1), hi = end & ~(chunk - 1);
    if (end < addr || lo < addr || hi <= lo || !o2n_commit_inside(c, lo) ||
        !o2n_commit_inside(c, hi - 1)) {
        fill(ctx, addr, size);
        return 0;
    }
    if (lo > addr) {
        fill(ctx, addr, lo - addr);
    }
    uint64_t run = 0, skipped = 0;
    bool in_run = false;
    for (uint64_t p = lo; p < hi; p += chunk) {
        uint64_t idx = (p - c->base) >> c->shift;
        if (!bit_set(c, idx)) {
            /* A swapped chunk's content is zero from here on. Read back
               meanwhile, it is mapped now, and filled below. */
            o2n_commit_take_swapped(c, idx);
        }
        if (bit_set(c, idx)) {
            if (!in_run) {
                run = p;
                in_run = true;
            }
            continue;
        }
        if (in_run) {
            fill(ctx, run, p - run);
            in_run = false;
        }
        skipped++;
    }
    if (in_run) {
        fill(ctx, run, hi - run);
    }
    if (end > hi) {
        fill(ctx, hi, end - hi);
    }
    return skipped;
}

uint64_t o2n_commit_bytes(const O2nCommit *c)
{
    return __atomic_load_n(&c->chunks, __ATOMIC_RELAXED) << c->shift;
}

uint32_t o2n_commit_release(O2nCommit *c, O2nCommitMapFn unmap)
{
    uint32_t first_rc = 0;
    uint64_t chunks = c->cap >> c->shift;
    for (uint64_t idx = 0; idx < chunks; idx++) {
        if (!bit_set(c, idx)) {
            continue;
        }
        uint32_t rc = unmap(c->base + (idx << c->shift), 1ULL << c->shift);
        if (rc && !first_rc) {
            first_rc = rc;
        }
    }
    size_t words = o2n_commit_bitmap_words(c->cap, c->shift);
    for (size_t k = 0; k < words; k++) {
        __atomic_store_n(&c->bitmap[k], 0, __ATOMIC_RELEASE);
        if (c->holes) {
            __atomic_store_n(&c->holes[k], 0, __ATOMIC_RELEASE);
        }
    }
    c->reclaimed = 0;
    c->chunks = c->faults = c->repeats = c->pre = 0;
    c->fail_rc = c->fail_count = 0;
    c->fail_addr = 0;
    c->pc_other = 0;
    c->repeat_far = 0;
    c->repeat_run = c->gave_up = 0;
    clear_pcs(c);
    return first_rc;
}

/* Insertion into out (got of n used), kept sorted by count, largest first. */
static void top_insert(O2nCommitPc *out, uint32_t n, uint32_t *got, O2nCommitPc e)
{
    uint32_t pos = *got < n ? *got : n;
    while (pos > 0 && out[pos - 1].count < e.count) {
        if (pos < n) {
            out[pos] = out[pos - 1];
        }
        pos--;
    }
    if (pos < n) {
        out[pos] = e;
        if (*got < n) {
            (*got)++;
        }
    }
}

uint32_t o2n_commit_top_pcs(const O2nCommit *c, O2nCommitPc *out, uint32_t n, uint64_t *other)
{
    uint32_t got = 0;
    uint64_t rest = c->pc_other + c->retired_other;
    for (uint32_t k = 0; k < O2N_COMMIT_TOP_PCS; k++) {
        O2nCommitPc e = c->pcs[k];
        if (!e.count || !e.pc) {
            continue;
        }
        /* The same pair may also be retired (it came back after a quiet
           window): add its old count. */
        for (uint32_t r = 0; r < O2N_COMMIT_TOP_PCS; r++) {
            if (c->retired[r].count && c->retired[r].pc == e.pc && c->retired[r].lr == e.lr) {
                e.count += c->retired[r].count;
            }
        }
        top_insert(out, n, &got, e);
    }
    for (uint32_t r = 0; r < O2N_COMMIT_TOP_PCS; r++) {
        O2nCommitPc e = c->retired[r];
        if (!e.count) {
            continue;
        }
        bool live = false;
        for (uint32_t k = 0; k < O2N_COMMIT_TOP_PCS; k++) {
            live |= c->pcs[k].count && c->pcs[k].pc == e.pc && c->pcs[k].lr == e.lr;
        }
        if (!live) {
            top_insert(out, n, &got, e);
        }
    }
    if (other) {
        *other = rest;
    }
    return got;
}

/* Adds a pair's count to the retired list: to its entry, an empty one, or in
   place of the smallest if that is smaller (which then counts as other). */
static void retire(O2nCommit *c, O2nCommitPc e)
{
    uint32_t smallest = 0;
    for (uint32_t r = 0; r < O2N_COMMIT_TOP_PCS; r++) {
        O2nCommitPc *x = &c->retired[r];
        if (x->count && x->pc == e.pc && x->lr == e.lr) {
            x->count += e.count;
            return;
        }
        if (x->count < c->retired[smallest].count) {
            smallest = r;
        }
    }
    O2nCommitPc *x = &c->retired[smallest];
    if (x->count >= e.count) {
        c->retired_other += e.count;
        return;
    }
    c->retired_other += x->count;
    *x = (O2nCommitPc){e.pc, e.count, e.lr, 0};
}

uint32_t o2n_commit_window_pcs(O2nCommit *c, O2nCommitPc *out, uint32_t n, uint64_t *other)
{
    uint32_t got = 0;
    for (uint32_t k = 0; k < O2N_COMMIT_TOP_PCS; k++) {
        O2nCommitPc *p = &c->pcs[k];
        uint64_t pc = __atomic_load_n(&p->pc, __ATOMIC_RELAXED);
        uint64_t count = __atomic_load_n(&p->count, __ATOMIC_RELAXED);
        if (!count) {
            continue;
        }
        uint64_t delta = count > p->seen ? count - p->seen : 0;
        if (delta && pc) {
            top_insert(out, n, &got, (O2nCommitPc){pc, delta, p->lr, 0});
        }
        if (delta) {
            p->seen = count;
            continue;
        }
        /* Quiet in this window: retire it and free the slot. The pc goes
           first, so the exception entry sees an empty slot. */
        if (pc) {
            retire(c, (O2nCommitPc){pc, count, p->lr, 0});
        }
        __atomic_store_n(&p->pc, 0, __ATOMIC_RELAXED);
        p->lr = 0;
        p->seen = 0;
        __atomic_store_n(&p->count, 0, __ATOMIC_RELAXED);
    }
    uint64_t po = __atomic_load_n(&c->pc_other, __ATOMIC_RELAXED);
    if (other) {
        *other = po > c->other_seen ? po - c->other_seen : 0;
    }
    c->other_seen = po;
    return got;
}
