#ifndef O2N_ZHEAT_H
#define O2N_ZHEAT_H

#include <stdbool.h>
#include <stdint.h>

/* RAM compression's backoff for chunks the game keeps using
   (zram_hot_backoff, src/runtime/zram.c). Without it a chunk brought back a
   second time (or touched again on probation) is kept out for
   ZRAM_HOT_LAPS laps, all such chunks let go together every ZRAM_HOT_LAPS
   laps, so one made hot just before goes again a lap later. Each time it
   comes back, the thread that touches it waits for the restore.

   With the backoff each chunk keeps a level and the lap it may go again
   (laps count in 16 bits and compare across the wrap). Brought back again
   within its last time out plus as long again, the level goes up and the
   chunk is out twice as long: 4, 8, 16, 32, then 64 laps. Left alone for
   longer than that, the level goes down one. */

#define O2N_ZHEAT_MAX 5u

static inline uint16_t o2n_zheat_laps(uint8_t level)
{
    return (uint16_t)(2u << level);
}

/* Lap now; until the lap it may go again. */
static inline bool o2n_zheat_out(uint16_t until, uint16_t now)
{
    return (int16_t)(uint16_t)(until - now) > 0;
}

/* Brought back again at lap now: the new level and until. A level of 0
   is a chunk never backed off. */
static inline void o2n_zheat_back(uint8_t *level, uint16_t *until, uint16_t now)
{
    uint8_t l = *level;
    if (l && (int16_t)(uint16_t)(now - *until) >= (int16_t)o2n_zheat_laps(l)) {
        l--; /* away longer than its last time out: cooler */
    } else if (l < O2N_ZHEAT_MAX) {
        l++;
    }
    if (!l) {
        l = 1;
    }
    *level = l;
    *until = (uint16_t)(now + o2n_zheat_laps(l));
}

#endif
