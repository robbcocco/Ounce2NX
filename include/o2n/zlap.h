#ifndef O2N_ZLAP_H
#define O2N_ZLAP_H

#include <stdbool.h>
#include <stdint.h>

/* RAM compression's laps (src/runtime/reclaim.c). A chunk brought back, one
   that does not compress, one held and one an SVC in flight names wait for
   the next lap before they are tried again. A lap comes when a scan found
   fewer candidates than a batch (every candidate had its turn), at most
   every `every` ns, and whatever the scan found once `force` ns went by
   without one. The second rule matters when every scan finds a full batch
   (chunks an SVC names stay candidates): without it no lap would come, and
   chunks brought back would never be compressed again. */
typedef enum {
    O2N_ZLAP_CALM,    /* a background pass */
    O2N_ZLAP_SHORT,   /* below the urgent free memory */
    O2N_ZLAP_WAITING, /* a game thread waits for memory (it gives up after 2 s) */
} O2nZlapLevel;

typedef struct {
    uint64_t every, force;
} O2nZlapTimes;

static inline O2nZlapTimes o2n_zlap_times(O2nZlapLevel level)
{
    const uint64_t s = 1000000000ull;
    switch (level) {
    case O2N_ZLAP_WAITING:
        return (O2nZlapTimes){0, s};
    case O2N_ZLAP_SHORT:
        return (O2nZlapTimes){5 * s, 10 * s};
    default:
        return (O2nZlapTimes){30 * s, 60 * s};
    }
}

/* found of batch candidates, since_ns after the last lap. */
static inline bool o2n_zlap_due(O2nZlapLevel level, uint32_t found, uint32_t batch,
                                uint64_t since_ns)
{
    O2nZlapTimes t = o2n_zlap_times(level);
    return (found < batch && since_ns >= t.every) || since_ns >= t.force;
}

#endif
