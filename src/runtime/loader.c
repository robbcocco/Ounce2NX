#include "o2n/loader.h"

#include <switch.h>

#include "o2n/gate.h"
#include "o2n/log.h"

size_t __nx_heap_size = O2N_LAUNCHER_HEAP;
/* The launcher's SD card access: 2 fsp-srv sessions, not libnx's 3.
   Atmosphère's ams.mitm takes at most 61 fsp-srv sessions at once for every
   program it intercepts, and too few are left for hbmenu over the game (see
   fs_clone in ipc.c). The RomFS reads use the first session directly. The
   second keeps the shader pack's prefetch reads apart from the runtime's
   file writes. */
u32 __nx_fs_num_sessions = 2;

static Handle g_self;
static uint64_t g_heap_base;

static void self_receive_thread(void *arg)
{
    Handle session = (Handle)(uintptr_t)arg;
    void *base = armGetTls();
    hipcMakeRequestInline(base);
    s32 idx = 0;
    Result rc = svcReplyAndReceive(&idx, &session, 1, INVALID_HANDLE, UINT64_MAX);
    if (R_SUCCEEDED(rc)) {
        HipcParsedRequest r = hipcParseRequest(base);
        if (r.meta.num_copy_handles == 1) {
            g_self = r.data.copy_handles[0];
        }
    }
    svcCloseHandle(session);
}

/* A session's slot in the process's session limit comes back when the
   kernel destroys the session, after both of its ends are closed (mesosphere
   KSession::PostDestroy). Closing the runtime's end of a service session does
   not do that by itself: the service closes its end in its own loop, later.
   So a new session right after smExit() can fail at first. Each try waits
   5 ms, up to 1 s in all. 0x10801 is mesosphere's LimitReached. */
#define O2N_SESSION_TRIES 200

/* Reconnect to sm: after o2n_loader_self released it. */
uint32_t o2n_sm_reopen(void)
{
    Result rc = 0;
    int i;
    for (i = 0; i < O2N_SESSION_TRIES; i++) {
        rc = smInitialize();
        if (R_VALUE(rc) != KERNELRESULT(OutOfResource)) {
            break;
        }
        svcSleepThread(5000000ULL);
    }
    if (R_FAILED(rc)) {
        O2N_ERR("reconnecting to sm: failed: 0x%x (services can no longer be opened)", rc);
    } else if (i) {
        O2N_INFO("reconnecting to sm: the session slot came back after %d ms", i * 5);
    }
    return rc;
}

uint32_t o2n_loader_self(uint32_t *out_rc)
{
    if (g_self) {
        *out_rc = 0;
        return g_self;
    }
    /* pm gives the application resource group exactly one session
       (SessionCountMax = 1), and libnx's sm: connection holds it. Release
       sm: while the private session exists, as nx-hbloader does. */
    smExit();
    Handle server, client;
    Result rc = 0;
    int i;
    for (i = 0; i < O2N_SESSION_TRIES; i++) {
        rc = svcCreateSession(&server, &client, 0, 0);
        if (R_VALUE(rc) != KERNELRESULT(OutOfResource)) {
            break;
        }
        svcSleepThread(5000000ULL);
    }
    if (R_SUCCEEDED(rc) && i) {
        O2N_INFO("own process handle: the session slot came back after %d ms", i * 5);
    }
    if (R_FAILED(rc)) {
        O2N_ERR("own process handle: svcCreateSession: 0x%x (no session slot after %d ms)", rc,
                i * 5);
        o2n_sm_reopen();
        *out_rc = rc;
        return 0;
    }
    Thread t;
    rc = threadCreate(&t, self_receive_thread, (void *)(uintptr_t)server, NULL, 0x1000, 0x2C,
                      -2);
    if (R_SUCCEEDED(rc)) {
        rc = threadStart(&t);
        if (R_SUCCEEDED(rc)) {
            hipcMakeRequestInline(armGetTls(), .num_copy_handles = 1, )
                .copy_handles[0] = CUR_PROCESS_HANDLE;
            svcSendSyncRequest(client);
            threadWaitForExit(&t);
        }
        threadClose(&t);
    } else {
        svcCloseHandle(server);
    }
    svcCloseHandle(client);
    if (R_FAILED(rc)) {
        O2N_ERR("own process handle: receiver thread: 0x%x", rc);
    }
    o2n_sm_reopen();
    *out_rc = g_self ? 0 : (R_FAILED(rc) ? rc : MAKERESULT(Module_Libnx, LibnxError_NotFound));
    return g_self;
}

