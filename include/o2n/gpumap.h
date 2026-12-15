/*
 * gpu_map_quick (src/runtime/nvn_dk.c gpu_commit): whether a GPU map of new
 * lazy memory that would cut into the headroom kept for the game's heap is
 * made at once instead of after the service thread's own reclaim pass and
 * up to 100 ms of waits. Portable: tested on the host.
 *
 * After 100 ms of waits a map keeps only `floor` (4 MiB) free and takes the
 * memory anyway. Those waits hold the graphics service thread, so every
 * other graphics call waits too, often for a small block that fits above
 * the floor all along.
 *
 * A block small next to the headroom (at most a quarter of it) that fits
 * above the floor is mapped at once: the same memory the wait would take
 * 100 ms later. A larger block, or one that does not fit above the floor,
 * still waits.
 */
#ifndef O2N_GPUMAP_H
#define O2N_GPUMAP_H

#include <stdbool.h>
#include <stdint.h>

static inline bool o2n_gpu_map_now(uint64_t used, uint64_t total, uint64_t need,
                                   uint64_t headroom, uint64_t floor)
{
    if (!need || used > total || need > total - used) {
        return false;
    }
    if (need > headroom / 4) {
        return false;
    }
    return total - used - need >= floor;
}

#endif
