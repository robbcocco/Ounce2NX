#pragma once

/*
 * The present gate: the runtime decides which of a game's frames are shown.
 *
 * Some games advance their game time by one fixed step per frame and keep a
 * mode that shows only some of their frames (one title's half-rate mode
 * shows every second one and asks for a present interval of two refreshes).
 * A profile can hook the instruction that stores that decision
 * (`present_gate`, o2n/config.h); the runtime then sets it each frame. A
 * shown frame ends a group of k frames: k - 1 frames that are not shown,
 * then the shown one, which the runtime holds for k refreshes (or for the
 * game's present interval, when that is longer). The game runs k steps in k
 * refreshes, at full speed, as long as the console keeps up.
 *
 * k never drops below what fps_limit asks for (60 / fps_limit, rounded up)
 * and rises when the frames take longer than their k refreshes: the frame
 * rate falls, the game speed stays. It falls back when there is time to
 * spare, and never passes the most the game's mode takes (one title's
 * half-rate mode: 2). The frames that are not shown still run their copies
 * on the GPU, so a copy a game makes once in such a frame is not lost.
 *
 * With k above 1 a shown frame is one the game would show itself (the
 * hooked register's value): the frames shown keep the game's own cycle (one
 * title's half-rate mode: frames of one parity). A frame the game would not
 * show waits for the next, up to 2k - 1 frames in a group. Why: a game's
 * skip mode may leave work it needs to the frames it shows itself
 * (unverified for that title; the other frame set was dark there).
 *
 * Pure logic: the runtime feeds it each frame (game thread) and each shown
 * frame's timing (service thread). Host-tested.
 */

#include <stdbool.h>
#include <stdint.h>

#define O2N_PGATE_KMAX 4u        /* at most 15 shown frames a second */
#define O2N_PGATE_FRAME_US 16667u /* one refresh of a 60 Hz screen */
/* The lag: each group adds how much longer than its refreshes it took (or
   its work, when that was longer; less when it was early) and an eighth of
   the lag falls away. k rises when the lag passes two refreshes: a game
   late by a refresh every shown frame after three groups, one late every
   other shown frame after about five. */
#define O2N_PGATE_LAG_US (2u * O2N_PGATE_FRAME_US)
/* A group that took (or worked) more than three refreshes beyond its own is
   a hitch (a load, a first use of shaders), not the frame rate: it does not
   count. */
#define O2N_PGATE_HITCH_US (3u * O2N_PGATE_FRAME_US)
/* k falls when the work of a group of one frame fewer would fit in its
   k - 1 refreshes with 25% to spare and the lag is under half a refresh,
   this many groups in a row (about 2 s at 30 shown frames). The frames not
   shown run the game's step too, so a group's work is k steps and one draw;
   the runtime gives the work of k - 1 steps and the draw from the shown
   frame's own time (o2n_pgate_ctl_note_fewer). */
#define O2N_PGATE_SPARE_N 60u
/* The first this many groups at a new, lower k add no lag. In one
   run k fell twice and rose again on 3 groups of 33.3 ms with
   0.5 to 5 ms of work each. Likely cause (unverified: a lasting slowdown
   looks the same there): the frames presented at the old k leave the screen
   first; the swapchain holds up to its 3 images of them, each for the old
   k's refreshes, so the first groups at the new k wait for them. */
#define O2N_PGATE_SETTLE_N 3u
/* A fall k rises from within O2N_PGATE_SPARE_N groups did not hold: the
   next fall waits twice as many groups of spare time, up to this many
   (about a minute at 30 shown frames). A fall that holds resets it. */
#define O2N_PGATE_SPARE_MAX (32u * O2N_PGATE_SPARE_N)

/* The game thread's side: which frame is shown. */
typedef struct {
    uint32_t since;      /* frames since the last shown one */
    uint32_t last_group; /* frames the last shown frame ended (it included) */
    uint64_t frames, shown;
    uint64_t waited; /* frames not shown because the game would not show them */
    uint64_t forced; /* shown frames the game would not show (a group at 2k - 1) */
} O2nPgateFrames;

