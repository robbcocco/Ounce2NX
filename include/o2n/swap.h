#pragma once

/*
 * Swap: when the process runs short of memory, chunks of the game's lazy
 * heap (o2n/commit.h) that it has not read back lately are compressed into
 * memory the swap keeps for them, and the ones that have sat there longest
 * go on to a file on the SD card when that memory is full (src/runtime/swap.c).
 * They come back when the game touches them. For a game that keeps more
 * data than a Switch 1 has memory (Mewgenics holds about 3.8 GiB of graphics
 * at once).
 *
 * Three runtime threads do it:
 *
 *  - out (the swap thread): below SWAP_LOW free (or while game threads wait
 *    for memory) it takes the chunks it first saw mapped longest ago (one
 *    read back counts as new), passing over those in NVN pools, those an
 *    SVC in flight names, chunks with holes and what is not plain memory
 *    (these count as new too). With the game paused (o2n_reclaim_paused) it
 *    makes each read-only, copies it, marks it swapped and unmapped and
 *    unmaps it. A chunk whose unmap the kernel refuses (locked for IPC,
 *    mapped for a device) stays. With the game running again it compresses
 *    the copies (LZ4), half of them on the compressing helper meanwhile,
 *    into the compressed range below the runtime's side range ([lazy_zpool,
 *    lazy_side), o2n/gate.h), mapping only the 4 KiB pages each needs. A
 *    chunk that does not get smaller goes to the file as it is. A clean
 *    chunk (below) goes out as it is: its copy still serves.
 *  - on (the file thread): past swap_ram_mib of compressed chunks it gives
 *    back the copies in memory of clean chunks, those that came back first,
 *    then writes those that went out first to the file, still compressed,
 *    and unmaps them, while the swap thread goes on with the game's faults.
 *    It writes in small pieces and lets the swap thread's reads of the file
 *    go first.
 *  - in (the swap thread): a fault on a swapped chunk (commit_asm.s) or
 *    o2n_commit_range on one (an SVC's buffer, an NVN pool) asks for it;
 *    the thread decompresses it (reading it from the file first if it is
 *    there) with the swapped chunks after it (the game reads on where it
 *    read) that are in memory or follow it in the file, unless memory is
 *    short, then, with the game paused, maps them, copies them in, makes
 *    them read-only and clean (o2n/commit.h: their copies stay until a
 *    write) and marks them mapped, so no thread sees one half filled. A
 *    chunk wanted again soon after it went out counts as younger for a
 *    while.
 *
 * A zero fill over a swapped chunk, or a chunk the NVN code drops, leaves it
 * no longer swapped (its content is not wanted); its memory and its place in
 * the file are used again.
 */

#include <stdbool.h>
#include <stdint.h>

/* The swap file in the game's folder (game.ini swap_mib). */
#define O2N_SWAP_NAME "swap.bin"
/* FAT32 holds files of less than 4 GiB. */
#define O2N_SWAP_MIB_MAX 4032u
/* The address range kept for compressed chunks. It is twice the memory
   they may take at most, or more: chunks read back leave holes in it, and
   a batch wants a run of 2 MiB. */
#define O2N_SWAP_ZPOOL_SIZE (4096ull << 20)
/* The memory compressed chunks may take before they go on to the file
   (game.ini swap_ram_mib): each MiB holds about 3 MiB of the game's
   memory, at the cost of that MiB to the game. */
#define O2N_SWAP_RAM_MIB_DEFAULT 1024u
#define O2N_SWAP_RAM_MIB_MIN 128u
#define O2N_SWAP_RAM_MIB_MAX 2048u

/* Launcher thread, after lazy memory and the reclaim are set up (before the
   game runs and before o2n_reclaim_own): keeps the compressed range, opens
   the swap file at path (sdmc:/...), making it mib MiB first if it has
   another size, and starts the swap thread, with ram_mib MiB for
   compressed chunks (out of range: O2N_SWAP_RAM_MIB_DEFAULT). Returns false
   (and logs) if it cannot; there is then no swap. */
bool o2n_swap_start(const char *path, uint32_t mib, uint32_t ram_mib);

/* A thread that needs bytes free (the NVN service before it maps GPU
   memory): has the swap thread take chunks out until that much is free,
   waiting up to timeout_ms (0: asks and returns at once). True once it is
   free; false at once without a swap. Any thread but the swap thread. */
bool o2n_swap_room(uint64_t bytes, uint32_t timeout_ms);

/* Whether the swap runs: game threads then wait for it when their memory
   runs out, rather than fail. */
bool o2n_swap_active(void);

/* The status line (supervisor). */
void o2n_swap_log_status(bool final);
