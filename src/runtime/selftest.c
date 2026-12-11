/*
 * Self-test: runs a small synthetic ARMv8.3 + LSE + RCpc function through the
 * exact path a game takes (rewrite, MapProcessCodeMemory, permissions, SVC
 * gate) and checks its results. Proves on the console, before any game code
 * runs, that the primitive works and that rewritten code executes.
 */

#include <switch.h>

#include <stdio.h>
#include <string.h>

#include "o2n/boot.h"
#include "o2n/gate.h"
#include "o2n/loader.h"
#include "o2n/log.h"
#include "o2n/rewrite.h"
#include "o2n/util.h"

/* Assembled with llvm-mc -mattr=+v8.3a,+lse,+rcpc from:
 *     pacibsp
 *     stp   x29, x30, [sp, #-16]!
 *     mov   x2, #5
 *     ldaddal x2, x3, [x0]        ; mem[0] 10 -> 15, x3 = 10
 *     str   x3, [x0, #8]
 *     mov   x4, #15
 *     mov   x5, #42
 *     casal x4, x5, [x0]          ; mem[0] 15 -> 42, x4 = 15
 *     str   x4, [x0, #16]
 *     ldapr x6, [x0]              ; 42
 *     str   x6, [x0, #24]
 *     mrs   x7, cntpct_el0        ; scaled to 31.25 MHz by the rewrite
 *     str   x7, [x0, #32]
 *     mov   x9, x0
 *     mov   w1, #33               ; GetInfo id 33: answered by the gate
 *     mov   w2, #0
 *     mov   x3, #0
 *     svc   #0x29
 *     stp   x0, x1, [x9, #40]
 *     mov   w1, #0                ; GetInfo CoreMask: real kernel call
 *     mov   w2, #0xffff8001
 *     mov   x3, #0
 *     svc   #0x29
 *     stp   x0, x1, [x9, #56]
 *     mov   x10, #1
 *     pacga x10, x9, x9           ; 0 after the rewrite
 *     str   x10, [x9, #72]
 *     ldp   x29, x30, [sp], #16
 *     retab
 */
static const uint32_t k_blob[] = {
    0xd503237f, 0xa9bf7bfd, 0xd28000a2, 0xf8e20003, 0xf9000403, 0xd28001e4, 0xd2800545,
    0xc8e4fc05, 0xf9000804, 0xf8bfc006, 0xf9000c06, 0xd53be027, 0xf9001007, 0xaa0003e9,
    0x52800421, 0x52800002, 0xd2800003, 0xd4000521, 0xa9028520, 0x52800001, 0x52900022,
    0x72bfffe2, 0xd2800003, 0xd4000521, 0xa9038520, 0xd280002a, 0x9ac9312a, 0xf900252a,
    0xa8c17bfd, 0xd65f0fff,
};

#define PAGE 0x1000

typedef struct {
    uint64_t entry;
    uint64_t *mem;
} BlobRun;

/* The blob runs on its own thread: if rewritten code faults, the crash
   handler logs it and ends this thread, and the launcher keeps running. */
static void blob_thread(void *arg)
{
    BlobRun *b = arg;
    ((void (*)(uint64_t *))(uintptr_t)b->entry)(b->mem);
}

