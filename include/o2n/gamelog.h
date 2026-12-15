#pragma once

/*
 * The game's own debug print. Release builds keep their printf-style debug
 * function (format in x0, arguments as for printf) but empty, so the game's
 * own error messages go nowhere. A game profile can name that function:
 *
 *   game_log = <module>+0x<offset> 0x<first word> [note]
 *
 * and the runtime hooks it (o2n/hook.h) so that each message is written to
 * the log as "game: <message> (from <caller>)". The first word must match
 * after the rewrite, as for a patch line, so the hook never lands on other
 * code. The function must take the format first and printf's arguments after
 * it; floating-point conversions print as written (the runtime's formatter
 * has none, and their values travel in FP registers, so the integer and
 * pointer arguments after them still line up).
 *
 * stall_dump lines (o2n/peek.h) whose <module>+<offset> is the return
 * address of a game_log call are also evaluated there, from the game's
 * x19..x28 at that call, for the first O2N_GAME_LOG_PEEKED such messages:
 * up to 0x40 bytes as words, a larger size also as the SHA-256 of its bytes,
 * and the memory state and attributes of the address. For a dump larger
 * than 0x40 bytes, the first two such messages also list the RomFS reads
 * that wrote within 4 MiB of it, and the latest reads (o2n/romfs_io.h).
 *
 * Probes look at the game's state at any instruction:
 *
 *   probe = <module>+0x<offset> 0x<word there> [note]
 *   probe_if = <module>+0x<offset> <test>                     (optional)
 *
 * The instruction moves into a probe veneer (o2n/hook.h), which first calls
 * o2n_probe_entry with every register, then runs it and goes on after it, so
 * the game's state is unchanged. It must not use the pc (adr, literal loads,
 * branches) or be a svc or an exclusive load or store. When the probe_if
 * test (o2n/peek.h) at the same place holds (or there is none), the first
 * O2N_PROBE_SHOWN hits are logged: the hit count, x0..x30, sp and lr, then
 * the stall_dump lines at that place, from any register. The first shown
 * hit also lists the RomFS reads near a dump larger than 0x40 bytes.
 *
 *   probe_values = <module>+0x<offset> <register><steps>       (optional)
 *
 * makes the probe there log values instead of registers: each value of the
 * expression (o2n/peek.h, as a stall_dump without a size) the first time
 * it comes, as <module>+0x<offset> when it points into a module, with the
 * hit, the uptime and lr. Up to O2N_PROBE_VALUES values per probe; a
 * probe_if test still picks the hits. For a list of everything that passes
 * a place, such as the jobs a queue holds.
 */

#include <stddef.h>
#include <stdint.h>

#include "o2n/config.h"
#include "o2n/patch.h"
#include "o2n/peek.h"

/* Messages logged per boot; later ones are counted (o2n_game_log_count). */
#define O2N_GAME_LOG_LINES 2000u
/* Messages whose stall_dump lines are evaluated. */
#define O2N_GAME_LOG_PEEKED 6u

/* The hook target (hook_asm.s): saves x1..x7 and x19..x28 and calls
   o2n_game_log_frame. Runs on game threads (no libnx or newlib state). */
void o2n_game_log_entry(void);
void o2n_game_log_frame(const char *fmt, const uint64_t *gp, const uint64_t *cs, uint64_t lr,
                        uint64_t sp);

/* Boot: the profile's stall_dump lines (copied). */
void o2n_game_log_set_peeks(const O2nPeek *p, uint32_t n);

/* Probe hits logged, per probe. */
#define O2N_PROBE_SHOWN 4u
/* Distinct values a probe_values probe logs. */
#define O2N_PROBE_VALUES 64u

/* For the frame pacing report: each probe slot's hits so far, all of them,
   not only the logged ones (where its probe_if test held, if it has one).
   Copies up to max counts and returns how many slots there are. The slots of
   present_gate, scene_gpu_time and frame_steps count none. Any thread. */
uint32_t o2n_probe_hits(uint32_t *out, uint32_t max);
/* Probe slot i's note, or its place when it has none. */
void o2n_probe_name(uint32_t i, char *out, size_t size);

/* The probe veneers' target (hook_asm.s): saves x0..x30, sp and the flags,
   calls o2n_probe_frame(w17, regs) with regs[31] the game's sp, restores
   them. */
void o2n_probe_entry(void);
void o2n_probe_frame(uint32_t index, uint64_t *regs);
/* Boot: the probes (index = their veneer index) and the probe_if tests. */
void o2n_probe_set(const O2nPatch *p, uint32_t n, const O2nPeekCond *c, uint32_t nc);
/* Boot, after o2n_probe_set: the probe_values lines. */
void o2n_probe_set_values(const O2nPeek *v, uint32_t nv);
/* Boot: the veneer of game.ini's present_gate (O2N_PROBE_SLOTS: none) and the
   register its instruction stores. Its hits go to o2n_nvn_present_gate
   (o2n/gfx.h), which sets that register; they are not logged. */
void o2n_probe_set_gate(uint32_t slot, uint32_t reg);
/* Boot: the veneer of game.ini's scene_gpu_time (O2N_PROBE_SLOTS: none) and
   the register its instruction reads. Its hits go to o2n_nvn_scene_gpu_time
   (o2n/gfx.h), which may set that register; they are not logged. */
void o2n_probe_set_load(uint32_t slot, uint32_t reg);
/* Boot: the veneer of game.ini's frame_steps (O2N_PROBE_SLOTS: none) and the
   register its instruction's frame reads. Its hits go to
   o2n_nvn_frame_steps (o2n/gfx.h), which sets that register; they are not
   logged. */
void o2n_probe_set_steps(uint32_t slot, uint32_t reg);

/* Messages the game printed so far, logged or not. */
uint32_t o2n_game_log_count(void);
