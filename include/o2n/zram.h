#pragma once

/*
 * RAM compression (ram_compression = on): when the process runs short and
 * the zero-page reclaim finds too little (o2n/reclaim.h), chunks of the lazy
 * heap outside the NVN pools are compressed (LZ4, o2n/codec.h) into a store
 * of 4 KiB pages and their memory is given back (src/runtime/zram.c):
 *
 *  - the supervisor compresses a few chunks while the game runs (the store
 *    copy is made first); then, with the game's threads paused and no SVC in
 *    flight naming the chunk, it makes the chunk read-only, checks that the
 *    copy decodes to the chunk exactly, and unmaps the chunk. The chunk stays
 *    marked mapped, with its store page in g_o2n_commit.zrec;
 *  - a thread that touches the chunk faults; the exception entry
 *    (commit_asm.s) calls o2n_zram_fault on the runtime's own stack with every
 *    register saved. With the heap as code-memory aliases (o2n/heapalias.h,
 *    the default) it maps the memory behind the chunk, decodes the copy
 *    straight into it and only then shows the chunk, whole. Without them it
 *    decodes the copy, then maps the chunk a page at a time and fills each
 *    page at once. Another thread that touches the chunk (or a page not
 *    mapped yet) faults too and waits until this one has left the entry.
 *    Before an SVC hands the chunk to the kernel the gate touches it the same
 *    way (o2n_commit_range, zin);
 *  - a chunk brought back is not compressed again until every candidate has
 *    had its turn (it is in use); neither is one that does not compress below
 *    three quarters, or one written while it was checked.
 *
 * Without the aliases a thread that touches a page in the moment between its
 * map and its fill reads zeros, and a write it makes then is lost. Pausing
 * the other threads instead is not done:
 * the entry would wait for a thread the kernel pins in a critical section of
 * the SDK (it pauses only once the thread calls SynchronizePreemptionState),
 * which may itself be waiting for the entry.
 */

#include <stdbool.h>
#include <stdint.h>

#include "o2n/commit.h"

/* VA reserved for the store, below the side range. */
#define O2N_ZRAM_STORE_SIZE (1024ULL << 20)

/* Launcher thread, after lazy memory and the reclaim are up: allocates the
   bookkeeping, reserves the store and turns compression on. Returns false
   (logged) if it cannot. */
bool o2n_zram_start(void);
bool o2n_zram_on(void);
/* zram_hot_backoff (o2n/config.h, o2n/zheat.h): before o2n_zram_start. */
void o2n_zram_set_hot_backoff(bool on);
/* Whether the backoff is on (its bookkeeping allocated). */
bool o2n_zram_hot_backoff(void);
/* Chunks brought back so far and the ns that took (log figures; any thread). */
void o2n_zram_back_totals(uint64_t *n, uint64_t *ns);
/* Diagnostics: one chunk compressed, brought back, checked; logged. */
void o2n_zram_self_test(void);

/* Exception entry, with the chunk's word not 0: 0 when the chunk is back
   (or changed meanwhile: the access is retried at once), 1 to retry after a
   wait (busy: being given back), else the map's result (the crash path). */
uint32_t o2n_zram_fault(uint64_t idx);

/* Supervisor. Whether chunk idx (marked mapped, outside the pools) may be
   compressed now; then its copy in the store (its word, 0 if it does not
   compress enough or the store is full). The game runs meanwhile. */
bool o2n_zram_candidate(uint64_t idx);
uint32_t o2n_zram_prepare(uint64_t addr);
/* With the game paused and the chunk checked outside every pool and SVC:
   gives it back if it still decodes from rec exactly (bytes saved, 0 if
   not; rec is freed then). */
uint64_t o2n_zram_commit(uint64_t addr, uint32_t rec, const O2nReclaimOps *ops);
/* The same without a pause, for the heap as code-memory aliases
   (o2n/heapalias.h): the chunk is marked busy, checked against the SVCs in
   flight, taken back from the game whole (a thread that touches it then
   waits in the exception entry), compared with its copy and unmapped; if
   anything is in the way it is shown again as it was. */
uint64_t o2n_zram_commit_live(uint64_t addr, uint32_t rec);
/* For a thread waiting for memory: one chunk on probation (or, with fresh,
   one still shown) taken, compressed and given back before its copy's store
   pages are mapped, so it works with no memory left. The memory saved, or
   0. Supervisor only. */
uint64_t o2n_zram_squeeze(uint64_t addr, bool fresh);
/* Whether [addr, addr + size) overlaps the store (its reserve is mapped
   from the start and must never be given back as the game's memory). */
bool o2n_zram_in_store(uint64_t addr, uint64_t size);
/* Moves copies out of the reserve into store pages while memory allows, so
   that the reserve is free for the next squeeze. Supervisor only. */
void o2n_zram_reserve_tidy(void);
/* Probation (the heap as aliases; supervisor only): the game is shown out
   of the chunk at addr and its memory kept; a touch shows it again (warm,
   about as costly as a fresh chunk). false: refused (busy, an SVC in
   flight names it, a module's source or an attribute, or the list full). */
bool o2n_zram_probe(uint64_t addr);
/* Up to max chunks on probation for min_age_ns or more and still untouched,
   oldest first, taken off the list. */
uint32_t o2n_zram_cold(uint64_t *addrs, uint32_t max, uint64_t min_age_ns);
/* Its memory read into the supervisor's buffer while it is busy (about
   10 us at the supervisor's own priority; false: no longer on probation),
   then compressed into the store (0: none) while the game runs; low
   priority is fine there, nothing waits for it. */
bool o2n_zram_copy_cold(uint64_t addr);
uint32_t o2n_zram_pack_copied(uint64_t addr);
/* Gives its memory back if it is still on probation (bytes saved); else, or
   without a copy, it is shown again. rec is used or freed. */
uint64_t o2n_zram_evict(uint64_t addr, uint32_t rec);
uint32_t o2n_zram_probing(void);
/* Whether compression may give chunks back now: not while it holds after
   more than ZRAM_RATE_MAX restores in one second, unless urgent (a game
   thread waits for memory). */
bool o2n_zram_may_give(bool urgent);
/* Frees a copy o2n_zram_commit was not given. */
void o2n_zram_forget(uint32_t rec);
/* Every candidate had its turn: chunks brought back may go again. waiting:
   a game thread waits for memory (zram_hot_backoff then keeps no chunk out
   more than ZRAM_HOT_LAPS laps from this one). */
void o2n_zram_lap(bool waiting);

/* Status line (supervisor). */
void o2n_zram_log_status(bool final);
/* Crash report (the exception entry), now the tick the crash was taken at:
   the last chunks brought back, by which thread and how long before. A crash
   on zeros read from one of them points at the moment between a page's map
   and its fill. */
void o2n_zram_log_recent(uint64_t now);
