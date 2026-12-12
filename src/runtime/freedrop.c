/* Frees of lazy memory: see include/o2n/freedrop.h. A game-thread object:
   no libnx, no newlib, no FP registers. */
#include "o2n/freedrop.h"

#include "o2n/commit.h"
#include "o2n/commit_boot.h"

O2nFreeDrop g_o2n_free_drop;
O2nParkSet g_o2n_park;

typedef uint64_t (*SizeOfFn)(const void *allocator, const void *p);
typedef void (*FreeFn)(const void *allocator, void *p);

/* How far above the hook's own frame the caller's frame records may lie. */
#define PARK_STACK (1ull << 20)

static void drop(const void *allocator, void *p)
{
    O2nCommit *c = &g_o2n_commit;
    uint64_t a = (uint64_t)(uintptr_t)p;
    if (!a || (a & 0xfff) || !o2n_commit_inside(c, a)) {
        return;
    }
    uint64_t chunk = 1ull << c->shift;
    uint64_t size = ((SizeOfFn)(uintptr_t)g_o2n_free_drop.size_of)(allocator, p);
    if (size < 3 * chunk) {
        return;
    }
    /* The chunks wholly inside, but not those of its first and last bytes. */
    uint64_t lo = (a + chunk) & ~(chunk - 1), hi = (a + size - 1) & ~(chunk - 1);
    uint64_t n = 0;
    for (uint64_t x = lo; x < hi && o2n_commit_inside(c, x); x += chunk) {
        if (o2n_commit_has_holes(c, x)) {
            continue;
        }
        bool mapped = o2n_commit_unmapped(c, x, chunk) == 0;
        if (o2n_commit_drop(c, x, o2n_commit_svc_unmap) == 0 && mapped) {
            n++;
        }
    }
    if (n) {
        __atomic_add_fetch(&g_o2n_free_drop.frees, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_o2n_free_drop.chunks, n, __ATOMIC_RELAXED);
    }
}

static uint32_t word(const O2nPark *e)
{
    return __atomic_load_n(&e->word, __ATOMIC_ACQUIRE);
}

static bool word_cas(O2nPark *e, uint32_t *from, uint32_t to)
{
    return __atomic_compare_exchange_n(&e->word, from, to, false, __ATOMIC_ACQ_REL,
                                       __ATOMIC_ACQUIRE);
}

static uint32_t with_state(uint32_t w, uint32_t s)
{
    return (w & ~O2N_PARK_STATE) | s;
}

/* Frees the parked blocks no GPU block is kept over any more (RELEASE). */
static void release(void)
{
    if (!__atomic_load_n(&g_o2n_park.release, __ATOMIC_ACQUIRE)) {
        return;
    }
    for (uint32_t i = 0; i < O2N_PARK_N; i++) {
        O2nPark *e = &g_o2n_park.e[i];
        uint32_t w = word(e);
        if ((w & O2N_PARK_STATE) != O2N_PARK_RELEASE) {
            continue;
        }
        void *p = (void *)(uintptr_t)e->addr;
        const void *allocator = e->allocator;
        if (!word_cas(e, &w, with_state(w, O2N_PARK_EMPTY))) {
            continue;
        }
        __atomic_sub_fetch(&g_o2n_park.release, 1, __ATOMIC_ACQ_REL);
        __atomic_add_fetch(&g_o2n_park.released, 1, __ATOMIC_RELAXED);
        drop(allocator, p);
        ((FreeFn)(uintptr_t)g_o2n_free_drop.body)(allocator, p);
    }
}

/* The free of a noted block: true when it is parked (or was already: a
   second free of a parked block is the game's own bug, and the allocator
   must not get memory a GPU block is kept over). */
static bool park(uint64_t a)
{
    for (uint32_t i = 0; i < O2N_PARK_N; i++) {
        O2nPark *e = &g_o2n_park.e[i];
        uint32_t w = word(e);
        uint32_t s = w & O2N_PARK_STATE, gen = w & ~(O2N_PARK_STATE | O2N_PARK_KEPT);
        if (s == O2N_PARK_EMPTY || s == O2N_PARK_WRITING || e->addr != a) {
            continue;
        }
        /* The same note throughout (the generation): another may take the
           entry once this one is not live. */
        while ((w & O2N_PARK_STATE) == O2N_PARK_LIVE &&
               (w & ~(O2N_PARK_STATE | O2N_PARK_KEPT)) == gen) {
            bool kept = (w & O2N_PARK_KEPT) != 0;
            if (kept) {
                /* Stamped while still LIVE (this thread owns the block's Free):
                   o2n_park_take picks the oldest parked entry (FIFO). */
                e->seq = __atomic_add_fetch(&g_o2n_park.park_seq, 1, __ATOMIC_RELAXED);
            }
            if (word_cas(e, &w, with_state(w, kept ? O2N_PARK_PARKED : O2N_PARK_EMPTY))) {
                if (kept) {
                    __atomic_add_fetch(&g_o2n_park.parked, 1, __ATOMIC_RELAXED);
                }
                return kept;
            }
        }
        if ((w & ~(O2N_PARK_STATE | O2N_PARK_KEPT)) == gen &&
            (w & O2N_PARK_STATE) == O2N_PARK_PARKED) {
            return true;
        }
    }
    return false;
}

bool o2n_free_drop(const void *allocator, void *p)
{
    uint64_t a = (uint64_t)(uintptr_t)p;
    if (g_o2n_free_drop.alloc_body && a && !(a & 0xfff)) {
        bool parked = park(a);
        release();
        if (parked) {
            return true;
        }
    }
    drop(allocator, p);
    return false;
}

