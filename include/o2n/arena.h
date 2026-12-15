#pragma once

/*
 * The runtime's GPU arena (nvn_dk.c): heap memory past the runtime's own
 * 64 MiB newlib heap, grown with svcSetHeapSize while lazy memory is on.
 * deko3d's large allocations come from it, and so do the movie decoder's
 * buffers. Usable from any thread, game threads included (no libc: the
 * arena is an O2nSlab and growing it is one SVC).
 */

#include <stdbool.h>
#include <stddef.h>

/* NULL when lazy memory is off, the arena is at its limit or align is above
   64 KiB. Blocks of 32 KiB and more are 64 KiB aligned. */
void *o2n_gpu_arena_alloc(size_t align, size_t size);
void o2n_gpu_arena_free(void *p);
bool o2n_gpu_arena_owns(const void *p);
/* Gives the arena's free end back to the system (a decoder's frame buffers
   after its movie, an album picture's copy after its save). Any thread, game
   threads included: the arena's spin lock, one SVC and a log line. */
void o2n_gpu_arena_trim(void);
/* Spill blocks of the command recorder come from the arena (o2n/nvn_cmd.h,
   nvn_command_ask spill): sets the recorder's hooks. */
void o2n_gpu_arena_spill_hooks(void);
