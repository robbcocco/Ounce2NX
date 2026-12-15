#pragma once

/* Lazy memory on the launcher thread (src/runtime/commit_boot.c). See
   o2n/commit.h. */

#include <stdbool.h>
#include <stdint.h>

/* Places a heap_size heap's memory at the top of the alias region and, with
   aliased, the game's heap in the code region as code-memory aliases of it
   (o2n/heapalias.h); runs the self-tests (map, a resumed fault with every
   register checked, the cost of a fault, mapping ahead of an SVC), reserves
   the ranges from libnx and switches the gate to it. If the aliases cannot
   be set up or fail the self-test, the heap is the alias region range
   itself, as without aliased. chunk_shift: log2 of the chunk size. Returns
   false, with the reason logged, if lazy memory cannot be used; the game
   then gets the real heap. */
bool o2n_commit_start(uint64_t heap_size, uint32_t chunk_shift, bool aliased);

/* One status line (and, if final, the faulting pcs). Nothing if lazy memory
   is off. */
void o2n_commit_log_status(bool final);

/* True once the self-test saw o2n_safe_all_zero fail softly on an unmapped
   page: diagnostics may then read game memory with it. */
bool o2n_commit_safe_reads(void);

/* The size of the side range below the lazy heap (o2n/gate.h lazy_side). */
#define O2N_SIDE_SIZE (256ULL << 20)

/* svcMapPhysicalMemory / svcUnmapPhysicalMemory (commit_asm.s). */
uint32_t o2n_commit_svc_map(uint64_t addr, uint64_t size);
uint32_t o2n_commit_svc_unmap(uint64_t addr, uint64_t size);
