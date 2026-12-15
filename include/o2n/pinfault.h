#pragma once

/*
 * Lazy heap faults inside an SDK critical section (src/runtime/pinfault.c).
 *
 * nn::os::LockBusyMutex raises the thread's TLS disable counter (TLS+0x100)
 * while it holds a spinlock. A fault taken then pins the thread to its core
 * (kern_exception_handlers.cpp), and a pinned thread may only call
 * SynchronizePreemptionState, ReturnFromException and GetInfo
 * (KThread::SetPinnedSvcPermissions); with the counter set and not pinned it
 * may call no SVC at all (kern_svc_handlers_asm.s). So the exception entry
 * cannot map memory for such a thread: its MapPhysicalMemory would be an
 * invalid SVC inside the user exception, which ends the process without a
 * report.
 *
 * Instead the entry hands the fault to a helper thread (o2n_pinned_fault,
 * called through o2n_heap_map_tramp): the pinned thread spins without SVCs
 * until a helper has mapped the chunk (or brought a compressed one back, or
 * shown one on probation again), then returns from the exception, which a
 * pinned thread may. The helpers (cores 0, 1 and 3) poll for work every
 * O2N_PIN_POLL_NS. The pinned thread waits up to 3 s, holding the
 * exception entry meanwhile, then takes the crash path; a fault the helpers
 * cannot handle (outside the lazy heap, or the map failed) is logged by a
 * helper first, since the crash path's own SVCs are refused to a pinned
 * thread. A map that must wait for memory usually ends there: the
 * supervisor's reclaim pass may be starved by the pinned thread or blocked
 * pausing it.
 */

#include <stdbool.h>
#include <stdint.h>

#define O2N_PIN_POLL_NS 2000000ull
#define O2N_PIN_HELPERS 3

/* Launcher thread, after lazy memory is up: starts the helpers (cores 0, 1
   and 3). Returns false (logged) if it cannot; such faults then end the
   process. */
bool o2n_pin_start(void);

/* Exception entry (no SVC): the kernel's frame and esr of a data abort
   taken with the disable counter set. 0: resume (the chunk is mapped, or
   try again), else the crash path (a helper has logged the fault first). */
uint32_t o2n_pinned_fault(const uint8_t *frame, uint32_t esr);

typedef struct {
    uint64_t faults;    /* handled by a helper */
    uint64_t refused;   /* outside the lazy heap, or no helper: the crash path */
    uint64_t gave_up;   /* the helper did not answer, or the map failed: the same */
    uint64_t longest_ns;
    uint64_t last_far;
} O2nPinStat;
extern O2nPinStat g_o2n_pin_stat;