uint32_t o2n_heap_set_extra(uint64_t extra, uint64_t *extra_base)
{
    void *addr = NULL;
    Result rc = svcSetHeapSize(&addr, O2N_LAUNCHER_HEAP + extra);
    O2N_INFO("heap: SetHeapSize(0x%lx) -> 0x%x at 0x%lx", (unsigned long)(O2N_LAUNCHER_HEAP + extra),
             rc, (unsigned long)(uintptr_t)addr);
    if (R_SUCCEEDED(rc)) {
        g_heap_base = (uint64_t)(uintptr_t)addr;
        if (extra_base) {
            *extra_base = g_heap_base + O2N_LAUNCHER_HEAP;
        }
    }
    return rc;
}

uint64_t o2n_heap_base(void)
{
    if (!g_heap_base) {
        u64 v = 0;
        svcGetInfo(&v, InfoType_HeapRegionAddress, CUR_PROCESS_HANDLE, 0);
        g_heap_base = v;
    }
    return g_heap_base;
}

void o2n_loader_launcher_image(uint64_t *start, uint64_t *end)
{
    MemoryInfo mi;
    u32 pi;
    svcQueryMemory(&mi, &pi, (u64)(uintptr_t)&o2n_svc_trampoline);
    *start = mi.addr;
    uint64_t a = mi.addr + mi.size;
    for (;;) {
        if (R_FAILED(svcQueryMemory(&mi, &pi, a))) {
            break;
        }
        if ((mi.type & 0xFF) != MemType_CodeStatic && (mi.type & 0xFF) != MemType_CodeMutable) {
            break;
        }
        a = mi.addr + mi.size;
    }
    *end = a;
}

uint32_t o2n_loader_protect_module(uint64_t base, const O2nNsoHeader *h, uint64_t size)
{
    Result rc;
    uint32_t self_rc;
    Handle self = o2n_loader_self(&self_rc);
    if (!self) {
        return self_rc;
    }
    uint64_t ro = h->seg[1].mem_off, rw = h->seg[2].mem_off;
    struct {
        uint64_t off, len;
        u32 perm;
    } parts[3] = {
        {0, ro, Perm_Rx},
        {ro, rw - ro, Perm_R},
        {rw, size - rw, Perm_Rw},
    };
    for (int k = 0; k < 3; k++) {
        if (!parts[k].len) {
            continue;
        }
        rc = svcSetProcessMemoryPermission(self, base + parts[k].off, parts[k].len,
                                           parts[k].perm);
        if (R_FAILED(rc)) {
            O2N_ERR("SetProcessMemoryPermission(0x%lx, 0x%lx, %u) -> 0x%x",
                    (unsigned long)(base + parts[k].off), (unsigned long)parts[k].len,
                    parts[k].perm, rc);
            return rc;
        }
    }
    return 0;
}

uint32_t o2n_loader_unmap_module(uint64_t dst, uint64_t src, const O2nNsoHeader *h,
                                 uint64_t size)
{
    uint32_t self_rc;
    Handle self = o2n_loader_self(&self_rc);
    if (!self) {
        return self_rc;
    }
    uint64_t ro = h->seg[1].mem_off, rw = h->seg[2].mem_off;
    uint64_t parts[3][2] = {{0, ro}, {ro, rw - ro}, {rw, size - rw}};
    Result first = 0;
    for (int k = 0; k < 3; k++) {
        if (!parts[k][1]) {
            continue;
        }
        Result rc = svcUnmapProcessCodeMemory(self, dst + parts[k][0], src + parts[k][0],
                                              parts[k][1]);
        if (R_FAILED(rc) && !first) {
            first = rc;
        }
    }
    return first;
}
