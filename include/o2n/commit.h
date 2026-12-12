#pragma once

/*
 * Lazy memory: the game's heap is a range of the alias region with no memory
 * behind it, and memory is mapped (svcMapPhysicalMemory) one chunk at a time
 * when it is first needed:
 *
 *  - a thread touches an unmapped chunk: the data abort reaches the runtime's
 *    exception entry (src/runtime/commit_asm.s), which maps the chunk and
 *    resumes the faulting instruction;
 *  - an SVC is about to hand a heap range to the kernel (IPC buffers,
 *    MapMemory sources, ...): the kernel answers unmapped memory with an
 *    error instead of a fault, so the gate maps the range first
 *    (o2n_commit_range).
 *
 * Mapped chunks stay mapped while the game runs, except all-zero memory a
 * reclaim gives back when the process runs short (o2n/reclaim.h): a whole
 * chunk, or pages of one (the chunk is then marked as having holes, which
 * the exception entry and o2n_commit_range map again), and, with a swap file
 * (o2n/swap.h), chunks whose content the swap keeps compressed or on the SD
 * card: those are marked swapped, and the exception entry and
 * o2n_commit_range have them read back
 * instead of mapping fresh ones. The state is one global
 * (g_o2n_commit) because the exception entry reads it by symbol; its layout
 * is shared with commit_asm.s. This file is portable and runs
 * on game threads (no libc).
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define O2N_COMMIT_TOP_PCS 64
#define O2N_COMMIT_MIN_SHIFT 12 /* 4 KiB */
#define O2N_COMMIT_MAX_SHIFT 21 /* 2 MiB: heap sizes are 2 MiB multiples */
#define O2N_COMMIT_REPEAT_MAX 8
/* Waits for memory after a failed map: 400 x 5 ms = 2 s (commit_asm.s
   has the same values). */
#define O2N_COMMIT_OOM_WAIT_NS 5000000ull
#define O2N_COMMIT_OOM_TRIES 400u
/* Bit 63 of O2nCommit::swap_fault: set by commit_asm.s when ESR.WnR is 1. */
#define O2N_COMMIT_SWAP_WRITE (1ull << 63)

/* A faulting pc and the lr at the fault: a fault in a shared routine (a
   memcpy) says little by its pc alone. The exception entry counts each pair;
   seen is the count at the last o2n_commit_window_pcs (C only). */
typedef struct {
    uint64_t pc;
    uint64_t count;
    uint64_t lr;
    uint64_t seen;
} O2nCommitPc;

typedef uint32_t (*O2nCommitMapFn)(uint64_t addr, uint64_t size);

