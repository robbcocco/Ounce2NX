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
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint64_t body;    /* 0x00 Free's second instruction (0: no hook) */
    uint32_t on;      /* 0x08 set once lazy memory is up */
    uint32_t pad;
    uint64_t size_of; /* GetSizeOf(const StandardAllocator*, const void*) */
    uint64_t frees;   /* blocks that gave back chunks */
    uint64_t chunks;  /* chunks given back (mapped ones unmapped, swapped ones let go) */
} O2nFreeDrop;

_Static_assert(offsetof(O2nFreeDrop, body) == 0x00, "hook_asm.s");
_Static_assert(offsetof(O2nFreeDrop, on) == 0x08, "hook_asm.s");

extern O2nFreeDrop g_o2n_free_drop;

/* True for the instruction the hook replaces: pacibsp, or a plain nop. */
static inline bool o2n_free_drop_entry_ok(uint32_t insn)
{
    return insn == 0xD503237Fu || insn == 0xD503201Fu;
}

void o2n_free_entry(void);
/* From o2n_free_entry, before the original Free(allocator, p). */
void o2n_free_drop(const void *allocator, void *p);