int o2n_selftest(char *err, size_t errsz)
{
    O2N_INFO("selftest: start");
    int ret = -1;
    uint64_t src = 0, dst = 0;
    bool mapped = false, heap = false;
    uint32_t rc;
    if (!envIsNso()) {
        snprintf(err, errsz, "needs the installed NSP (this is the NRO build)");
        return -1;
    }

    Handle self = o2n_loader_self(&rc);
    if (!self) {
        snprintf(err, errsz, "own process handle: 0x%x", rc);
        goto out;
    }
    O2N_INFO("selftest: own process handle ok");

    rc = o2n_heap_set_extra(O2N_HEAP_ALIGN, &src);
    if (R_FAILED(rc)) {
        snprintf(err, errsz, "heap extend: 0x%x", rc);
        goto out;
    }
    heap = true;
    memset((void *)(uintptr_t)src, 0, 2 * PAGE);
    memcpy((void *)(uintptr_t)src, k_blob, sizeof(k_blob));

    o2n_gate_reset();
    memset(g_o2n_gate.svc_allowed, 0xFF, sizeof(g_o2n_gate.svc_allowed));
    g_o2n_gate.scale_ticks = true;
    g_o2n_gate.svc_trace = O2N_TRACE_ALL;

    O2nRewriteOptions opt = {.scale_ticks = true,
                             .gate_entry = (uint64_t)(uintptr_t)&o2n_svc_trampoline};
    O2nRewriteStats st;
    char rerr[160];

    virtmemLock();
    dst = (uint64_t)(uintptr_t)virtmemFindCodeMemory(2 * PAGE, PAGE);
    O2nRewriteTarget t = {
        .text = (uint32_t *)(uintptr_t)src,
        .text_words = O2N_ARRAY_SIZE(k_blob),
        .text_addr = dst,
        .patch = (uint32_t *)(uintptr_t)(src + PAGE),
        .patch_cap = PAGE / 4,
        .patch_addr = dst + PAGE,
    };
    int ok = dst ? o2n_rewrite_apply(&t, &opt, &st, rerr, sizeof(rerr)) : -1;
    if (ok == 0) {
        rc = svcMapProcessCodeMemory(self, dst, src, 2 * PAGE);
    }
    virtmemUnlock();
    if (!dst) {
        snprintf(err, errsz, "no free code region");
        goto out;
    }
    if (ok != 0) {
        snprintf(err, errsz, "rewrite: %s", rerr);
        goto out;
    }
    O2N_INFO("selftest: rewrote ret_pac %u lse %u rcpc %u svc %u tick %u (%zu patch words)",
             st.sites[O2N_SITE_RET_PAC], st.sites[O2N_SITE_LSE], st.sites[O2N_SITE_RCPC],
             st.sites[O2N_SITE_SVC], st.sites[O2N_SITE_TICK], t.patch_used);
    if (R_FAILED(rc)) {
        snprintf(err, errsz, "MapProcessCodeMemory: 0x%x", rc);
        goto out;
    }
    mapped = true;
    rc = svcSetProcessMemoryPermission(self, dst, 2 * PAGE, Perm_Rx);
    if (R_FAILED(rc)) {
        snprintf(err, errsz, "SetProcessMemoryPermission: 0x%x", rc);
        goto out;
    }
    O2N_INFO("selftest: mapped at 0x%lx, running", (unsigned long)dst);
    o2n_logfile_pump();

    uint64_t mem[12] = {10};
    BlobRun run = {dst, mem};
    Thread th;
    rc = threadCreate(&th, blob_thread, &run, NULL, 0x4000, 0x2C, -2);
    if (R_FAILED(rc)) {
        snprintf(err, errsz, "create test thread: 0x%x", rc);
        goto out;
    }
    uint64_t t0 = armGetSystemTick();
    rc = threadStart(&th);
    if (R_FAILED(rc)) {
        threadClose(&th);
        snprintf(err, errsz, "start test thread: 0x%x", rc);
        goto out;
    }
    rc = svcWaitSynchronizationSingle(th.handle, 5000000000ULL);
    uint64_t t1 = armGetSystemTick();
    if (R_FAILED(rc)) {
        /* Still running inside the mapping: leave it and the heap alone. */
        snprintf(err, errsz, "the rewritten code did not return within 5 s");
        mapped = heap = false;
        goto out;
    }
    threadClose(&th);
    if (__atomic_load_n(&g_o2n_stop.reason, __ATOMIC_ACQUIRE) == O2N_STOP_CRASH) {
        snprintf(err, errsz, "the rewritten code crashed (crash report above)");
        goto out;
    }

    u64 cores = 0;
    svcGetInfo(&cores, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0);
    uint64_t lo = t0 / 384 * 625, hi = t1 / 384 * 625 + 625;
    struct {
        const char *what;
        bool ok;
    } checks[] = {
        {"ldaddal old value", mem[1] == 10},
        {"casal old value", mem[2] == 15},
        {"memory after casal", mem[0] == 42},
        {"ldapr value", mem[3] == 42},
        {"scaled counter", mem[4] >= lo && mem[4] <= hi},
        {"gate answer (GetInfo 33)", mem[5] == 0 && mem[6] == 0x1000},
        {"kernel call (GetInfo CoreMask)", mem[7] == 0 && mem[8] == cores},
        {"pacga rewrite", mem[9] == 0},
    };
    int bad = 0;
    for (size_t k = 0; k < O2N_ARRAY_SIZE(checks); k++) {
        if (!checks[k].ok) {
            O2N_ERR("selftest: %s FAILED", checks[k].what);
            if (!bad) {
                snprintf(err, errsz, "%s failed", checks[k].what);
            }
            bad++;
        }
    }
    O2N_INFO("selftest: mem %lx %lx %lx %lx tick %lx [%lx..%lx] info %lx/%lx %lx/%lx",
             (unsigned long)mem[0], (unsigned long)mem[1], (unsigned long)mem[2],
             (unsigned long)mem[3], (unsigned long)mem[4], (unsigned long)lo, (unsigned long)hi,
             (unsigned long)mem[5], (unsigned long)mem[6], (unsigned long)mem[7],
             (unsigned long)mem[8]);
    if (!bad) {
        ret = 0;
        O2N_INFO("selftest: all checks passed");
    }

out:
    if (mapped) {
        rc = svcUnmapProcessCodeMemory(self, dst, src, 2 * PAGE);
        if (R_FAILED(rc)) {
            O2N_ERR("selftest: unmap: 0x%x", rc);
            ret = -1;
            heap = false; /* the source is still aliased; leave the heap as is */
        }
    }
    if (heap) {
        o2n_heap_set_extra(0, NULL);
    }
    o2n_gate_reset();
    if (ret != 0) {
        O2N_ERR("selftest: %s", err);
    }
    o2n_logfile_pump();
    return ret;
}
