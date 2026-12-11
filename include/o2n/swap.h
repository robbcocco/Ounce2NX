#pragma once

/*
 * Swap: when the process runs short of memory, chunks of the game's lazy
 * heap (o2n/commit.h) that it has not read back lately go to a file on the
 * SD card (src/runtime/swap.c), and come back when the game touches them.
 * For a game that keeps more data than a Switch 1 has memory (Mewgenics
 * holds about 3.8 GiB of graphics at once).
 *
 * The swap thread does all of it:
 *
 *  - out: below SWAP_LOW free (or while game threads wait for memory) it
 *    takes chunks in address order, passing over those read back lately,
 *    those in NVN pools, those an SVC in flight names, chunks with holes and
 *    what is not plain memory. With the game paused (o2n_reclaim_paused) it
 *    makes each read-only, copies it, marks it swapped and unmapped and
 *    unmaps it; then it writes the copies to the file. A chunk whose unmap
 *    the kernel refuses (locked for IPC, mapped for a device) stays.
 *  - in: a fault on a swapped chunk (commit_asm.s) or o2n_commit_range on
 *    one (an SVC's buffer, an NVN pool) asks for it; the thread reads it
 *    from the file, then, with the game paused, maps it, copies it in and
 *    marks it mapped, so no thread sees it half filled.
 *
 * A zero fill over a swapped chunk, or a chunk the NVN code drops, leaves it
 * no longer swapped (its content is not wanted); its place in the file is
 * used again.
 */

#include <stdbool.h>
#include <stdint.h>

/* The swap file in the game's folder (game.ini swap_mib). */
#define O2N_SWAP_NAME "swap.bin"
/* FAT32 holds files of less than 4 GiB. */
#define O2N_SWAP_MIB_MAX 4032u

/* Launcher thread, after lazy memory and the reclaim are set up (before the
   game runs): opens the swap file at path (sdmc:/...), making it mib MiB
   first if it has another size, and starts the swap thread. Returns false
   (and logs) if it cannot; there is then no swap. */
bool o2n_swap_start(const char *path, uint32_t mib);

/* The status line (supervisor). */
void o2n_swap_log_status(bool final);
