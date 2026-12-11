#pragma once

/*
 * Memory reclaim: when the process runs short, all-zero pages of the game's
 * lazy heap are given back to the system (src/runtime/reclaim.c). A page the
 * game touches again is mapped afresh and reads zero, as before.
 *
 * A pass first finds runs of zero pages while the game runs, then pauses the
 * game's threads for a few milliseconds at a time and, for each run that no
 * SVC in flight names (o2n_gate_inflight) and that lies outside every NVN
 * memory pool, makes it read-only, checks it again and unmaps it
 * (o2n_commit_reclaim). Pages the kernel or a device holds (IPC, transfer
 * memory, device mappings) fail the kernel's checks and are kept.
 */

#include <stdbool.h>
#include <stdint.h>

#include "o2n/commit.h"

/* Allocates the pass's bookkeeping and turns partial-chunk reclaims on.
   Launcher thread, after the lazy heap is set up. Returns false (and logs)
   if it cannot; reclaims are then off. */
bool o2n_reclaim_init(void);

/* With lazy memory: passes also give back all-zero 64 KiB chunks of the
   memory the game maps itself (o2n_gb_reclaim), after a boot self-test; a
   game that maps nothing itself is not touched by it. Launcher thread,
   after o2n_reclaim_init and o2n_swap_start (the range it covers ends
   below the swap's). */
void o2n_reclaim_own(void);

/* Supervisor thread, every poll: a pass when the free memory is below the
   reclaim mark (and the last pass is not too recent). */
void o2n_reclaim_tick(void);

/* A pass now, for at least want bytes, from any runtime thread (the NVN
   service before it refuses GPU memory). failed: a map has failed or is
   refused without enough, so data finalized pools left that the game used
   again may go too (last). Returns
   the bytes given back. Rate limited; never on a game thread. */
uint64_t o2n_reclaim_now(uint64_t want, bool failed);

/* Times the game's threads were paused for a reclaim so far (any thread). */
uint64_t o2n_reclaim_pauses(void);
/* Nanoseconds the game's threads were held for reclaim batches so far. */
uint64_t o2n_reclaim_pause_ns(void);

/* The status line (supervisor). Also the least free memory seen at a tick
   since the last status line, when under the reclaim mark (always at the
   final one), and the least in the run. */
void o2n_reclaim_log_status(bool final);

/* Taken around anything that pauses the game's threads (the reclaim and
   the stall report), so one never resumes a thread the other paused. */
void o2n_pause_lock(void);
void o2n_pause_unlock(void);

/* The swap thread's (o2n/swap.h) pause: pauses the game's threads (under
   the pause lock) and runs fn(ctx), with, if skips, the chunks of NVN pools
   and of ranges SVCs in flight marked for o2n_reclaim_skipped first.
   Returns false (fn not run) if the game could not be paused or an SVC in
   flight could not be read. Never on a game thread; fn must not log (a
   paused thread may hold the log's lock) or touch unmapped game memory. */
bool o2n_reclaim_paused(bool skips, void (*fn)(void *ctx), void *ctx);
/* In fn, with skips: true if addr's lazy heap chunk is in an NVN pool or
   named by an SVC in flight. */
bool o2n_reclaim_skipped(uint64_t addr);

/* The reclaim's kernel calls (plain, protect, unmap), for the swap. */
const O2nReclaimOps *o2n_reclaim_ops(void);
