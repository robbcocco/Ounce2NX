/* Lazy heap faults inside an SDK critical section. See o2n/pinfault.h. */

#include <switch.h>

#include <malloc.h>

#include "o2n/boot.h"
#include "o2n/commit.h"
#include "o2n/gate.h"
#include "o2n/log.h"
#include "o2n/pinfault.h"
#include "o2n/zram.h"

O2nPinStat g_o2n_pin_stat;

/* The one request: the exception entry lets one thread in at a time. seq
   is raised by the faulting thread, taken by the helper that claims it,
   done when its rc is written. */
static struct {
    uint64_t far;
    uint64_t pc;
    uint64_t lr;
    uint32_t esr;
    uint32_t report; /* not handled: the helper logs it, the thread then stops */
    uint32_t seq;
    uint32_t taken;
    uint32_t done;
    uint32_t rc;
} g_req;

static bool g_on;
static Thread g_helpers[O2N_PIN_HELPERS];
/* Repeats of one address (entry only): a fault that comes back every time
   goes to the crash path instead of spinning forever. */
static uint64_t g_rep_far;
static uint32_t g_rep_run;
#define PIN_REPEAT_MAX 500u
#define PIN_WAIT_NS 3000000000ull   /* longer than a map's 2 s of memory waits */
#define PIN_REPORT_NS 1000000000ull /* for the report's line to reach the card */

/* c->map with the entry's waits for memory: a reclaim pass asked for, up
   to 5 ms, up to O2N_COMMIT_OOM_TRIES timed-out waits (o2n/commit.h). */
static uint32_t map_wait(O2nCommit *c, uint64_t chunk, uint64_t size)
{
    uint32_t rc, tries = 0;
    while ((rc = c->map(chunk, size)) && o2n_commit_rc_waits(rc) &&
           tries < O2N_COMMIT_OOM_TRIES) {
        tries += o2n_commit_oom_wait(c);
    }
    if (rc) {
        o2n_commit_note_fail(c, chunk, rc);
    }
    return rc;
}

/* handle(): resumed without anything done (the access is retried). */
#define PIN_RETRY 0x7fffffffu

/* On the helper: what the exception entry does for a lazy heap fault,
   without touching the heap (the helper must never fault: the entry is
   held by the pinned thread). 0: done (mapped, brought back or shown
   again), PIN_RETRY: nothing done, retried; else the crash path. */
static uint32_t handle(uint64_t far, uint32_t esr)
{
    O2nCommit *c = &g_o2n_commit;
    uint32_t dfsc = esr & 0x3c;
    if (dfsc == 0x0c) {
        return PIN_RETRY; /* a reclaim's read-only moment */
    }
    if (dfsc != 0x04) {
        return 1;
    }
    uint64_t idx = (far - c->base) >> c->shift, size = 1ull << c->shift;
    uint64_t chunk = c->base + (idx << c->shift);
    uint64_t bit = 1ull << (idx % 64);
    if (__atomic_load_n(&c->bitmap[idx / 64], __ATOMIC_ACQUIRE) & bit) {
        uint32_t *zrec = __atomic_load_n(&c->zrec, __ATOMIC_ACQUIRE);
        uint32_t r = zrec ? __atomic_load_n(&zrec[idx], __ATOMIC_ACQUIRE) : 0;
        if (r == O2N_ZREC_BUSY) {
            return PIN_RETRY;
        }
        if (r) {
            uint32_t zrc = o2n_zram_fault(idx);
            return zrc == 1 ? PIN_RETRY : zrc;
        }
        /* Marked mapped (as the entry's label 12): pages a reclaim gave
           back, or parts not shown (o2n_heap_map maps and shows only what
           is missing; nothing if all is there). The hole mark is cleared
           first and set again if the map fails. Counted as a retry: an
           address that stays unmapped reaches PIN_REPEAT_MAX. */
        uint64_t *holes = c->holes;
        uint64_t hbit = holes ? __atomic_load_n(&holes[idx / 64], __ATOMIC_ACQUIRE) & bit : 0;
        if (hbit) {
            __atomic_fetch_and(&holes[idx / 64], ~bit, __ATOMIC_ACQ_REL);
        }
        uint32_t rc = map_wait(c, chunk, size);
        if (rc && hbit) {
            __atomic_fetch_or(&holes[idx / 64], bit, __ATOMIC_ACQ_REL);
        }
        return rc ? rc : PIN_RETRY;
    }
    uint32_t rc = map_wait(c, chunk, size);
    if (!rc && o2n_commit_mark(c, idx)) { /* counts the chunk */
        __atomic_add_fetch(&c->faults, 1, __ATOMIC_RELAXED);
    }
    return rc;
}

