#ifndef O2N_LOCKSPIN_H
#define O2N_LOCKSPIN_H

#include <stdbool.h>
#include <stdint.h>

/* The lock spin (game.ini lock_spin; docs/architecture.md, Lock spin).

   A game lock is a 32-bit word: 0 free, else the owner thread's handle, with
   O2N_LOCK_WAIT_BIT set once a thread waits for it. The SDK's lock loop sets
   that bit and calls svcArbitrateLock(owner, addr, tag); the kernel first
   checks the word, and when it no longer reads owner | O2N_LOCK_WAIT_BIT it
   returns success at once, and the loop tries to take the lock again.
   Otherwise the thread waits in the kernel, and when the owner frees the lock
   the kernel hands it to that thread, which may not get a core for a while:
   every other thread that wants the lock waits on it meanwhile.

   o2n_lock_spin makes the kernel's first check again and again for up to
   limit clock ticks, before the kernel is entered. True: the word changed
   (the call is answered with success, as the kernel would; no kernel wait).
   False: still held; the kernel waits as usual. *spent gets the ticks
   spent, *seen the word last read: 0 when the lock was freed, else a new
   owner (one the kernel handed it to, when a thread waits there).
   Portable: the host tests run it with a fake clock. */
#define O2N_LOCK_WAIT_BIT 0x40000000u

/* How long the gate checks a lock before the kernel's wait. Locks such as a
   game's GPU memory allocator's are often held for only a few
   microseconds. */
#define O2N_LOCK_SPIN_NS 20000u

static inline bool o2n_lock_spin(const volatile uint32_t *word, uint32_t want, uint64_t limit,
                                 uint64_t (*clock)(void), uint64_t *spent, uint32_t *seen)
{
    uint64_t t0 = clock();
    for (;;) {
        uint32_t v = __atomic_load_n(word, __ATOMIC_ACQUIRE);
        if (v != want) {
            *spent = clock() - t0;
            *seen = v;
            return true;
        }
        uint64_t d = clock() - t0;
        if (d >= limit) {
            *spent = d;
            *seen = v;
            return false;
        }
#if defined(__aarch64__)
        __asm__ volatile("yield" ::: "memory");
#endif
    }
}

#endif
