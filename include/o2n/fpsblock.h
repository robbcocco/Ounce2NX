#pragma once

/*
 * The frame rate for overlays that read SaltyNX's NX-FPS block (such as
 * Status Monitor). SaltyNX loads its core into each game at process start,
 * maps a shared memory page there and puts an NX-FPS block in it, marked by
 * O2N_FPS_MAGIC. Its own frame hook never fires in an Ounce2NX title: at
 * process start only the runtime is mapped, not the game's modules, so the
 * core finds no graphics functions to hook. The runtime finds the block
 * instead (saltynx.c) and updates it at every present, as NX-FPS does.
 *
 * The block is packed and little endian. Only the fields NX-FPS's frame code
 * writes are written here; SaltyNX and the overlays own the rest.
 *
 * Resolutions, as NX-FPS reports them: an overlay asks by writing 0xFFFF
 * to the calls of the first depth entry. From the next present on, each
 * present publishes two tables of 8 entries (width, height, calls), counted
 * since the previous present: the depth target of every render target bind
 * that also has a colour target, and every viewport or scissor at 0,0 (a
 * scissor not the size of the last viewport). Sizes count only with a
 * height of 161 to 1440 and a width 0.6 to 1.8 times the height; a size
 * that finds all 8 entries taken by others is dropped. A game's dynamic
 * resolution shows in the viewport table: it draws a smaller viewport into
 * targets of the full size.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define O2N_FPS_MAGIC 0x465053u /* "SPF\0" */
#define O2N_FPS_BLOCK_SIZE 174u
#define O2N_FPS_TICKS 10u

/* Byte offsets in the block. */
#define O2N_FPS_OFF_MAGIC 0u   /* u32 */
#define O2N_FPS_OFF_FPS 4u     /* u8: presents in the last whole second */
#define O2N_FPS_OFF_AVG 5u     /* f32: presents per second, moving average */
#define O2N_FPS_OFF_ACTIVE 9u  /* u8: set at every present; overlays clear it to probe */
#define O2N_FPS_OFF_API 14u    /* u8: 1 = NVN */
#define O2N_FPS_OFF_TICKS 15u  /* u32[10]: ticks between presents, a ring */
#define O2N_FPS_OFF_DEPTHS 60u /* u16[8][3]: depth target sizes (width, height, calls) */
#define O2N_FPS_OFF_VIEWS 108u /* u16[8][3]: viewport and scissor sizes */
#define O2N_FPS_OFF_FRAME 165u /* u64: presents so far */

#define O2N_FPS_RES_SLOTS 8u
#define O2N_FPS_RES_ASK 0xFFFFu /* an overlay's request, in the first depth calls */

#define O2N_FPS_API_NVN 1u

typedef struct {
    uint16_t w, h, calls; /* calls 0: a free entry */
} O2nFpsRes;

typedef struct {
    uint64_t last;   /* tick of the previous present (0: none yet) */
    uint64_t window; /* start of the current one-second window */
    double avg;      /* moving average of the ticks between presents */
    uint64_t frame;
    uint32_t count;  /* presents in the current window */
    uint32_t slot;   /* next O2N_FPS_OFF_TICKS entry */
    /* Resolutions: on once an overlay asked; the tables of this frame. */
    int res_on;
    uint32_t last_vp_w, last_vp_h; /* the last viewport counted this frame */
    O2nFpsRes depths[O2N_FPS_RES_SLOTS], views[O2N_FPS_RES_SLOTS];
} O2nFpsState;

/* The offset of the first NX-FPS block in `len` bytes of shared memory (at a
   multiple of 4, as overlays search), or -1. */
long o2n_fps_find(const uint8_t *mem, size_t len);

/* One present at `tick`, a counter running at `hz` ticks a second. Also
   answers an overlay's request for resolutions and publishes the frame's
   tables. */
void o2n_fps_frame(uint8_t *block, O2nFpsState *st, uint64_t tick, uint64_t hz);

/* What the frame draws with, in command order; nothing until an overlay
   asks. A render target bind: whether it has a colour target, and the depth
   target's size (0 x 0: none). A viewport or scissor: its rectangle. */
void o2n_fps_bind(O2nFpsState *st, int has_color, uint32_t depth_w, uint32_t depth_h);
void o2n_fps_viewport(O2nFpsState *st, float x, float y, float w, float h);
void o2n_fps_scissor(O2nFpsState *st, int32_t x, int32_t y, int32_t w, int32_t h);