/* Shaders a profile names (present_gate_keep, o2n/config.h) that
   frames not shown run: with such lines, those frames run only the
   dispatches of these compute shaders, the draws with one of them as
   vertex or fragment shader, copies, synchronisation and state. */
#define O2N_PGATE_KEEP_MAX 32u

/* The service thread's side: k from the shown frames' timing. */
typedef struct {
    uint32_t k, k_min, k_max;
    uint32_t spare;
    uint32_t spare_need; /* groups of spare time a fall waits for */
    uint32_t settle;     /* groups at a new, lower k that add no lag yet */
    uint32_t since_down; /* groups since the last fall, while it may not hold (0: none) */
    int64_t lag_us;
    uint64_t ups, downs, groups, hitches;
} O2nPgateCtl;

/* The least k for fps_limit (0: no limit): 60 / fps_limit rounded up, 1 to
   k_max (the most the game's skip mode takes: 1 to O2N_PGATE_KMAX, 0 for
   O2N_PGATE_KMAX). */
uint32_t o2n_pgate_k_max(uint32_t k_max);
uint32_t o2n_pgate_k_min(uint32_t fps_limit, uint32_t k_max);

/* One frame begins: true when it is shown (it ends a group of k). own: the
   game's own choice for the frame (see above). */
bool o2n_pgate_frame(O2nPgateFrames *f, uint32_t k, bool own);
/* A frame was shown that the gate did not count (the one after a frame of
   several steps, see frame steps below): the next group starts with the
   frame after it. */
void o2n_pgate_restart(O2nPgateFrames *f);

void o2n_pgate_ctl_init(O2nPgateCtl *c, uint32_t fps_limit, uint32_t k_max);
/* One shown frame's timing: group = the frames it ended, took_us = the time
   since the previous shown frame, need_us = the work of the group: the
   longest of the GPU's, the presenting thread's and the replay's time (0:
   not known). Returns the new k. */
uint32_t o2n_pgate_ctl_note(O2nPgateCtl *c, uint32_t group, uint64_t took_us, uint64_t need_us);
/* The same with fewer_us: the work a group of one frame fewer would take
   (the busiest of the GPU, the replay and the presenting thread; 0: not
   known), which decides whether k falls. o2n_pgate_ctl_note takes need_us
   for it: a group's whole work in k - 1 refreshes, which never lets a
   game's own steps in the frames not shown count as spare time. */
uint32_t o2n_pgate_ctl_note_fewer(O2nPgateCtl *c, uint32_t group, uint64_t took_us,
                                  uint64_t need_us, uint64_t fewer_us);

/*
 * Frame steps: the other way to keep a game with a fixed step per frame at
 * full speed with fewer frames a second. Every frame is shown and the game
 * runs its step k times in it: the profile's own code does that, and
 * `frame_steps` (o2n/config.h) hooks an instruction that runs once at the
 * start of each such frame; the runtime writes k into its register. No
 * frame is made that is not shown.
 *
 * k is the frame's length in refreshes: the time since the frame before
 * began, rounded to whole refreshes, the rest carried on to the next frame.
 * It is at least what fps_limit asks for (60 / fps_limit, rounded up: the
 * runtime holds the present of each such frame for that many refreshes)
 * and at most the line's max. So the game's speed stays when the frame rate
 * falls: a frame that took three refreshes is followed by one of three
 * steps. A frame that began more than O2N_STEPS_GAP_US after the one before
 * (a load, a pause, other screens in between) starts again at the least.
 *
 * A game may use both: the present gate where its code cannot take several
 * steps (its menus), frame steps where it can. Frames of several steps are
 * all shown: the gate shows the frame that begins after one, whatever k,
 * and its count of frames starts again (o2n_pgate_restart). The other way
 * round, the hook gives 0 for a frame the gate began as not shown, and the
 * profile's code leaves that frame to the gate (one step).
 *
 * The profile's code can ask two more things at the same instruction, with
 * bits 32 and up of the register set before it runs (they are clear at a
 * plain hook on a game's own 32-bit value):
 *  - O2N_STEPS_ASK_NOW: the steps of the frame in progress, 0 when it is not
 *    a frame of several steps. From any thread. The cave has no memory of
 *    its own, so code elsewhere in the frame asks here;
 *  - O2N_STEPS_ASK_ONE: a frame of one step begins (a menu's, in a game
 *    that takes several steps only in play). The answer is 0, the frame in
 *    progress has no steps, and the next frame of several steps starts
 *    again at the least.
 *
 * Pure logic, on the hook's thread. Host-tested.
 */
