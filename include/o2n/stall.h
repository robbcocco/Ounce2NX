#pragma once

/*
 * Stall report (stall.c, supervisor thread). When the game has presented
 * frames and then presents none for 15 s, the log gets what the game was
 * doing: the SVCs of the last status interval, the NVN service calls and
 * GPU progress, and every game thread's registers and frame chain. Again
 * one minute later if it still presents nothing. While it does present,
 * with the diagnostics setting, the same report as a sample 60 s and 150 s
 * (game.ini stall_samples) after its first frame, for a game that keeps
 * showing one screen. At most four reports per boot.
 */

#include <stdint.h>

#include "o2n/peek.h"

/* Boot: the profile's stall_dump expressions (copied). */
void o2n_stall_set_dumps(const O2nPeek *p, uint32_t n);
/* Boot: the sample times in seconds after the first frame (0 0: 60 150). */
void o2n_stall_set_samples(uint32_t s1, uint32_t s2);
/* At game entry, after the boot tests: frames from here on count. */
void o2n_stall_arm(void);
/* At every status tick. */
void o2n_stall_tick(void);
/* The game main thread's ID, for the freeze samples. */
void o2n_stall_set_main(uint64_t tid);
/* Supervisor loop (every 100 ms): when the game has presented nothing for
   300 ms, 1 s and 3 s, logs what the graphics service thread, the game's
   busy threads, its main thread and the presenting thread are doing (a
   freeze sample), up to 6 in each 600 frames and 60 per boot. The starvation
   relief has a thread of its own (o2n_stall_relief_start). */
void o2n_stall_gap_tick(void);
/* Boot, with diagnostics: checks on this console that the starvation relief
   (stall.c: while no frame comes, game threads that keep their cores are
   paused for 2 ms after every 20, longer while it lasts) lets a thread below
   a spinning one run. */
void o2n_stall_relief_self_test(void);
/* Supervisor start: the starvation relief's thread at `prio` (above the
   supervisor), so its looks every 20 ms do not wait for the supervisor's
   rounds. */
void o2n_stall_relief_start(int prio);
/* Pauses starvation relief made so far (a log figure; any thread). */
uint64_t o2n_stall_relief_pauses(void);
/* How long the supervisor loop may wait before its next tick: 5 ms while a
   freeze profile samples (from 100 ms into a frame the game's busy threads
   are sampled every 5 ms; long frames in a row share one profile, and once
   3 frames pass without another, the log gets their most sampled code
   blocks and, by depth, return addresses), else 100 ms. */
uint64_t o2n_stall_wait_ns(void);
/* At the stop: logs a freeze profile that is still open (fewer than
   PROF_JOIN_FRAMES frames after its last long frame). */
void o2n_stall_final(void);
