/* The live scene size (o2n/livesize.h). */

#include "o2n/livesize.h"

#include <string.h>

void o2n_live_init(O2nLiveSize *l, uint32_t rw, uint32_t rh, uint32_t fw, uint32_t fh,
                   uint32_t sw, uint32_t sh)
{
    memset(l, 0, sizeof(*l));
    l->rw = rw;
    l->rh = rh;
    l->sw = sw;
    l->sh = sh;
    if (sw && sh && fw < rw && fh < rh && (rw - fw) % sw == 0 && (rh - fh) % sh == 0 &&
        (rw - fw) / sw == (rh - fh) / sh) {
        l->steps = (rw - fw) / sw;
    }
}

uint64_t o2n_live_size(const O2nLiveSize *l)
{
    uint64_t w = l->rw - l->at * l->sw, h = l->rh - l->at * l->sh;
    return w | h << 32;
}

bool o2n_live_note(O2nLiveSize *l, uint64_t ns, uint64_t budget_ns, uint64_t of, uint64_t hold)
{
    if (!l->steps || !ns || !budget_ns || of <= l->last_of) {
        return false; /* fixed, or nothing new */
    }
    l->last_of = of;
    if (of < l->hold_to) {
        return false; /* a frame made at the size before the last step */
    }
    /* Frames under the budget count toward a step up only below the render
       size. */
    l->count.shrunk = l->at > 0;
    int side = o2n_sgt_step(&l->count, ns, budget_ns * O2N_LIVE_OVER / 100u,
                            budget_ns * O2N_LIVE_UNDER / 100u, O2N_LIVE_OVER_N, O2N_LIVE_UNDER_N);
    if (side < 0 || (side == 0 && l->at >= l->steps)) {
        return false;
    }
    if (side == 0) {
        /* Down to the first step whose pixels fit the aim: the GPU time
           taken to follow the width squared (the height keeps the ratio). */
        uint64_t w = l->rw - l->at * l->sw;
        uint64_t aim = budget_ns * O2N_LIVE_AIM / 100u;
        uint32_t k = l->at + 1;
        for (; k < l->steps; k++) {
            uint64_t wk = l->rw - k * l->sw;
            if (wk * wk * ns <= aim * w * w) {
                break;
            }
        }
        l->at = k;
        l->downs++;
    } else {
        /* Up as far as the load says, at least one step: the largest size
           whose pixels keep the figure at the aim (the GPU time taken to
           follow the width squared, as down; it does not all follow, so the
           guess is on the safe side). */
        uint64_t w = l->rw - l->at * l->sw;
        uint64_t aim = budget_ns * O2N_LIVE_AIM / 100u;
        uint32_t k = l->at - 1;
        for (; k > 0; k--) {
            uint64_t wk = l->rw - (k - 1) * l->sw;
            if (wk * wk * ns > aim * w * w) {
                break;
            }
        }
        l->at = k;
        l->ups++;
    }
    l->hold_to = hold;
    return true;
}