#define O2N_STEPS_GAP_US (8u * O2N_PGATE_FRAME_US)
#define O2N_STEPS_ASK_NOW 1u /* the register >> 32 */
#define O2N_STEPS_ASK_ONE 2u
typedef struct {
    uint32_t k_min, k_max;
    int32_t carry_us; /* time not yet in steps (below 0: steps ahead of the time) */
    uint64_t frames, steps, gaps;
    uint64_t by_k[O2N_PGATE_KMAX + 1];
} O2nSteps;
void o2n_steps_init(O2nSteps *s, uint32_t fps_limit, uint32_t k_max);
/* A frame begins, took_us after the one before (0: the first, or the first
   after frames that were not of this kind). Returns its steps. */
uint32_t o2n_steps_next(O2nSteps *s, uint64_t took_us);

/* The scene GPU time's hold (game.ini scene_gpu_time, o2n/gfx.h): the game's
   resolution controller as the line describes it. A figure over over counts
   one down (from 0 at most), under under one up, else the count is 0; at
   -over_n or +under_n the controller acts and its count starts again.
   Returns 0 when it acts on frames over the budget, 1 under it (only once it
   has acted on frames over: until then it has nothing to grow back to), -1
   else. Game thread (the one that runs the controller). */
typedef struct {
    int32_t count;
    bool shrunk;
} O2nSgtCount;
int o2n_sgt_step(O2nSgtCount *c, uint64_t ns, uint64_t over, uint64_t under, uint32_t over_n,
                 uint32_t under_n);

/* What a frame the present gate does not show may leave out: the work every
   one of the last shown frames did too, which the next shown frame does
   again. Work the shown frames do not repeat (a cache filled once, such as
   a glyph made the first time a frame needs it, or work a game does every
   second frame) runs. Keys are the runtime's (a pass: its render targets and
   viewport origin; a compute shader and its grid); gen counts shown frames
   from 1. Service thread. */
#define O2N_REPEAT_SLOTS 1024u
#define O2N_REPEAT_PROBE 8u
typedef struct {
    uint64_t key; /* 0: free */
    uint32_t last; /* the last shown frame that did it */
    uint32_t streak; /* shown frames in a row up to last that did it */
} O2nRepeatEntry;
typedef struct {
    O2nRepeatEntry e[O2N_REPEAT_SLOTS];
} O2nRepeat;
/* A key from bytes (FNV-1a, never 0). */
uint64_t o2n_repeat_hash(const void *p, uint32_t n, uint64_t seed);
/* Shown frame gen does key. A full neighbourhood drops its oldest key;
   true when that key was done by gen or the frame before (a key that then
   cannot build its streak). */
bool o2n_repeat_seen(O2nRepeat *r, uint64_t key, uint32_t gen);
/* The shown frames in a row up to and with gen that did key (0: gen did
   not). */
uint32_t o2n_repeat_streak(const O2nRepeat *r, uint64_t key, uint32_t gen);
/* How long ago key was last done, seen from gen: gen minus that gen (0: gen
   did it); UINT32_MAX when it was never done, was dropped from the table or
   was done after gen. */
uint32_t o2n_repeat_age(const O2nRepeat *r, uint64_t key, uint32_t gen);