/* The call site: the caller's return address and those of the frames above
   it, while their frame records lie on this thread's stack (above this
   frame) and go up it. */
static void site_of(uint64_t lr, uint64_t fp, uint64_t site[O2N_PARK_SITE_N])
{
    uint64_t sp = (uint64_t)(uintptr_t)__builtin_frame_address(0);
    site[0] = lr;
    for (uint32_t k = 1; k < O2N_PARK_SITE_N; k++) {
        site[k] = 0;
    }
    for (uint32_t k = 1; k < O2N_PARK_SITE_N; k++) {
        if ((fp & 0xf) || fp <= sp || fp - sp > PARK_STACK) {
            break;
        }
        const uint64_t *rec = (const uint64_t *)(uintptr_t)fp;
        site[k] = rec[1];
        if (rec[0] <= fp) {
            break;
        }
        fp = rec[0];
    }
}

static bool site_eq(const uint64_t a[O2N_PARK_SITE_N], const uint64_t b[O2N_PARK_SITE_N])
{
    for (uint32_t k = 0; k < O2N_PARK_SITE_N; k++) {
        if (a[k] != b[k]) {
            return false;
        }
    }
    return true;
}

void *o2n_park_take(const void *allocator, uint64_t size, uint64_t align, uint64_t lr,
                    uint64_t fp)
{
    release();
    uint64_t site[O2N_PARK_SITE_N];
    site_of(lr, fp, site);
    /* Pick the oldest matching parked entry (FIFO), retrying if another thread
       claims it first. */
    for (;;) {
        int32_t best = -1;
        uint32_t best_w = 0;
        uint64_t best_seq = UINT64_MAX;
        uint64_t best_addr = 0;
        for (uint32_t i = 0; i < O2N_PARK_N; i++) {
            O2nPark *e = &g_o2n_park.e[i];
            uint32_t w = word(e);
            /* The fields read after the word, checked by the swap of the word
               (its generation changes with them). */
            if ((w & O2N_PARK_STATE) != O2N_PARK_PARKED || e->size != size || e->align != align ||
                e->allocator != allocator || !site_eq(e->site, site)) {
                continue;
            }
            uint64_t seq = e->seq;
            if (best < 0 || seq < best_seq) {
                best = (int32_t)i;
                best_w = w;
                best_seq = seq;
                best_addr = e->addr;
            }
        }
        if (best < 0) {
            return NULL;
        }
        O2nPark *e = &g_o2n_park.e[best];
        if (word_cas(e, &best_w, with_state(best_w, O2N_PARK_LIVE))) {
            __atomic_add_fetch(&g_o2n_park.taken, 1, __ATOMIC_RELAXED);
            return (void *)(uintptr_t)best_addr;
        }
    }
}

void o2n_park_note(const void *allocator, uint64_t size, uint64_t align, uint64_t lr,
                   uint64_t fp, void *block)
{
    uint64_t a = (uint64_t)(uintptr_t)block;
    if (!a || (a & 0xfff) || !o2n_commit_inside(&g_o2n_commit, a)) {
        return;
    }
    /* Notes of blocks freed unseen (a Reallocate frees inside) over this one
       go. */
    for (uint32_t i = 0; i < O2N_PARK_N; i++) {
        O2nPark *e = &g_o2n_park.e[i];
        uint32_t w = word(e);
        if ((w & (O2N_PARK_STATE | O2N_PARK_KEPT)) == O2N_PARK_LIVE && e->addr < a + size &&
            a < e->addr + e->size) {
            word_cas(e, &w, with_state(w, O2N_PARK_EMPTY));
        }
    }
    uint64_t site[O2N_PARK_SITE_N];
    site_of(lr, fp, site);
    /* An empty entry, else (second round) the next live one with no GPU
       block kept over it; a block under O2N_PARK_MIN (a page-aligned one)
       never takes the note of a larger one, which an NVN pool may still be
       made over. */
    for (uint32_t k = 0; k < 2 * O2N_PARK_N; k++) {
        uint32_t i = __atomic_fetch_add(&g_o2n_park.cursor, 1, __ATOMIC_RELAXED) % O2N_PARK_N;
        O2nPark *e = &g_o2n_park.e[i];
        uint32_t w = word(e);
        uint32_t s = w & (O2N_PARK_STATE | O2N_PARK_KEPT);
        if (s != O2N_PARK_EMPTY &&
            (k < O2N_PARK_N || s != O2N_PARK_LIVE ||
             (size < O2N_PARK_MIN && e->size >= O2N_PARK_MIN))) {
            continue;
        }
        if (!word_cas(e, &w, with_state(w, O2N_PARK_WRITING))) {
            continue;
        }
        __atomic_add_fetch(&g_o2n_park.noted, 1, __ATOMIC_RELAXED);
        if (s != O2N_PARK_EMPTY) {
            __atomic_add_fetch(&g_o2n_park.evicted, 1, __ATOMIC_RELAXED);
        }
        e->addr = a;
        e->size = size;
        e->align = align;
        e->allocator = allocator;
        for (uint32_t j = 0; j < O2N_PARK_SITE_N; j++) {
            e->site[j] = site[j];
        }
        e->seq = 0;
        __atomic_store_n(&e->word, with_state(w + O2N_PARK_GEN_ONE, O2N_PARK_LIVE),
                         __ATOMIC_RELEASE);
        return;
    }
    __atomic_add_fetch(&g_o2n_park.unnoted, 1, __ATOMIC_RELAXED);
}