typedef struct {
    /* Read and written by commit_asm.s: offsets are checked below. */
    uint64_t base;      /* 0x00 start of the range, chunk aligned */
    uint64_t limit;     /* 0x08 bytes from base the game may use (its heap size) */
    uint64_t *bitmap;   /* 0x10 one bit per chunk: mapped */
    uint32_t shift;     /* 0x18 log2 of the chunk size */
    uint32_t enabled;   /* 0x1c */
    uint64_t chunks;    /* 0x20 chunks mapped, all paths */
    uint64_t faults;    /* 0x28 chunks mapped by the exception entry */
    uint64_t repeats;   /* 0x30 faults on a chunk already mapped (a race) */
    uint32_t fail_rc;   /* 0x38 result of the first failed map */
    uint32_t fail_count;/* 0x3c failed maps */
    uint64_t fail_addr; /* 0x40 chunk of the first failed map */
    uint64_t pc_other;  /* 0x48 faults whose pc did not fit the table */
    /* A fault on a chunk already marked mapped is resumed (another thread
       mapped it meanwhile), but only O2N_COMMIT_REPEAT_MAX times in a row
       for one address: then the entry gives up and the crash path reports
       it, instead of the thread faulting forever. */
    uint64_t repeat_far; /* 0x50 */
    uint32_t repeat_run; /* 0x58 */
    uint32_t gave_up;    /* 0x5c faults handed to the crash path after repeats */
    O2nCommitPc pcs[O2N_COMMIT_TOP_PCS]; /* 0x60 faulting pcs (approximate counts) */
    /* A map that fails for want of memory (o2n_commit_rc_waits) is tried again every
       O2N_COMMIT_OOM_WAIT_NS, up to O2N_COMMIT_OOM_TRIES times, by the
       exception entry and by o2n_commit_range's callers on game threads.
       Each wait sets oom_want, which the supervisor answers with a reclaim
       pass at once (o2n_reclaim_tick), and counts in oom_waits. */
    uint32_t oom_want;  /* 0x860 */
    uint32_t oom_pad;   /* 0x864 */
    uint64_t oom_waits; /* 0x868 */
    /* Swap (o2n/swap.h): one bit per chunk, set while the swap keeps its
       content and it is unmapped (NULL: no swap). The exception entry puts
       the index + 1 of a swapped chunk it faults on in swap_fault (with bit 63
       set when ESR.WnR indicates a write fault), adds 1 to swap_bell and
       signals it (svcSignalToAddress), and waits until the chunk is mapped or
       no longer swapped. */
    uint64_t *swapped;   /* 0x870 */
    uint64_t swap_fault; /* 0x878 */
    uint32_t swap_bell;  /* 0x880 */
    uint32_t swap_done;  /* 0x884 incremented and signaled after each swap-in */
    /* One bit per chunk, set while a chunk read back is mapped read-only and
       the swap still keeps its copy (NULL: no swap): if it goes out again
       unchanged, the copy serves. A write to it faults; the exception entry
       clears the bit first, then makes the chunk writable and resumes.
       o2n_commit_try_range does the same for SVC arguments and
       o2n_commit_writable for GPU memory, which the kernel and the GPU
       write without a fault. */
    uint64_t *clean;     /* 0x888 */
    /* C only. */
    /* Makes a clean chunk writable (svcSetMemoryPermission). */
    O2nCommitMapFn writable;
    /* Reads a swapped chunk back (o2n_commit_try_range): 0 once it is
       mapped or no longer swapped, else the result that stopped it. */
    uint32_t (*swap_in)(uint64_t idx);
    /* How many times o2n_commit_range's callers on game threads wait for
       memory: O2N_COMMIT_OOM_TRIES, more with a swap, which always makes
       room in the end. The exception entry keeps O2N_COMMIT_OOM_TRIES. */
    uint32_t oom_tries;
    /* Pairs taken out of pcs by o2n_commit_window_pcs (no fault in a window),
       so that later ones find room; o2n_commit_top_pcs counts them too. */
    O2nCommitPc retired[O2N_COMMIT_TOP_PCS];
    uint64_t retired_other; /* faults of retired pairs that did not fit */
    uint64_t other_seen;    /* pc_other at the last window */
    uint64_t cap;       /* size of the reserved range */
    uint64_t pre;       /* chunks mapped by o2n_commit_range */
    uint64_t dropped;   /* chunks given back by o2n_commit_drop */
    O2nCommitMapFn map; /* svcMapPhysicalMemory, or a fake in tests */
    /* One bit per chunk: marked mapped, but o2n_commit_reclaim unmapped some
       of its pages (NULL: only whole chunks are reclaimed). */
    uint64_t *holes;
    uint64_t reclaimed; /* pages given back by o2n_commit_reclaim */
    /* Reclaim ticks that answered oom_want and found nothing to give back
       (no pass possible, or a pass that gave back nothing); the game's own
       failed maps stop waiting after two (gate.c phys_call). */
    uint32_t oom_empty;
} O2nCommit;

