/* Frees of lazy memory: see include/o2n/freedrop.h. A game-thread object:
   no libnx, no newlib, no FP registers. */
#include "o2n/freedrop.h"

#include "o2n/commit.h"
#include "o2n/commit_boot.h"

O2nFreeDrop g_o2n_free_drop;

typedef uint64_t (*SizeOfFn)(const void *allocator, const void *p);

void o2n_free_drop(const void *allocator, void *p)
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
