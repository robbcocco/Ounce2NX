/* GPU time by render-target set, for the frame pacing report (nvn_dk.c).
 *
 * On the queue that presents, the service thread asks the GPU for a
 * timestamp when a submit starts, at every render-target bind and when the
 * submit ends. deko3d's DkCounter_Timestamp is written by the crop unit
 * (the end of the 3D pipeline), so each timestamp says when the work
 * recorded before it was done; the time between two of them is charged to
 * the targets that were bound in between. The targets are told apart by
 * their shape (size, formats, number of colour targets) and by the order
 * of the binds of that shape in the frame, so the same pass gets the same
 * entry every frame. A compute shader dispatched between binds gets an
 * entry of its own (timestamps before and after its dispatches).
 *
 * Portable: it builds on the PC as is. Runs on the NVN service thread only.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define O2N_PT_SHAPES 250u /* below the runtime's "no entry" mark 0xFF */
#define O2N_PT_NONE 0u  /* work before the first render-target bind (of a frame) */
#define O2N_PT_OTHER 1u /* targets that found no free entry */
/* Work after the frame ran out of timestamps: the binds after that get none,
   so it cannot be told apart by targets. Charged to the set bound last, it
   would make that pass look far more costly than it is. */
#define O2N_PT_LATE 2u
#define O2N_PT_FIRST 3u /* the first entry o2n_pt_find hands out */
#define O2N_PT_PS 8u    /* pixel and vertex shaders tracked per entry */
#define O2N_PT_VP_BUCKETS 11u /* viewport width shares: 0-9%, ..., 90-99%, 100% or more */

/* GPU counters read with each timestamp (deko3d's pipeline statistics). */
enum {
    O2N_PT_CTR_VS,       /* vertex shader invocations */
    O2N_PT_CTR_FS,       /* pixel shader invocations */
    O2N_PT_CTR_VERTS,    /* vertices fed in (indices, for an indexed draw) */
    O2N_PT_CTR_PRIMS,    /* primitives assembled from them */
    O2N_PT_CTR_CLIP_IN,  /* primitives that reached the clipper */
    O2N_PT_CTR_CLIP_OUT, /* primitives that left it */
    O2N_PT_CTRS
};

/* A timestamp's kind. */
enum { O2N_PT_SUBMIT_START = 0, O2N_PT_BIND = 1, O2N_PT_SUBMIT_END = 2 };

typedef struct {
    uint32_t w, h;    /* colour target 0's size, else the depth target's */
    uint32_t cfmt;    /* colour target 0's NVN format, 0 none */
    uint32_t dfmt;    /* the depth target's NVN format, 0 none */
    uint32_t ncolor;
    uint32_t nth; /* earlier binds of this shape in the frame (capped by the caller) */
    uint64_t cs;  /* a compute entry: the compute shader's key (the rest 0); else 0 */
} O2nPassShape;

typedef struct {
    O2nPassShape shape;
    bool used;
    uint64_t last; /* the frame it was last bound in */
    /* Since the last report: GPU ticks, binds, draws, compute dispatches,
       barriers, clears, copies, and the pixel shaders drawn with most
       (Misra-Gries: each count is at most the true count, and a shader drawn
       with in more than 1/(O2N_PT_PS + 1) of the draws is always listed). */
    uint64_t ticks, binds, draws, dispatches, barriers, clears, copies;
    uint64_t ps_key[O2N_PT_PS], ps_n[O2N_PT_PS];
    uint64_t vs_key[O2N_PT_PS], vs_n[O2N_PT_PS]; /* the same for vertex shaders */
    /* The pixel and vertex shader counters the last draw counted with:
       tried first (most draws repeat the draw before's shaders). */
    uint8_t ps_hint, vs_hint;
    uint64_t groups; /* compute: workgroups dispatched */
    /* The growth of each GPU counter (O2N_PT_CTR_*), when given. */
    uint64_t ctr[O2N_PT_CTRS];
    /* The smallest and largest viewport 0 its draws used (o2n_pt_draw_vp;
       0 none): the game may scale its scene from frame to frame. */
    uint32_t vp_min_w, vp_min_h, vp_max_w, vp_max_h;
    /* Its draws by viewport 0's width as a share of the target's width, in
       tenths (O2N_PT_VP_BUCKETS): whether a scaled scene stays at one size
       or moves between sizes. */
    uint32_t vp_hist[O2N_PT_VP_BUCKETS];
    /* The smallest and largest target size it was bound at (0 none): a pass
       whose targets the game makes anew at each step of its resolution
       controller keeps its entry (o2n_pt_find). */
    uint32_t sz_min_w, sz_min_h, sz_max_w, sz_max_h;
} O2nPassEnt;