_Static_assert(offsetof(O2nCommit, base) == 0x00, "commit_asm.s");
_Static_assert(offsetof(O2nCommit, limit) == 0x08, "commit_asm.s");
_Static_assert(offsetof(O2nCommit, bitmap) == 0x10, "commit_asm.s");
_Static_assert(offsetof(O2nCommit, shift) == 0x18, "commit_asm.s");
_Static_assert(offsetof(O2nCommit, enabled) == 0x1c, "commit_asm.s");
_Static_assert(offsetof(O2nCommit, chunks) == 0x20, "commit_asm.s");
_Static_assert(offsetof(O2nCommit, faults) == 0x28, "commit_asm.s");
_Static_assert(offsetof(O2nCommit, repeats) == 0x30, "commit_asm.s");
_Static_assert(offsetof(O2nCommit, fail_rc) == 0x38, "commit_asm.s");
_Static_assert(offsetof(O2nCommit, fail_count) == 0x3c, "commit_asm.s");
_Static_assert(offsetof(O2nCommit, fail_addr) == 0x40, "commit_asm.s");
_Static_assert(offsetof(O2nCommit, pc_other) == 0x48, "commit_asm.s");
_Static_assert(offsetof(O2nCommit, repeat_far) == 0x50, "commit_asm.s");
_Static_assert(offsetof(O2nCommit, repeat_run) == 0x58, "commit_asm.s");
_Static_assert(offsetof(O2nCommit, gave_up) == 0x5c, "commit_asm.s");
_Static_assert(offsetof(O2nCommit, pcs) == 0x60, "commit_asm.s");
_Static_assert(sizeof(O2nCommitPc) == 32, "commit_asm.s");
_Static_assert(offsetof(O2nCommit, oom_want) == 0x860, "commit_asm.s");
_Static_assert(offsetof(O2nCommit, oom_waits) == 0x868, "commit_asm.s");
_Static_assert(offsetof(O2nCommit, swapped) == 0x870, "commit_asm.s");
_Static_assert(offsetof(O2nCommit, swap_fault) == 0x878, "commit_asm.s");
_Static_assert(offsetof(O2nCommit, swap_bell) == 0x880, "commit_asm.s");
_Static_assert(offsetof(O2nCommit, swap_done) == 0x884, "commit_asm.s");
_Static_assert(offsetof(O2nCommit, clean) == 0x888, "commit_asm.s");

extern O2nCommit g_o2n_commit;

/* Words of bitmap needed for cap bytes at 1 << shift per chunk. */
size_t o2n_commit_bitmap_words(uint64_t cap, uint32_t shift);

/* Sets up c (not enabled, limit 0). base and cap must be chunk aligned and
   shift in [O2N_COMMIT_MIN_SHIFT, O2N_COMMIT_MAX_SHIFT]; bitmap must hold
   o2n_commit_bitmap_words(cap, shift) zeroed words. Returns false if not. */
bool o2n_commit_init(O2nCommit *c, uint64_t base, uint64_t cap, uint32_t shift,
                     uint64_t *bitmap, O2nCommitMapFn map);

/* True if addr lies in [base, base + limit). */
bool o2n_commit_inside(const O2nCommit *c, uint64_t addr);
/* True if addr lies in the range and its chunk is mapped. */
bool o2n_commit_mapped(const O2nCommit *c, uint64_t addr);

/* Maps every unmapped chunk that [addr, addr + size) shares with
   [base, base + limit), and maps again the chunks marked as having holes.
   Parts outside are left alone (the kernel judges them as usual). Returns
   0, or the first failed map's result (also recorded in fail_*). Safe on
   any thread, concurrently with faults. */
uint32_t o2n_commit_range(O2nCommit *c, uint64_t addr, uint64_t size);
/* o2n_commit_range without the record: a failure puts the failed chunk in
   *failed and is recorded with o2n_commit_note_fail only if the caller
   gives up (after waiting for memory). */
uint32_t o2n_commit_try_range(O2nCommit *c, uint64_t addr, uint64_t size, uint64_t *failed);
void o2n_commit_note_fail(O2nCommit *c, uint64_t chunk, uint32_t rc);

/* The kernel's results for a map that ran out of memory: LimitReached (the
   process's physical memory limit; every out-of-memory stop in hardware
   runs so far) and OutOfMemory (the memory manager). Only these are worth
   waiting for a reclaim pass; any other result (a bad range, the system
   resource) is not cured by one. */
