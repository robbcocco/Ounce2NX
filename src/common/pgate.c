#include <stddef.h>

#include "o2n/pgate.h"

uint32_t o2n_pgate_k_max(uint32_t k_max)
{
    return !k_max || k_max > O2N_PGATE_KMAX ? O2N_PGATE_KMAX : k_max;
}

uint32_t o2n_pgate_k_min(uint32_t fps_limit, uint32_t k_max)
{
    k_max = o2n_pgate_k_max(k_max);
    if (!fps_limit || fps_limit >= 60) {
        return 1;
    }
    uint32_t k = (60u + fps_limit - 1u) / fps_limit;
    return k > k_max ? k_max : k;
}

bool o2n_pgate_frame(O2nPgateFrames *f, uint32_t k, bool own)
{
    if (k < 1) {
        k = 1;
    }
    f->frames++;
    uint32_t n = f->since + 1u;
    if (n >= k) {
        if (k == 1 || own || n >= 2u * k - 1u) {
            f->forced += k > 1 && !own;
            f->last_group = n;
            f->since = 0;
            f->shown++;
            return true;
        }
        f->waited++;
    }
    f->since++;
    return false;
}

void o2n_pgate_restart(O2nPgateFrames *f)
{
    f->since = 0;
}

void o2n_pgate_ctl_init(O2nPgateCtl *c, uint32_t fps_limit, uint32_t k_max)
{
    *c = (O2nPgateCtl){0};
    c->k_max = o2n_pgate_k_max(k_max);
    c->k_min = o2n_pgate_k_min(fps_limit, c->k_max);
    c->k = c->k_min;
    c->spare_need = O2N_PGATE_SPARE_N;
}

uint32_t o2n_pgate_ctl_note(O2nPgateCtl *c, uint32_t group, uint64_t took_us, uint64_t need_us)
{
    return o2n_pgate_ctl_note_fewer(c, group, took_us, need_us, need_us);
}

uint32_t o2n_pgate_ctl_note_fewer(O2nPgateCtl *c, uint32_t group, uint64_t took_us,
                                  uint64_t need_us, uint64_t fewer_us)
{
    if (!group) {
        return c->k;
    }
    c->groups++;
    if (c->since_down && ++c->since_down > O2N_PGATE_SPARE_N) {
        /* The last fall held. */
        c->since_down = 0;
        c->spare_need = O2N_PGATE_SPARE_N;
    }
    uint64_t budget = (uint64_t)group * O2N_PGATE_FRAME_US;
    uint64_t spent = need_us > took_us ? need_us : took_us;
    if (spent > budget + O2N_PGATE_HITCH_US) {
        c->hitches++;
        c->spare = 0;
        return c->k;
    }
    /* The timing arrives some frames late: a group made before k rose says
       nothing about the new k, one made before k fell nothing about spare
       time. */
    if (group == c->k && c->settle) {
        /* Waited for the frames of the old, higher k (O2N_PGATE_SETTLE_N). */
        c->settle--;
    } else if (group >= c->k) {
        c->lag_us += (int64_t)spent - (int64_t)budget - c->lag_us / 8;
        if (c->lag_us < 0) {
            c->lag_us = 0;
        }
        if (c->lag_us > (int64_t)O2N_PGATE_LAG_US && c->k < c->k_max) {
            c->k++;
            c->ups++;
            c->lag_us = 0;
            c->spare = 0;
            c->settle = 0;
            if (c->since_down) {
                /* The fall did not hold. */
                c->since_down = 0;
                c->spare_need = c->spare_need * 2u < O2N_PGATE_SPARE_MAX
                                    ? c->spare_need * 2u
                                    : O2N_PGATE_SPARE_MAX;
            }
            return c->k;
        }
    }
    /* Spare time: the work of a group of one frame fewer would fit in k - 1
       refreshes with a quarter left. Only a measured group counts (need_us
       and fewer_us known). */
    bool spare = group <= c->k && c->k > c->k_min && need_us && fewer_us &&
                 c->lag_us < (int64_t)O2N_PGATE_FRAME_US / 2 &&
                 fewer_us * 100u < (uint64_t)(c->k - 1u) * O2N_PGATE_FRAME_US * 75u;
    c->spare = spare ? c->spare + 1u : 0;
    if (c->spare >= c->spare_need) {
        c->k--;
        c->downs++;
        c->lag_us = 0;
        c->spare = 0;
        c->settle = O2N_PGATE_SETTLE_N;
        c->since_down = 1;
    }
    if (c->k < c->k_min) {
        c->k = c->k_min;
    }
    return c->k;
}

void o2n_steps_init(O2nSteps *s, uint32_t fps_limit, uint32_t k_max)
{
    *s = (O2nSteps){0};
    s->k_max = o2n_pgate_k_max(k_max);
    s->k_min = o2n_pgate_k_min(fps_limit, s->k_max);
}

