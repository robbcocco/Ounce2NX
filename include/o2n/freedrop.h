#pragma once

/*
 * Frees of lazy memory (o2n/commit.h; game.ini free_drop = on). A block the
 * game frees holds nothing it needs: the chunks wholly inside it are given
 * back (o2n_commit_drop), so a game that frees and allocates large buffers
 * again and again keeps no more memory than it uses, and a later zero fill
 * of the reused block skips what is not mapped (o2n/zerofill.h).
 *
 * nn::mem::StandardAllocator::Free, the SDK's allocator behind the game's
 * malloc, is hooked (o2n/hook.h) when its first instruction is pacibsp (a
 * no-op on the Switch 1, whose CPU has no pointer authentication).
 * o2n_free_entry (hook_asm.s) calls o2n_free_drop with the allocator and
 * the block while the drop is on, then runs the original from its second
 * instruction. Only page-aligned blocks are looked at (large allocations
 * are; small ones seldom), and the allocator's GetSizeOf gives their size.
 * The chunks holding the block's first and last bytes stay: the allocator
 * may keep its own words at a block's ends. Runs on game threads.
 *
 * Parked blocks. A game that makes a memory pool over a block it allocates,
 * then finalizes the pool and frees the block, again and again (Mewgenics'
 * SDL does for each transfer buffer, several a frame), cost a deko3d memory
 * block made and destroyed each time, and the block's chunks given back and
 * mapped again. StandardAllocator::Allocate(size, alignment) is hooked too
 * (o2n_alloc_entry): it notes the page-aligned blocks of O2N_PARK_MIN or
 * more it hands out, with their call site (three return addresses). The
 * NVN service keeps the GPU blocks of a pool that goes over a noted block
 * (nvn_dk.c); the free of such a block parks it, not freed, and the next
 * Allocate from the same call site with the same size and alignment gets it
 * back, with its GPU blocks still made. A block mapped for the GPU thus
 * stays the game's: the allocator never hands it to anyone else (the
 * kernel refuses a thread stack or an IPC buffer over device memory). Kept
 * GPU blocks not taken back for a while are destroyed by the service
 * thread; the parked block is then freed by the next hooked Allocate or Free.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint64_t body;       /* 0x00 Free's second instruction (0: no hook) */
    uint32_t on;         /* 0x08 set once lazy memory is up */
    uint32_t pad;
    uint64_t size_of;    /* GetSizeOf(const StandardAllocator*, const void*) */
    uint64_t frees;      /* blocks that gave back chunks */
    uint64_t chunks;     /* chunks given back (mapped ones unmapped, swapped ones let go) */
    uint64_t alloc_body; /* 0x28 Allocate(size, alignment)'s second instruction (0: no hook) */
} O2nFreeDrop;

_Static_assert(offsetof(O2nFreeDrop, body) == 0x00, "hook_asm.s");
_Static_assert(offsetof(O2nFreeDrop, on) == 0x08, "hook_asm.s");
_Static_assert(offsetof(O2nFreeDrop, alloc_body) == 0x28, "hook_asm.s");

extern O2nFreeDrop g_o2n_free_drop;

/* True for the instruction the hook replaces: pacibsp, or a plain nop. */
static inline bool o2n_free_drop_entry_ok(uint32_t insn)
{
    return insn == 0xD503237Fu || insn == 0xD503201Fu;
}

void o2n_free_entry(void);
void o2n_alloc_entry(void);
/* From o2n_free_entry, before the original Free(allocator, p): true when
   the block is parked (the original is not run then). */
bool o2n_free_drop(const void *allocator, void *p);
/* From o2n_alloc_entry, for O2N_PARK_MIN bytes or more, or page-aligned
   allocations of at least one page (hook_asm.s has the values too): a parked
   block for this call site, size and alignment, or NULL. lr and fp are the
   caller's return address and frame record. */
void *o2n_park_take(const void *allocator, uint64_t size, uint64_t align, uint64_t lr,
                    uint64_t fp);
/* From o2n_alloc_entry, after the original Allocate returned block. */
void o2n_park_note(const void *allocator, uint64_t size, uint64_t align, uint64_t lr,
                   uint64_t fp, void *block);

#define O2N_PARK_MIN (1ull << 20)
#define O2N_PARK_ALIGN_MIN (1ull << 12)
#define O2N_PARK_N 128u
/* Return addresses recorded for each noted allocation: deep enough to tell
   apart sibling pool helpers (e.g. SDL's 0x12 vs 0x22 transfer pools). */
#define O2N_PARK_SITE_N 6u

/* A noted block's state word: the state (bits 0-3), the GPU blocks the
   service keeps over it (bits 4-11) and a generation (bits 12-31, one more
   each time the entry notes a block), all changed by one compare-and-swap.
   LIVE: the game's. PARKED: freed by the game, kept by the hook. RELEASE: no
   GPU block is kept over it any more; the next hook frees it. WRITING:
   being noted. A block's memory goes back to the allocator only with no GPU
   block kept over it: the service lowers the count once a block is
   destroyed. */
enum { O2N_PARK_EMPTY, O2N_PARK_WRITING, O2N_PARK_LIVE, O2N_PARK_PARKED, O2N_PARK_RELEASE };
#define O2N_PARK_STATE 0xfu
#define O2N_PARK_KEPT_ONE 0x10u
#define O2N_PARK_KEPT 0xff0u
#define O2N_PARK_GEN_ONE 0x1000u

typedef struct {
    uint64_t addr, size, align;
    uint64_t site[O2N_PARK_SITE_N];
    uint64_t seq; /* monotonic order in which the block was parked (FIFO reuse) */
    const void *allocator;
    uint32_t word;
} O2nPark;

typedef struct {
    O2nPark e[O2N_PARK_N];
    uint32_t cursor;
    uint32_t release;                 /* entries in RELEASE */
    uint64_t park_seq;                /* stamped into e->seq on park */
    uint64_t parked, taken, released; /* frees parked, blocks handed back, parked blocks freed */
    uint64_t noted, evicted, unnoted; /* allocations noted, of them over another's live
                                         note, and with no entry free */
} O2nParkSet;

extern O2nParkSet g_o2n_park;