#define O2N_COMMIT_RC_LIMIT 0x10801u
#define O2N_COMMIT_RC_NOMEM 0xd001u
static inline bool o2n_commit_rc_waits(uint32_t rc)
{
    return rc == O2N_COMMIT_RC_LIMIT || rc == O2N_COMMIT_RC_NOMEM;
}

/* Bytes o2n_commit_range(c, addr, size) would have to map now: the unmapped
   chunks the range shares with [base, base + limit), and those with holes
   (whole; at most that much). */
uint64_t o2n_commit_unmapped(const O2nCommit *c, uint64_t addr, uint64_t size);

/* Bytes of the mapped chunks that [addr, addr + size) shares with
   [base, base + limit) (diagnostics). */
uint64_t o2n_commit_mapped_bytes(const O2nCommit *c, uint64_t addr, uint64_t size);

/* Reads n bytes at p: 1 if all zero, 0 if not, -1 if they could not be read. */
typedef int (*O2nAllZeroFn)(const void *p, size_t n);
/* The runtime's reader (commit_asm.s): a fault in it returns -1 instead of
   reaching the crash path. Only where the lazy memory entry is linked in. */
int o2n_safe_all_zero(const void *p, size_t n);

/* All-zero pages (of page bytes, a power of two dividing the chunk) in the
   chunk at addr, read through all_zero; -1 if that chunk is not mapped (it
   is then not read) or a page could not be read. Diagnostics. */
int32_t o2n_commit_zero_pages(const O2nCommit *c, uint64_t addr, uint32_t page,
                              O2nAllZeroFn all_zero);

/* A zero fill of [addr, addr + size) that leaves never-mapped chunks alone
   (freshly mapped memory reads zero; o2n/zerofill.h): calls fill(ctx, a, n)
   for the parts that must be written, which are the partial chunks at either
   end, the runs of mapped chunks, or the whole range when it is not inside
   [base, base + limit) or covers no whole chunk. Returns the chunks left
   alone; a swapped one among them is no longer swapped (its content is zero
   now). Game-thread safe. */
typedef void (*O2nCommitFillFn)(void *ctx, uint64_t addr, uint64_t size);
uint64_t o2n_commit_zero_fill(const O2nCommit *c, uint64_t addr, uint64_t size,
                              O2nCommitFillFn fill, void *ctx);

/* Gives back the mapped chunk at addr (any address in it) whose content is
   no longer needed: marks it unmapped, then unmaps it; a later touch maps a
   fresh, zero chunk. Returns 0 (also when it was not mapped; a swapped one
   is then no longer swapped), or the unmap's
   result (it then stays marked mapped). If another thread marked it again
   meanwhile, it is mapped again (with c->map). The caller makes sure nothing
   uses the chunk: a write between the steps is lost. */
uint32_t o2n_commit_drop(O2nCommit *c, uint64_t addr, O2nCommitMapFn unmap);

/* Clears chunk idx's swapped bit; true if this call cleared it (its content
   in the swap file is then not wanted any more). */
bool o2n_commit_take_swapped(const O2nCommit *c, uint64_t idx);

/* Clears chunk idx's clean bit; true if this call cleared it. */
bool o2n_commit_take_clean(const O2nCommit *c, uint64_t idx);

/* Makes every clean chunk [addr, addr + size) shares with the heap writable
   (the bit first, then c->writable): memory a device or the kernel is about
   to write without a fault. Safe on any thread. */
void o2n_commit_writable(O2nCommit *c, uint64_t addr, uint64_t size);

/* The kernel maps and unmaps memory in pages of this size. */
#define O2N_COMMIT_PAGE 0x1000u

/* Lets o2n_commit_reclaim give back parts of chunks: holes must hold
   o2n_commit_bitmap_words(cap, shift) zeroed words. */
void o2n_commit_set_holes(O2nCommit *c, uint64_t *holes);

/* True if the chunk at addr is marked as having pages a reclaim unmapped. */
bool o2n_commit_has_holes(const O2nCommit *c, uint64_t addr);

/* Runs of at least min_pages all-zero pages in the mapped chunk at addr (any
   address in it), in order: cb(ctx, run address, run bytes). A page that
   cannot be read (a hole) ends a run. Returns the all-zero pages, or -1 if
   the chunk is not marked mapped. */