/* The fps_limit setting: presents at most `fps` a second. The schedule is
   fixed (present k is due at start + k / fps), so a late wake-up does not
   shift later presents; a present more than one interval late restarts it. */
typedef struct {
    uint64_t next;     /* tick the next present is due (0: not started) */
    uint64_t interval; /* ticks between presents; 0: no limit */
} O2nFpsLimit;

/* The ticks to wait before the present at `now` (0: present now). Inline:
   it runs on the game thread that presents (nvn.c), integers only. */
static inline uint64_t o2n_fps_limit_wait(O2nFpsLimit *l, uint64_t now)
{
    if (!l->interval) {
        return 0;
    }
    if (!l->next || now >= l->next + l->interval) {
        l->next = now + l->interval;
        return 0;
    }
    uint64_t wait = now < l->next ? l->next - now : 0;
    l->next += l->interval;
    return wait;
}

/* The present_pacing setting (nvn.c present_pace): the sleep after each
   present. The service thread's wait for a swapchain image says how long a
   frame was done before the display took it; the waits of one frame and
   the next differ by the game's own ups and downs, so the sleep keeps a
   margin under the shortest of them instead of following each one:
    - every O2N_PACE_WINDOW waits it grows by half of what the shortest wait
      of them had over O2N_PACE_AIM_US, O2N_PACE_STEP_US at most;
    - a wait under O2N_PACE_LOW_US, or a present late for its refresh,
      halves it (once in O2N_PACE_COOL presents: what the waits say is up to
      two presents old) and keeps it from growing for O2N_PACE_HOLD
      presents;
    - it stays at three quarters of the frame at most. */
#define O2N_PACE_WINDOW 30u
#define O2N_PACE_AIM_US 3000u
#define O2N_PACE_LOW_US 1500u
#define O2N_PACE_STEP_US 2000u
#define O2N_PACE_HOLD 90u
#define O2N_PACE_COOL 3u
typedef struct {
    uint32_t d_us;     /* the sleep now */
    uint32_t min_us;   /* the shortest wait in the window so far */
    uint32_t n;        /* waits in the window so far */
    uint32_t hold;     /* presents before the sleep may grow again */
    uint32_t cool;     /* presents before the sleep may halve again */
    uint32_t backoffs; /* halvings so far */
} O2nPace;

/* The window starts again (a present long after the last: a freeze, a
   load). The sleep stays. */
static inline void o2n_pace_restart(O2nPace *p)
{
    p->n = 0;
}

/* One present: has_wait with wait_us, a wait the sleep has not seen yet;
   late, the present came after its refresh; period_us, the frame. Returns
   the sleep. */
static inline uint32_t o2n_pace_step(O2nPace *p, bool has_wait, uint64_t wait_us, bool late,
                                     uint32_t period_us)
{
    if (p->hold) {
        p->hold--;
    }
    if (p->cool) {
        p->cool--;
    }
    if (late || (has_wait && wait_us < O2N_PACE_LOW_US)) {
        if (!p->cool && p->d_us) {
            p->d_us /= 2u;
            p->backoffs++;
            p->cool = O2N_PACE_COOL;
        }
        p->hold = O2N_PACE_HOLD;
        p->n = 0;
    } else if (has_wait) {
        uint32_t w = wait_us > 0xffffffffu ? 0xffffffffu : (uint32_t)wait_us;
        if (!p->n || w < p->min_us) {
            p->min_us = w;
        }
        if (++p->n >= O2N_PACE_WINDOW) {
            if (!p->hold && p->min_us > O2N_PACE_AIM_US) {
                uint32_t g = (p->min_us - O2N_PACE_AIM_US) / 2u;
                p->d_us += g > O2N_PACE_STEP_US ? O2N_PACE_STEP_US : g;
            }
            p->n = 0;
        }
    }
    uint32_t cap = period_us / 4u * 3u;
    if (p->d_us > cap) {
        p->d_us = cap;
    }
    return p->d_us;
}

/* Runtime (src/runtime/saltynx.c). At boot, before game entry: logs whether
   SaltyNX's core is in this process and finds its NX-FPS block. */
void o2n_saltynx_find(void);
/* At every present, on the NVN service thread. */
void o2n_saltynx_present(void);
/* The o2n_fps_bind/viewport/scissor of the block's state, on the NVN
   service thread as it sends the game's commands. Nothing without a block. */
void o2n_saltynx_bind(int has_color, uint32_t depth_w, uint32_t depth_h);
void o2n_saltynx_viewport(float x, float y, float w, float h);
void o2n_saltynx_scissor(int32_t x, int32_t y, int32_t w, int32_t h);