uint32_t o2n_steps_next(O2nSteps *s, uint64_t took_us)
{
    const int64_t frame = (int64_t)O2N_PGATE_FRAME_US;
    uint32_t k = s->k_min;
    if (!took_us || took_us > O2N_STEPS_GAP_US) {
        s->gaps += took_us != 0;
        s->carry_us = 0;
    } else {
        /* carry_us is at least -frame / 2, so t + frame / 2 is above 0. */
        int64_t t = (int64_t)took_us + s->carry_us;
        int64_t n = (t + frame / 2) / frame;
        k = n < (int64_t)s->k_min ? s->k_min : n > (int64_t)s->k_max ? s->k_max : (uint32_t)n;
        /* What the least and the most cut off is not owed: a frame shorter
           than its hold is shown for the hold, and a game too slow for the
           most runs slow. */
        int64_t c = t - (int64_t)k * frame;
        s->carry_us = (int32_t)(c < -frame / 2 ? -frame / 2 : c > frame / 2 ? frame / 2 : c);
    }
    s->frames++;
    s->steps += k;
    s->by_k[k]++;
    return k;
}

int o2n_sgt_step(O2nSgtCount *c, uint64_t ns, uint64_t over, uint64_t under, uint32_t over_n,
                 uint32_t under_n)
{
    int side = -1;
    if (ns > over) {
        c->count = (c->count < 0 ? c->count : 0) - 1;
        side = c->count <= -(int32_t)over_n ? 0 : -1;
    } else if (ns < under) {
        c->count++;
        side = c->count >= (int32_t)under_n ? 1 : -1;
    } else {
        c->count = 0;
    }
    if (side < 0) {
        return -1;
    }
    c->count = 0;
    if (side == 1 && !c->shrunk) {
        return -1;
    }
    c->shrunk = true;
    return side;
}

uint64_t o2n_repeat_hash(const void *p, uint32_t n, uint64_t seed)
{
    const uint8_t *b = p;
    uint64_t h = 0xcbf29ce484222325ull ^ seed;
    for (uint32_t i = 0; i < n; i++) {
        h ^= b[i];
        h *= 0x100000001b3ull;
    }
    return h ? h : 1;
}

static uint32_t repeat_home(uint64_t key)
{
    uint64_t x = key ^ (key >> 29);
    x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 32;
    return (uint32_t)x & (O2N_REPEAT_SLOTS - 1);
}

bool o2n_repeat_seen(O2nRepeat *r, uint64_t key, uint32_t gen)
{
    bool evicted = false;
    if (!key) {
        key = 1;
    }
    uint32_t h = repeat_home(key), oldest = h;
    O2nRepeatEntry *e = NULL;
    for (uint32_t i = 0; i < O2N_REPEAT_PROBE; i++) {
        O2nRepeatEntry *c = &r->e[(h + i) & (O2N_REPEAT_SLOTS - 1)];
        if (c->key == key) {
            e = c;
            break;
        }
        if (!c->key) {
            e = c;
            e->key = key;
            e->last = 0;
            e->streak = 0;
            break;
        }
        if (c->last < r->e[oldest].last) {
            oldest = (h + i) & (O2N_REPEAT_SLOTS - 1);
        }
    }
    if (!e) {
        e = &r->e[oldest];
        evicted = e->last + 1 >= gen;
        e->key = key;
        e->last = 0;
        e->streak = 0;
    }
    if (e->last == gen) {
        return evicted;
    }
    e->streak = e->last && e->last + 1 == gen && e->streak < 0xffffffffu ? e->streak + 1 : 1;
    e->last = gen;
    return evicted;
}

uint32_t o2n_repeat_streak(const O2nRepeat *r, uint64_t key, uint32_t gen)
{
    if (!key) {
        key = 1;
    }
    uint32_t h = repeat_home(key);
    for (uint32_t i = 0; i < O2N_REPEAT_PROBE; i++) {
        const O2nRepeatEntry *c = &r->e[(h + i) & (O2N_REPEAT_SLOTS - 1)];
        if (c->key == key) {
            return c->last == gen ? c->streak : 0;
        }
        if (!c->key) {
            return 0;
        }
    }
    return 0;
}

uint32_t o2n_repeat_age(const O2nRepeat *r, uint64_t key, uint32_t gen)
{
    if (!key) {
        key = 1;
    }
    uint32_t h = repeat_home(key);
    for (uint32_t i = 0; i < O2N_REPEAT_PROBE; i++) {
        const O2nRepeatEntry *c = &r->e[(h + i) & (O2N_REPEAT_SLOTS - 1)];
        if (c->key == key) {
            return c->last && c->last <= gen ? gen - c->last : UINT32_MAX;
        }
        if (!c->key) {
            return UINT32_MAX;
        }
    }
    return UINT32_MAX;
}