typedef struct {
    O2nPassEnt e[O2N_PT_SHAPES];
    /* Each used entry's shape hash (0 none): o2n_pt_find looks here first. */
    uint64_t key[O2N_PT_SHAPES];
} O2nPassTable;

void o2n_pt_init(O2nPassTable *t);

/* The entry for shape s, bound in frame `frame`. A shape with no entry
   takes over the entry of the same pass at another size, if there is one:
   the same formats, number of colour targets and order in the frame, a
   size within 2% of the same aspect and at most 1.5 times as wide or
   narrow, not bound in this frame (the closest in width; its size
   becomes s's).
   Else it takes a free entry, else the entry bound longest ago if that
   was before `keep_after` (its counts so far move to the entry of its pass
   at another size bound last, else to O2N_PT_OTHER), else the entry of the
   same pass at another size bound in this frame (the closest in width),
   else O2N_PT_OTHER. */
uint32_t o2n_pt_find(O2nPassTable *t, const O2nPassShape *s, uint64_t frame,
                     uint64_t keep_after);

/* Each entry last bound before `keep_after` whose pass has an entry at
   another size bound later goes into that entry (the one bound last): its
   counts, sizes, viewports and shaders; its own entry becomes free. Before
   a summary: a pass the game drew at several sizes in the window (a
   resolution step in the middle of a frame leaves the old size's entry
   behind) is one line. Returns how many entries went. */
uint32_t o2n_pt_merge_sizes(O2nPassTable *t, uint64_t keep_after);

/* A draw with pixel shader `key` (0: none) in entry i. */
void o2n_pt_draw(O2nPassTable *t, uint32_t i, uint64_t key);

/* That draw's vertex shader `key` (0: none); call after o2n_pt_draw. */
void o2n_pt_draw_vs(O2nPassTable *t, uint32_t i, uint64_t key);

/* A compute dispatch of `groups` workgroups in entry i. */
void o2n_pt_dispatch(O2nPassTable *t, uint32_t i, uint64_t groups);

/* That draw's viewport 0, w x h (by area for the range; by width against
   the target's width for vp_hist). */
void o2n_pt_draw_vp(O2nPassTable *t, uint32_t i, uint32_t w, uint32_t h);

/* Charges one frame's timestamps: ts[k] of kind kind[k], where shape[k]
   is the entry of the work that ended at timestamp k (unused for a submit
   start); a zero timestamp was not written. False when the last one is
   missing (the GPU is not past the frame; nothing charged). Else each
   submit with all of its timestamps, in order, adds its pieces' ticks to
   their entries; *busy is the sum of those submits' spans, *end the last
   one's end and *timed their number. A submit without its end is left out.
   ctr (may be NULL) holds O2N_PT_CTRS arrays (each may be NULL): the GPU
   counters read with each timestamp. A piece adds their growth to its
   entry (none where a counter went back, as after a reset). */
bool o2n_pt_charge(O2nPassTable *t, const uint64_t *ts, const uint8_t *kind,
                   const uint8_t *shape, uint32_t n, const uint64_t *const *ctr,
                   uint64_t *busy, uint64_t *end, uint32_t *timed);

/* Where a submit start came from, kept beside its kind for o2n_pt_gaps
   (o2n_pt_charge does not read it): a game submit, an early list of the
   same submit (its replay goes on), or a list after work on another queue;
   with O2N_PT_FROM_UNSHOWN set for a submit of a frame the present gate
   does not show. */
enum { O2N_PT_FROM_SUBMIT = 0, O2N_PT_FROM_SPLIT = 1, O2N_PT_FROM_RESUME = 2 };
#define O2N_PT_FROM_UNSHOWN 0x80u

/* The ticks between a submit end and the next submit start in one frame's
   timestamps (ts, kind, n as for o2n_pt_charge; from[k] an O2N_PT_FROM_*
   for each start): gaps before an early list's start add to *split (and
   to *split_unshown too in a frame not shown), gaps before a game submit's
   start to *submit; a gap before a resumed list adds to neither. A gap
   counts only between two written timestamps in order. *first is the
   frame's first written submit start (0: none). The gaps also hold what
   the GPU ran outside these timed submits. */