typedef void (*O2nCommitRunFn)(void *ctx, uint64_t addr, uint64_t size);
int32_t o2n_commit_zero_runs(const O2nCommit *c, uint64_t addr, uint32_t min_pages,
                             O2nAllZeroFn all_zero, O2nCommitRunFn cb, void *ctx);

/* Visits the mapped chunks of [base, base + limit), each at most once, from
   chunk index *cursor on (wrapping at the end), while fn returns true:
   fn(ctx, chunk address). *cursor becomes the index after the last chunk
   visited, so the next scan goes on from there. Returns the chunks visited. */
typedef bool (*O2nCommitChunkFn)(void *ctx, uint64_t addr);
uint64_t o2n_commit_scan(const O2nCommit *c, uint64_t *cursor, O2nCommitChunkFn fn, void *ctx);

/* The kernel calls of a reclaim. */
typedef struct {
    /* True if [addr, addr + size) lies in one block of plain heap memory:
       mapped, readable and writable, no attribute (not locked for IPC, not
       shared with a device). */
    bool (*plain)(uint64_t addr, uint64_t size);
    /* SetMemoryPermission: read-write if writable, else read-only. */
    uint32_t (*protect)(uint64_t addr, uint64_t size, bool writable);
    O2nCommitMapFn unmap;
    O2nAllZeroFn all_zero;
} O2nReclaimOps;

typedef enum {
    O2N_RECLAIM_DONE,     /* given back */
    O2N_RECLAIM_BUSY,     /* not plain memory, or it could not be made read-only */
    O2N_RECLAIM_NOT_ZERO, /* not all zero (writable again) */
    O2N_RECLAIM_FAILED,   /* the unmap failed (writable again) */
} O2nReclaimResult;

/* Gives back [addr, addr + size), page aligned and inside one marked chunk,
   if it reads all zero: makes it read-only, reads it, and unmaps it. A whole
   chunk is marked unmapped (a later touch maps a fresh, zero one); part of a
   chunk marks it as having holes, which o2n_commit_range and the exception
   entry map again before use (MapPhysicalMemory maps only the unmapped
   pages of a range). A write while the range is read-only takes a
   permission fault, which the exception entry retries until the range is
   writable or unmapped. The caller keeps every other user of the range away:
   the game's threads paused and the memory their SVCs hold left out
   (src/runtime/reclaim.c). */
O2nReclaimResult o2n_commit_reclaim(O2nCommit *c, uint64_t addr, uint64_t size,
                                    const O2nReclaimOps *ops);

/* Marks chunk idx mapped. Returns true if this call set it. */
bool o2n_commit_mark(O2nCommit *c, uint64_t idx);

/* Bytes mapped. */
uint64_t o2n_commit_bytes(const O2nCommit *c);

/* Unmaps every mapped chunk with unmap (the self-test's cleanup), clears the
   bitmap and the counters. Returns 0 or the first failed unmap's result. */
uint32_t o2n_commit_release(O2nCommit *c, O2nCommitMapFn unmap);

/* The n most frequent faulting pc and lr pairs of the run (the table and the
   retired pairs), most frequent first, into out. Returns how many were
   written. *other (if not NULL) gets the faults no pair holds. Not thread
   safe with respect to new faults: counts may move while it runs
   (diagnostics only). */
uint32_t o2n_commit_top_pcs(const O2nCommit *c, O2nCommitPc *out, uint32_t n, uint64_t *other);

/* The window since the last call: the n pairs with the most faults in it
   (count = faults in the window), most first, into out; *other gets the
   window's faults that no pair holds. Then starts a new window: pairs with
   no fault in this one move to the retired list, so the table has room for
   new ones. The exception entry may write the table meanwhile; a count can
   be lost or land on a cleared pair (diagnostics only). Supervisor only. */
uint32_t o2n_commit_window_pcs(O2nCommit *c, O2nCommitPc *out, uint32_t n, uint64_t *other);