static void helper_main(void *arg)
{
    (void)arg;
    for (;;) {
        uint32_t s = __atomic_load_n(&g_req.seq, __ATOMIC_ACQUIRE);
        uint32_t t = __atomic_load_n(&g_req.taken, __ATOMIC_ACQUIRE);
        if (s != t &&
            __atomic_compare_exchange_n(&g_req.taken, &t, s, false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) {
            uint32_t rc = 0;
            if (g_req.report) {
                O2N_ERR("lazy memory: a fault at 0x%lx (esr 0x%x, pc 0x%lx, lr 0x%lx) inside an "
                        "SDK critical section was not handled (%s); the game stops",
                        (unsigned long)g_req.far, g_req.esr, (unsigned long)g_req.pc,
                        (unsigned long)g_req.lr,
                        g_req.report == 1 ? "outside the lazy heap" : "the map failed");
                o2n_logfile_pump();
            } else {
                rc = handle(g_req.far, g_req.esr);
            }
            __atomic_store_n(&g_req.rc, rc, __ATOMIC_RELAXED);
            __atomic_store_n(&g_req.done, s, __ATOMIC_RELEASE);
            continue;
        }
        svcSleepThread((s64)O2N_PIN_POLL_NS);
    }
}

/* Posts the request and spins (no SVC) until a helper has answered it, or
   for wait_ns. true: answered, *rc its result. */
static bool ask(uint32_t report, uint64_t wait_ns, uint32_t *rc)
{
    u64 t0 = armGetSystemTick();
    uint32_t seq = g_req.seq + 1;
    g_req.report = report;
    __atomic_store_n(&g_req.seq, seq, __ATOMIC_RELEASE);
    while (__atomic_load_n(&g_req.done, __ATOMIC_ACQUIRE) != seq) {
        if (armTicksToNs(armGetSystemTick() - t0) > wait_ns) {
            /* Taken back if no helper has claimed it yet, so that a late
               helper does not act on a stale request. */
            uint32_t t = seq - 1;
            __atomic_compare_exchange_n(&g_req.taken, &t, seq, false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE);
            return false;
        }
        __asm__ volatile("yield");
    }
    uint64_t ns = armTicksToNs(armGetSystemTick() - t0);
    if (!report && ns > g_o2n_pin_stat.longest_ns) {
        g_o2n_pin_stat.longest_ns = ns;
    }
    *rc = __atomic_load_n(&g_req.rc, __ATOMIC_RELAXED);
    return true;
}

/* Not handled: the helper logs it (the crash path cannot, its SVCs are
   refused to a pinned thread), then the crash path ends the process. */
static uint32_t give_up(uint32_t why)
{
    uint32_t rc;
    if (__atomic_load_n(&g_on, __ATOMIC_ACQUIRE)) {
        ask(why, PIN_REPORT_NS, &rc);
    }
    return 1;
}

uint32_t o2n_pinned_fault(const uint8_t *frame, uint32_t esr)
{
    O2nCommit *c = &g_o2n_commit;
    O2nPinStat *st = &g_o2n_pin_stat;
    uint64_t far = *(const uint64_t *)(frame + 0x70);
    g_req.far = far;
    g_req.esr = esr;
    g_req.pc = *(const uint64_t *)(frame + 0x58);
    g_req.lr = *(const uint64_t *)(frame + 0x48);
    st->last_far = far;
    if (!__atomic_load_n(&g_on, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&c->enabled, __ATOMIC_ACQUIRE) || !o2n_commit_inside(c, far)) {
        st->refused++;
        return give_up(1);
    }
    if (far == g_rep_far) {
        if (++g_rep_run > PIN_REPEAT_MAX) {
            st->gave_up++;
            return give_up(2);
        }
    } else {
        g_rep_far = far;
        g_rep_run = 1;
    }
    uint32_t rc = 1;
    if (!ask(0, PIN_WAIT_NS, &rc) || (rc && rc != PIN_RETRY)) {
        st->gave_up++;
        return give_up(2);
    }
    if (rc == 0) {
        /* done: only retries count toward PIN_REPEAT_MAX (a chunk on
           probation or compressed may come back at one address again and
           again) */
        g_rep_far = 0;
        g_rep_run = 0;
        st->faults++;
    }
    return 0;
}

extern uint64_t g_o2n_zstack_top; /* zram.c: the entry's stack for C calls */

bool o2n_pin_start(void)
{
    /* The entry calls o2n_pinned_fault on the runtime's stack, which the
       aliased heap and RAM compression set up; without either, one here. */
    if (!g_o2n_zstack_top) {
        void *stack = memalign(16, 0x2000);
        if (!stack) {
            O2N_ERR("lazy memory: no stack for critical-section faults; they end the game as "
                    "before");
            return false;
        }
        g_o2n_zstack_top = (uint64_t)(uintptr_t)stack + 0x2000;
    }
    /* At the SDK's highest priority, so that a request is taken within a
       poll. The kernel runs no other thread of the process on the core of a
       pinned thread, and two game threads may be pinned at once (on cores 0
       to 2, where the gate folds game threads): one helper on core 3 too,
       which no game thread shares. */
    static const int k_cores[O2N_PIN_HELPERS] = {0, 1, 3};
    static const char *const k_names[O2N_PIN_HELPERS] = {"fault helper core 0",
                                                         "fault helper core 1",
                                                         "fault helper core 3"};
    for (int k = 0; k < O2N_PIN_HELPERS; k++) {
        Result rc =
            threadCreate(&g_helpers[k], helper_main, NULL, NULL, 0x2000, 0x1c, k_cores[k]);
        if (R_SUCCEEDED(rc)) {
            rc = threadStart(&g_helpers[k]);
        }
        if (R_SUCCEEDED(rc)) {
            /* Their 2 ms polls show in the frame pacing CPU line. */
            o2n_gate_note_own_thread(k_names[k], g_helpers[k].handle);
        }
        if (R_FAILED(rc)) {
            O2N_ERR("lazy memory: critical-section fault helper %d: 0x%x; such faults end the "
                    "game as before",
                    k, rc);
            return false;
        }
    }
    __atomic_store_n(&g_on, true, __ATOMIC_RELEASE);
    O2N_INFO("lazy memory: faults inside SDK critical sections go to %d helper threads (cores 0, "
             "1 and 3, polled every %llu ms)",
             O2N_PIN_HELPERS, O2N_PIN_POLL_NS / 1000000ull);
    return true;
}