void o2n_pt_gaps(const uint64_t *ts, const uint8_t *kind, const uint8_t *from, uint32_t n,
                 uint64_t *split, uint64_t *split_unshown, uint64_t *submit, uint64_t *first);

/* Entries with ticks since the last report, most ticks first: up to max of
   them in order[]; returns how many. */
uint32_t o2n_pt_order(const O2nPassTable *t, uint8_t *order, uint32_t max);

/* Clears the counts since the last report (the shapes stay). */
void o2n_pt_reset(O2nPassTable *t);

/*
 * GPU time by draw (the draw_timing setting): in a sampled frame the service
 * thread asks for a timestamp and two counters before every draw on the
 * queue that presents, and at the other marks (submit start and end, binds,
 * dispatches, clears and copies). The time and counter growth from a draw's
 * mark to the next one are charged to that draw's entry: its pass (a pass
 * table entry) and its vertex and pixel shaders; a dispatch is charged the
 * same way to its compute shader's pass entry (no vertex shader, the compute
 * shader as ps). Marks between other work start no entry (O2N_DT_NONE), so
 * only draws and dispatches are charged.
 */
#define O2N_DT_ENTRIES 512u
#define O2N_DT_NONE 0xFFFFu

enum {
    O2N_DT_CTR_VS, /* vertex shader invocations */
    O2N_DT_CTR_FS, /* pixel shader invocations */
    O2N_DT_CTRS
};

typedef struct {
    bool used;
    uint8_t pass;    /* the pass table entry of the draws */
    uint64_t vs, ps; /* their shaders' keys, 0 none */
    uint64_t last;   /* the frame it was last given to a draw in */
    /* Since the last report: GPU ticks, draws, counter growth. */
    uint64_t ticks, draws, ctr[O2N_DT_CTRS];
} O2nDrawEnt;

typedef struct {
    O2nDrawEnt e[O2N_DT_ENTRIES];
    uint64_t frames, busy; /* sampled frames charged since the last report, their GPU busy ticks */
    uint64_t lost;         /* draws in sampled frames that got no entry or no mark */
} O2nDrawTable;

void o2n_dt_init(O2nDrawTable *t);

/* The entry of draws in pass `pass` with these shaders, marked as used in
   `frame`; O2N_DT_NONE when every entry is taken. */
uint16_t o2n_dt_find(O2nDrawTable *t, uint8_t pass, uint64_t vs, uint64_t ps, uint64_t frame);

/* Charges one sampled frame of n marks: ts[k] its timestamp (0: not
   written), ent[k] the entry whose work starts at it, ctr[c][k] its
   counters (ctr may be NULL). A piece is charged only inside one submit
   (start[k]: mark k starts a submit, whose previous mark ended the one
   before) with both timestamps written and in order. False when the last
   timestamp is missing (the GPU is not past the frame; nothing charged).
   *busy: the sum of the submits' spans. */
bool o2n_dt_charge(O2nDrawTable *t, const uint64_t *ts, const uint16_t *ent, const bool *start,
                   uint32_t n, const uint64_t *const *ctr, uint64_t *busy);

/* Entries with ticks since the last report, most first: up to max of them
   in order[]; returns how many. */
uint32_t o2n_dt_order(const O2nDrawTable *t, uint16_t *order, uint32_t max);

/* Clears the counts since the last report and frees the entries no draw
   used since frame keep_after (marks of frames not yet read may still name
   the others). */
void o2n_dt_reset(O2nDrawTable *t, uint64_t keep_after);

/* The entries since the last report summed by pass: what each pass's draws
   took, whatever their shaders. */
typedef struct {
    uint8_t pass;
    uint32_t entries; /* shader pairs in it */
    uint64_t ticks, draws, ctr[O2N_DT_CTRS];
} O2nDrawPassSum;

/* Fills out[] (room for 256, one per pass entry) with the passes whose
   draws have ticks, most first; returns how many. *all: the ticks of every
   entry, so the busy time past it is work outside draws and dispatches
   (clears, copies). */
uint32_t o2n_dt_by_pass(const O2nDrawTable *t, O2nDrawPassSum out[256], uint64_t *all);

/* A Switch 1 GPU timestamp in nanoseconds. Its counter reports count 614.4
   ticks a microsecond (ns x 384 / 625), while NVN 2 titles take report
   timestamps for nanoseconds (gpu_timestamps, o2n/config.h). Exact for
   every count whose result fits in 64 bits. */
static inline uint64_t o2n_gpu_ticks_to_ns(uint64_t t)
{
    return t / 384u * 625u + t % 384u * 625u / 384u;
}
