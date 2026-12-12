/* Address spans for lookups from any thread, one writer (o2n/spanset.h). */

#include "o2n/spanset.h"

#define LD(p) __atomic_load_n((p), __ATOMIC_RELAXED)
#define ST(p, v) __atomic_store_n((p), (v), __ATOMIC_RELAXED)

static void w_begin(O2nSpanSet *s)
{
    ST(&s->seq, LD(&s->seq) + 1);
    __atomic_thread_fence(__ATOMIC_RELEASE);
}

static void w_end(O2nSpanSet *s)
{
    __atomic_store_n(&s->seq, LD(&s->seq) + 1, __ATOMIC_RELEASE);
}

static void put(O2nSpan *d, const O2nSpan *v)
{
    ST(&d->lo, v->lo);
    ST(&d->hi, v->hi);
    ST(&d->tag, v->tag);
    ST(&d->aux, v->aux);
}

/* The first span whose lo is above a, from 0 to n. */
static uint32_t upper(const O2nSpan *e, uint32_t n, uint64_t a)
{
    uint32_t lo = 0, hi = n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (LD(&e[mid].lo) <= a) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

bool o2n_spanset_add(O2nSpanSet *s, uint64_t lo, uint64_t hi, uint32_t tag, uint32_t aux)
{
    if (hi <= lo) {
        return true;
    }
    uint32_t n = s->n;
    uint32_t at = upper(s->e, n, lo);
    bool overlap = (at > 0 && s->e[at - 1].hi > lo) || (at < n && s->e[at].lo < hi);
    if (overlap || n >= O2N_SPANSET_CAP) {
        __atomic_store_n(&s->lost, 1, __ATOMIC_RELEASE);
        return false;
    }
    O2nSpan v = {lo, hi, tag, aux};
    w_begin(s);
    for (uint32_t i = n; i > at; i--) {
        put(&s->e[i], &s->e[i - 1]);
    }
    put(&s->e[at], &v);
    ST(&s->n, n + 1);
    w_end(s);
    return true;
}

uint32_t o2n_spanset_drop(O2nSpanSet *s, uint32_t tag)
{
    uint32_t n = s->n, k = 0;
    for (uint32_t i = 0; i < n && !k; i++) {
        k = s->e[i].tag == tag;
    }
    if (!k) {
        return 0;
    }
    w_begin(s);
    uint32_t out = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (s->e[i].tag != tag) {
            if (out != i) {
                put(&s->e[out], &s->e[i]);
            }
            out++;
        }
    }
    ST(&s->n, out);
    w_end(s);
    return n - out;
}

int o2n_spanset_find_span(const O2nSpanSet *s, uint64_t a, O2nSpan *out)
{
    for (int t = 0; t < 8; t++) {
        uint32_t q = __atomic_load_n(&s->seq, __ATOMIC_ACQUIRE);
        if (q & 1) {
            continue;
        }
        if (LD(&s->lost)) {
            return -1;
        }
        uint32_t n = LD(&s->n);
        if (n > O2N_SPANSET_CAP) {
            n = O2N_SPANSET_CAP;
        }
        uint32_t i = upper(s->e, n, a);
        bool in = i > 0 && a < LD(&s->e[i - 1].hi);
        O2nSpan v = {0, 0, 0, 0};
        if (in) {
            v.lo = LD(&s->e[i - 1].lo);
            v.hi = LD(&s->e[i - 1].hi);
            v.tag = LD(&s->e[i - 1].tag);
            v.aux = LD(&s->e[i - 1].aux);
        }
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (LD(&s->seq) == q) {
            *out = v;
            return in ? 1 : 0;
        }
    }
    return -1;
}

int o2n_spanset_find(const O2nSpanSet *s, uint64_t a, uint32_t *tag)
{
    O2nSpan v;
    int r = o2n_spanset_find_span(s, a, &v);
    if (r >= 0) {
        *tag = v.tag;
    }
    return r;
}
