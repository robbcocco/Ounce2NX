#pragma once

/*
 * The lazy heap as code-memory aliases (src/runtime/heapalias.c).
 *
 * The game's heap range G lies in the code region; behind it, B = G + delta
 * in the alias region holds the memory. A chunk is mapped by mapping B
 * (svcMapPhysicalMemory), then showing it at G: svcMapProcessCodeMemory(G
 * <- B) gives G no access and hides B, and svcSetProcessMemoryPermission
 * makes G read-write (state AliasCodeData, whose kernel flags hold every one
 * of Normal's). A chunk filled through B before it is shown appears whole:
 * no thread can read it half filled (RAM compression, o2n/zram.h). IPC
 * buffers, thread stacks, transfer memory, the uncached attribute and GPU
 * blocks all work on such memory (o2n/zalias_probe.h tests them). Each
 * chunk costs about 364 bytes of system resource.
 *
 * With delta 0 (off, or before set-up) map and unmap are the plain physical
 * ones on the address given. Both run on game threads inside the exception
 * entry (through o2n_heap_map_tramp in commit_asm.s): raw SVCs only, no
 * locks, no libc.
 */

#include <stdbool.h>
#include <stdint.h>

/* B - G (mod 2^64), 0 when off. Read by commit_asm.s. */
extern uint64_t g_o2n_heap_delta;

/* Turns the aliases on for the heap range [g, g + size) backed by [b, b +
   size): needs the process handle (o2n_loader_self). Returns false (logged)
   if not. */
bool o2n_heap_alias_setup(uint64_t g, uint64_t b, uint64_t size);
/* Turns the aliases off (the self-test failed): the caller has unmapped
   everything. */
void o2n_heap_alias_off(void);
bool o2n_heap_alias_on(void);

/* True if [addr, addr + size) lies in the aliased heap range. */
bool o2n_heap_inside(uint64_t addr, uint64_t size);

/* Maps [g, g + size) (page aligned): its B pages not mapped yet are mapped,
   and every part of G not shown yet is shown from B, except B pages that are
   locked (a module mapped from them, ro.c). Outside the range or with
   aliases off, svcMapPhysicalMemory(g, size). 0 or the first failing SVC's
   result (out of memory comes from the B map, o2n_commit_rc_waits). */
uint32_t o2n_heap_map(uint64_t g, uint64_t size);
/* Unmaps [g, g + size): every shown part of G is taken back, then the B
   pages are unmapped. A part with an attribute (IPC-locked, device-shared,
   uncached) cannot be taken back: the kernel refuses, and so does this,
   before it takes back anything (O2N_HEAP_RC_REFUSED, the kernel's
   InvalidCurrentMemory). */
#define O2N_HEAP_RC_REFUSED 0xd401u
uint32_t o2n_heap_unmap(uint64_t g, uint64_t size);

/* RAM compression: [g, g + size) is not shown and its B pages are mapped
   and filled already (o2n_heap_b): shows it. 0 or the SVC's result (the B
   pages stay mapped). */
uint32_t o2n_heap_show(uint64_t g, uint64_t size);
/* The B address behind g (g itself with aliases off). */
uint64_t o2n_heap_b(uint64_t g);

/* nn::ro (ro.c): a module's source [g, g + size) in the heap is taken back
   from G, so that svcMapProcessCodeMemory can map it from B (it needs plain
   Normal memory): returns the B address, or 0 with *rc set. After the module
   is unmapped, o2n_heap_reshow shows it at G again. */
uint64_t o2n_heap_lend(uint64_t g, uint64_t size, uint32_t *rc);
/* RAM compression's give-back without a pause: [g, g + size) taken back
   from the game whole, and B returned, only if B is plain read-write memory
   all through (no module source in it, no hole); else the range is shown
   again and *rc is set (O2N_HEAP_RC_REFUSED, or the kernel's result). A
   thread that touches the range meanwhile faults and waits in the exception
   entry. */
uint64_t o2n_heap_take(uint64_t g, uint64_t size, uint32_t *rc);
uint32_t o2n_heap_reshow(uint64_t g, uint64_t size);

/* Counters for the status line. */
typedef struct {
    uint64_t shown;     /* ranges shown in one step */
    uint64_t pieced;    /* ranges shown piece by piece (holes, races) */
    uint64_t taken;     /* ranges taken back in one step */
    uint64_t taken_pieced;
    uint32_t fail_rc;   /* the first failed alias or permission change */
    uint32_t fails;
    /* Thread-local pages (a thread's TLS, MemType_ThreadLocal) met inside
       the game's heap range while showing a chunk: the kernel put a new
       thread's TLS page there, and the game's heap would write over it.
       Never expected (commit_boot.c keeps the range out of the kernel's
       map region); the status line reports it. */
    uint64_t tls_pages;
    uint64_t tls_first; /* the first one's address */
} O2nHeapAliasStat;
extern O2nHeapAliasStat g_o2n_heap_stat;
