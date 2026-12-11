#include "o2n/gfx.h"
#include "o2n/s2only.h"

#include <switch/types.h>
#include <switch/arm/counter.h>
#include <switch/kernel/svc.h>
#include <switch/result.h>

#include "o2n/gate.h"
#include "o2n/ipc.h"
#include "o2n/log.h"
#include "o2n/util.h"

/*
 * The SDK graphics functions the runtime replaces. Runs on game threads (see
 * GAME_THREAD_OBJS): no libnx state and no newlib; anything that needs libnx
 * goes to the service thread through o2n_gfx_call.
 *
 * Signatures follow the mangled names. Results are nn::Result, a 32-bit value
 * returned in w0. Errors use libnx's result codes, because libnx is what
 * implements the functions here.
 */

O2nGfxRuntime g_o2n_gfx;

#define RC_BAD_INPUT MAKERESULT(Module_Libnx, LibnxError_BadInput)
#define RC_NOT_INITIALIZED MAKERESULT(Module_Libnx, LibnxError_NotInitialized)
/* A second layer: the runtime has one, the application's default layer. */
#define RC_ONE_LAYER MAKERESULT(Module_Libnx, LibnxError_AlreadyInitialized)
/* The service thread did not finish an operation in time. */
#define RC_TIMED_OUT MAKERESULT(Module_Kernel, KernelError_TimedOut)

/* --- locks and the service mailbox ---------------------------------------- */

static void wait_while(uint32_t *addr, uint32_t value)
{
    svcWaitForAddress(addr, ArbitrationType_WaitIfEqual, (s32)value, -1);
}

static void wake(uint32_t *addr, s32 count)
{
    svcSignalToAddress(addr, SignalType_Signal, 0, count);
}

static void lock(uint32_t *l)
{
    for (;;) {
        uint32_t free_ = 0;
        if (__atomic_compare_exchange_n(l, &free_, 1, false, __ATOMIC_ACQUIRE,
                                        __ATOMIC_RELAXED)) {
            return;
        }
        wait_while(l, 1);
    }
}

/* Set when a service operation overran its deadline. Its caller left the
   mailbox locked and the service thread is still inside libnx. */
static bool g_stuck;

static bool stuck(void)
{
    return __atomic_load_n(&g_stuck, __ATOMIC_ACQUIRE);
}

static int32_t boost_caller(void);

/* lock() for the mailbox: gives up (false) once presenting is stuck. A
   caller that has to wait for it waits one priority step up, like one that
   waits for the answer (boost_caller); *boosted gets the priority to put
   back, or stays -1. */
static bool lock_mailbox(uint32_t *l, int32_t *boosted)
{
    for (;;) {
        if (stuck()) {
            return false;
        }
        uint32_t free_ = 0;
        if (__atomic_compare_exchange_n(l, &free_, 1, false, __ATOMIC_ACQUIRE,
                                        __ATOMIC_RELAXED)) {
            return true;
        }
        if (*boosted < 0) {
            *boosted = boost_caller();
        }
        wait_while(l, 1);
    }
}

static void unlock(uint32_t *l)
{
    __atomic_store_n(l, 0, __ATOMIC_RELEASE);
    wake(l, 1);
}

enum { MB_IDLE = 0, MB_REQUEST, MB_DONE };

typedef struct {
    uint32_t lock;
    uint32_t state;
    uint32_t op;
    uint32_t result;
    uint64_t arg[2];
    uint32_t seq; /* requests so far (o2n_gfx_peek) */
} Mailbox;

static Mailbox g_mb __attribute__((aligned(64)));

/* The service thread's doorbell: every request and every piece of queued
   NVN work (nvn.c, posted queue work) adds one and wakes it. The service
   thread reads it before it looks for work and sleeps only while it is
   unchanged, so neither kind of wake-up can be lost. */
static uint32_t g_bell __attribute__((aligned(64)));

static void ring_bell(void)
{
    __atomic_add_fetch(&g_bell, 1, __ATOMIC_SEQ_CST);
    wake(&g_bell, -1);
}

/* How long a caller polls for the service thread's answer before it blocks. */
#define CALL_SPIN_NS 20000ULL
/* A blocked caller looks at the clock at least this often. A longer gap
   between two looks means the process was held, not that the service was
   slow: the console slept (the screen went off when the player left it), and
   the clock went on meanwhile. The deadline moves on by the gap. */
#define CALL_LOOK_NS 100000000ULL
#define CALL_HELD_NS 1000000000ULL

/*
 * A caller that blocks in o2n_gfx_call gives up its core, which the console
 * never makes it do: there the NVN call runs in the calling thread. Woken, it
 * queues behind any busy thread of its own priority on its core, and Horizon
 * time-slices only priority 59 (mesosphere KScheduler), so it can wait until
 * that thread blocks. On the console, in the
 * gameplay freezes of 0.3-2.5 s the game's main thread (priority 44, core 0
 * only) was woken but not running while a loading worker it created on the
 * default core (also priority 44, core 0 only) ran. So the caller waits one
 * priority step higher: its wake-up preempts such a thread, and back at its
 * own priority while running it keeps the core (a running thread whose
 * priority changes stays at the front of its queue, KPriorityQueue::
 * ChangePriority). Its priority is put back only if nothing changed it
 * meanwhile. Returns the priority to put back, or -1.
 */
static int32_t boost_caller(void)
{
    static bool told;
    s32 prio = -1;
    if (R_FAILED(svcGetThreadPriority(&prio, CUR_THREAD_HANDLE)) || prio <= 0) {
        return -1;
    }
    Result rc = svcSetThreadPriority(CUR_THREAD_HANDLE, (u32)(prio - 1));
    if (R_FAILED(rc)) {
        if (!__atomic_exchange_n(&told, true, __ATOMIC_RELAXED)) {
            O2N_INFO("gfx: a caller waiting for the service thread keeps priority %d (raising it "
                     "failed: 0x%x)", (int)prio, (unsigned)rc);
        }
        return -1;
    }
    return prio;
}

static void unboost_caller(int32_t prio)
{
    s32 now = -1;
    if (prio >= 0 && R_SUCCEEDED(svcGetThreadPriority(&now, CUR_THREAD_HANDLE)) &&
        now == prio - 1) {
        svcSetThreadPriority(CUR_THREAD_HANDLE, (u32)prio);
    }
}

/* A call that takes longer than this is logged (SLOW_CALL_LINES at most):
   the wait for the mailbox and for the answer, to tell a busy service
   thread from a caller that did not get its core back. */
#define SLOW_CALL_MS 100u
#define SLOW_CALL_LINES 32u

static void note_slow_call(uint32_t op, u64 t0, u64 t_locked, u64 t_done, int32_t boosted)
{
    static uint32_t lines;
    uint64_t total = armTicksToNs(t_done - t0) / 1000000ull;
    if (total < SLOW_CALL_MS || __atomic_fetch_add(&lines, 1, __ATOMIC_RELAXED) >= SLOW_CALL_LINES) {
        return;
    }
    u64 tid = 0;
    s32 prio = -1;
    svcGetThreadId(&tid, CUR_THREAD_HANDLE);
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    O2N_INFO("gfx: a service call took %lu ms: %lu ms waiting for the mailbox, %lu ms for the "
             "answer (operation %u, thread %lu, priority %d%s)",
             (unsigned long)total, (unsigned long)(armTicksToNs(t_locked - t0) / 1000000ull),
             (unsigned long)(armTicksToNs(t_done - t_locked) / 1000000ull), op,
             (unsigned long)tid, (int)prio, boosted >= 0 ? ", raised one step while waiting" : "");
}

uint32_t o2n_gfx_call(uint32_t op, uint64_t arg0, uint64_t arg1, uint32_t timeout_ms)
{
    if (!__atomic_load_n(&g_o2n_gfx.ready, __ATOMIC_ACQUIRE)) {
        return RC_NOT_INITIALIZED;
    }
    u64 t0 = armGetSystemTick();
    int32_t boosted = -1;
    if (!lock_mailbox(&g_mb.lock, &boosted)) {
        unboost_caller(boosted);
        return RC_TIMED_OUT;
    }
    g_mb.op = op;
    g_mb.arg[0] = arg0;
    g_mb.arg[1] = arg1;
    g_mb.seq++;
    __atomic_store_n(&g_mb.state, MB_REQUEST, __ATOMIC_RELEASE);
    ring_bell();
    u64 start = armGetSystemTick();
    u64 deadline = start + armNsToTicks((u64)timeout_ms * 1000000ULL);
    u64 spin_end = start + armNsToTicks(CALL_SPIN_NS);
    u64 last = start, held = 0;
    bool blocked = boosted >= 0;
    uint32_t s;
    while ((s = __atomic_load_n(&g_mb.state, __ATOMIC_ACQUIRE)) != MB_DONE) {
        u64 now = armGetSystemTick();
        if (now - last >= armNsToTicks(CALL_HELD_NS)) {
            deadline += now - last;
            held += now - last;
        }
        last = now;
        if (now >= deadline) {
            unboost_caller(boosted);
            /* The mailbox stays locked; waiters see the flag and give up. */
            __atomic_store_n(&g_stuck, true, __ATOMIC_RELEASE);
            wake(&g_mb.lock, -1);
            O2N_ERR("gfx: operation %u did not finish in %u ms (%u frames presented so far); "
                    "presenting is stuck, later graphics service calls fail",
                    op, timeout_ms, __atomic_load_n(&g_o2n_gfx.frames, __ATOMIC_RELAXED));
            return RC_TIMED_OUT;
        }
        if (now < spin_end) {
            __asm__ volatile("yield");
            continue;
        }
        if (!blocked) {
            blocked = true;
            boosted = boost_caller();
        }
        u64 wait = armTicksToNs(deadline - now);
        svcWaitForAddress(&g_mb.state, ArbitrationType_WaitIfEqual, (s32)s,
                          (s64)(wait < CALL_LOOK_NS ? wait : CALL_LOOK_NS));
    }
    if (held) {
        O2N_INFO("gfx: operation %u waited through %lu ms in which the process was held (the "
                 "console asleep); its deadline moved on by that much",
                 op, (unsigned long)(armTicksToNs(held) / 1000000ull));
    }
    unboost_caller(boosted);
    uint32_t rc = g_mb.result;
    __atomic_store_n(&g_mb.state, MB_IDLE, __ATOMIC_RELAXED);
    unlock(&g_mb.lock);
    note_slow_call(op, t0, start, armGetSystemTick(), boosted);
    return rc;
}

bool o2n_gfx_stuck(void)
{
    return stuck();
}

bool o2n_gfx_busy(uint32_t *op)
{
    *op = __atomic_load_n(&g_mb.op, __ATOMIC_RELAXED);
    return stuck() || __atomic_load_n(&g_mb.lock, __ATOMIC_ACQUIRE) != 0 || o2n_nvn_post_busy();
}

uint32_t o2n_gfx_run(O2nGfxFn fn, void *ctx, uint32_t timeout_ms)
{
    return o2n_gfx_call(O2N_GFX_OP_RUN, (uint64_t)(uintptr_t)fn, (uint64_t)(uintptr_t)ctx,
                        timeout_ms);
}

void o2n_gfx_kick(void)
{
    ring_bell();
}

uint32_t o2n_gfx_bell(void)
{
    return __atomic_load_n(&g_bell, __ATOMIC_SEQ_CST);
}

bool o2n_gfx_wait_bell(uint32_t seen, uint64_t timeout_ns)
{
    if (__atomic_load_n(&g_bell, __ATOMIC_SEQ_CST) != seen) {
        return true;
    }
    Result rc = svcWaitForAddress(&g_bell, ArbitrationType_WaitIfEqual, (s32)seen,
                                  timeout_ns == UINT64_MAX ? -1 : (s64)timeout_ns);
    return rc != RC_TIMED_OUT;
}

uint32_t o2n_gfx_peek(uint64_t arg[2], uint32_t *seq)
{
    if (__atomic_load_n(&g_mb.state, __ATOMIC_ACQUIRE) != MB_REQUEST) {
        return O2N_GFX_OP_NONE;
    }
    arg[0] = g_mb.arg[0];
    arg[1] = g_mb.arg[1];
    *seq = g_mb.seq;
    return g_mb.op;
}

void o2n_gfx_serve_done(uint32_t result)
{
    g_mb.result = result;
    __atomic_store_n(&g_mb.state, MB_DONE, __ATOMIC_RELEASE);
    wake(&g_mb.state, -1);
}

/* --- first-call log -------------------------------------------------------- */

enum {
    H_INIT_GRAPHICS,
    H_SET_ALLOCATOR,
    H_NVN_BOOTSTRAP,
    H_VI_INITIALIZE,
    H_VI_FINALIZE,
    H_VI_OPEN_DEFAULT_DISPLAY,
    H_VI_CLOSE_DISPLAY,
    H_VI_CREATE_LAYER,
    H_VI_DESTROY_LAYER,
    H_VI_GET_NATIVE_WINDOW,
    H_VI_SET_VRR,
    H_VI_HDR_EXTENDED,
    H_VI_HDR_STANDARD,
    H_NV_INIT_CHECK,
    H_VI_BUFFER_MAX,
    H_VI_SWAP_EXT,
    H_VI_CREATE_LAYER_SIZE,
    H_IMPLEMENTED,
};

static uint64_t g_called;

static bool first_call(uint32_t idx)
{
    uint64_t bit = 1ULL << idx;
    return !(__atomic_fetch_or(&g_called, bit, __ATOMIC_RELAXED) & bit);
}

/* Logs who called hook idx the first time. fp is the hook's own frame, whose
   record holds the game caller's return address. */
static void note_first(uint32_t idx, uint64_t fp)
{
    O2N_INFO("gfx: first call of %s; backtrace:", g_o2n_gfx_hooks[idx].name);
    o2n_gate_log_backtrace(O2N_LOG_INFO, fp);
}

#define FIRST_CALL(idx)                                                                            \
    do {                                                                                           \
        if (first_call(idx)) {                                                                     \
            note_first(idx, (uint64_t)(uintptr_t)__builtin_frame_address(0));                      \
        }                                                                                          \
    } while (0)

/* The game's layer, created at the first graphics call that needs it. */
static uint32_t open_layer(const char *from)
{
    uint32_t rc = o2n_gfx_call(O2N_GFX_OP_OPEN_LAYER, 0, 0, O2N_GFX_OPEN_TIMEOUT_MS);
    if (rc) {
        O2N_ERR("gfx: opening the game layer (for %s): 0x%x", from, rc);
    }
    return rc;
}

/* The game's layer gets its first frame once, from the first hook that
   reaches the service thread: one black frame, so the layer has shown a
   buffer before NVN takes its window, as on every hardware run so far. */
static bool g_hook_colour_shown;

static void show_hook_colour(const char *from)
{
    bool expected = false;
    if (!__atomic_compare_exchange_n(&g_hook_colour_shown, &expected, true, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return;
    }
    if (open_layer(from) != 0) {
        return;
    }
    uint32_t rc = o2n_gfx_call(O2N_GFX_OP_SHOW, 0x000000u, 0, O2N_GFX_SHOW_TIMEOUT_MS);
    if (rc) {
        O2N_ERR("gfx: first frame on the game layer (from %s): 0x%x", from, rc);
    }
}

/* --- nv -------------------------------------------------------------------- */

static struct {
    void *(*alloc)(size_t size, size_t align, void *user);
    void (*free)(void *p, void *user);
    void *(*realloc)(void *p, size_t size, void *user);
    void *user;
} g_allocator;

static bool g_nv_initialized; /* the game called nv::InitializeGraphics */

/* nv::InitializeGraphics(void*, unsigned long). On Switch 1 the memory
   becomes the nv service's transfer memory. The runtime opened nvdrv at boot
   with its own transfer memory, so the block is only recorded. */
static void hk_initialize_graphics(void *mem, size_t size)
{
    FIRST_CALL(H_INIT_GRAPHICS);
    __atomic_store_n(&g_nv_initialized, true, __ATOMIC_RELEASE);
    O2N_INFO("nv::InitializeGraphics(0x%lx, 0x%lx): %s", (unsigned long)(uintptr_t)mem,
             (unsigned long)size,
             g_o2n_gfx.ready ? "graphics run on the Switch 1 nv service, open since boot"
                             : "graphics did NOT start at boot (see above); calls will fail");
}

/* nv::InitCheck(). The SDK stops the game unless nv::InitializeGraphics has
   set the SDK's graphics state, which the hook above replaces and so never
   sets. The Switch 2 movie library calls it before each video decoder (one
   title stopped there on its opening movie). The check passes when the game
   called nv::InitializeGraphics and the runtime's graphics started at boot;
   otherwise the game stops, as with the SDK, and the log says why. */
static void hk_nv_init_check(void)
{
    FIRST_CALL(H_NV_INIT_CHECK);
    bool init = __atomic_load_n(&g_nv_initialized, __ATOMIC_ACQUIRE);
    if (init && g_o2n_gfx.ready) {
        return;
    }
    uint64_t fp = (uint64_t)(uintptr_t)__builtin_frame_address(0);
    uint64_t lr = (uint64_t)(uintptr_t)__builtin_return_address(0);
    char where[48];
    o2n_gate_describe(lr, where, sizeof(where));
    O2N_ERR("nv::InitCheck from %s: %s; the SDK stops the game here, and so does the runtime",
            where,
            !init ? "the game has not called nv::InitializeGraphics"
                  : "the runtime's graphics did not start at boot (see above)");
    o2n_gate_log_backtrace(O2N_LOG_ERROR, fp);
    o2n_gate_stop_what(O2N_STOP_BREAK, 0, H_NV_INIT_CHECK, lr, "nv::InitCheck");
    o2n_gate_park();
}

/* nv::SetGraphicsAllocator(alloc, free, realloc, user). Recorded only: these
   are game functions and expect the game's thread state, so the service
   thread never calls them. */
static void hk_set_graphics_allocator(void *(*a)(size_t, size_t, void *),
                                      void (*f)(void *, void *),
                                      void *(*r)(void *, size_t, void *), void *user)
{
    FIRST_CALL(H_SET_ALLOCATOR);
    g_allocator.alloc = a;
    g_allocator.free = f;
    g_allocator.realloc = r;
    g_allocator.user = user;
    O2N_INFO("nv::SetGraphicsAllocator: recorded (not used yet)");
}

/* --- NVN ------------------------------------------------------------------- */

#define NVN_NAME_MAX 64

static char g_nvn_names[O2N_NVN_STUBS][NVN_NAME_MAX];
static uint32_t g_nvn_count;
static uint32_t g_nvn_lock;
static bool g_nvn_full_logged;

/* The function pointer the game gets for an NVN name. No NVN function is
   implemented yet: each name gets its own stub, which names the function and
   stops the game when it is called. */
static void *hk_nvn_get_proc_address(const void *device, const char *name);
static uint32_t g_nvn_real;

static void *nvn_proc(const char *name)
{
    void *fn = o2n_nvn_lookup(name);
    if (fn) {
        __atomic_add_fetch(&g_nvn_real, 1, __ATOMIC_RELAXED);
        return fn;
    }
    if (o2n_strcmp(name, "nvnDeviceGetProcAddress") == 0) {
        return (void *)(uintptr_t)&hk_nvn_get_proc_address;
    }
    size_t len = o2n_strlen(name);
    if (len == 0 || len >= NVN_NAME_MAX) {
        O2N_ERR("NVN: refusing a function name of %u bytes", (unsigned)len);
        return NULL;
    }
    lock(&g_nvn_lock);
    uint32_t i;
    for (i = 0; i < g_nvn_count; i++) {
        if (o2n_strcmp(g_nvn_names[i], name) == 0) {
            break;
        }
    }
    if (i == g_nvn_count) {
        if (g_nvn_count == O2N_NVN_STUBS) {
            unlock(&g_nvn_lock);
            if (!g_nvn_full_logged) {
                g_nvn_full_logged = true;
                O2N_ERR("NVN: more than %u function names; %s gets NULL", O2N_NVN_STUBS, name);
            }
            return NULL;
        }
        o2n_strlcpy(g_nvn_names[i], name, NVN_NAME_MAX);
        g_nvn_count++;
        O2N_DEBUG("NVN: %s -> stub %u", name, i);
    }
    unlock(&g_nvn_lock);
    return (void *)(uintptr_t)(o2n_nvn_missing_stubs + i * O2N_NVN_STUB_BYTES);
}

static void *hk_nvn_get_proc_address(const void *device, const char *name)
{
    (void)device;
    return name ? nvn_proc(name) : NULL;
}

/* nvnBootstrapLoader(const char*): the game's way into NVN. */
static void *hk_nvn_bootstrap_loader(const char *name)
{
    FIRST_CALL(H_NVN_BOOTSTRAP);
    O2N_INFO("nvnBootstrapLoader(\"%.63s\")", name ? name : "(null)");
    show_hook_colour("nvnBootstrapLoader");
    if (!name) {
        return NULL;
    }
    if (o2n_strcmp(name, "nvnDeviceGetProcAddress") == 0) {
        return (void *)(uintptr_t)&hk_nvn_get_proc_address;
    }
    return o2n_strncmp(name, "nvn", 3) == 0 ? nvn_proc(name) : NULL;
}

void o2n_nvn_missing(uint32_t idx, uint64_t lr, uint64_t fp) __attribute__((noreturn));
void o2n_nvn_missing(uint32_t idx, uint64_t lr, uint64_t fp)
{
    const char *name = idx < __atomic_load_n(&g_nvn_count, __ATOMIC_ACQUIRE) ? g_nvn_names[idx]
                                                                             : "?";
    char where[48];
    o2n_gate_describe(lr, where, sizeof(where));
    O2N_ERR("NVN: the game called %s, which is not implemented yet (it looked up %u NVN "
            "functions the runtime does not have, and got %u implemented ones); called from %s",
            name, g_nvn_count, __atomic_load_n(&g_nvn_real, __ATOMIC_RELAXED), where);
    o2n_gate_log_backtrace(O2N_LOG_ERROR, fp);
    /* The looked-up names, in lookup order: the NVN surface this game uses. */
    char line[160];
    size_t len = 0;
    uint32_t n = __atomic_load_n(&g_nvn_count, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < n; i++) {
        size_t w = o2n_strlen(g_nvn_names[i]);
        if (len && len + 1 + w >= sizeof(line)) {
            O2N_INFO("NVN looked up:%s", line);
            len = 0;
        }
        len += (size_t)o2n_snprintf(line + len, sizeof(line) - len, " %s", g_nvn_names[i]);
    }
    if (len) {
        O2N_INFO("NVN looked up:%s", line);
    }
    o2n_gate_stop_what(O2N_STOP_UNIMPLEMENTED, 2, idx, lr, name);
    o2n_gate_park();
}

/* --- nn::vi ---------------------------------------------------------------- */

/* Handles the game holds. Opaque to it; only these hooks look inside. */
typedef struct {
    uint32_t magic;
} Handle_;

static Handle_ g_display = {0x4F32444Fu};
static Handle_ g_layer = {0x4F32434Cu};
static uint32_t g_vi_users, g_display_opens;
static bool g_layer_taken;

static void hk_vi_initialize(void)
{
    FIRST_CALL(H_VI_INITIALIZE);
    uint32_t n = __atomic_add_fetch(&g_vi_users, 1, __ATOMIC_RELAXED);
    O2N_INFO("nn::vi::Initialize (users %u): the vi session is open since boot", n);
}

static void hk_vi_finalize(void)
{
    FIRST_CALL(H_VI_FINALIZE);
    uint32_t n = g_vi_users ? __atomic_sub_fetch(&g_vi_users, 1, __ATOMIC_RELAXED) : 0;
    O2N_INFO("nn::vi::Finalize (users %u)", n);
}

static uint32_t hk_vi_open_default_display(void **out)
{
    FIRST_CALL(H_VI_OPEN_DEFAULT_DISPLAY);
    if (!out) {
        return RC_BAD_INPUT;
    }
    if (!g_o2n_gfx.ready) {
        O2N_ERR("nn::vi::OpenDefaultDisplay: graphics did not start at boot");
        return RC_NOT_INITIALIZED;
    }
    __atomic_add_fetch(&g_display_opens, 1, __ATOMIC_RELAXED);
    *out = &g_display;
    O2N_INFO("nn::vi::OpenDefaultDisplay: the application's Switch 1 display");
    return 0;
}

/* nn::vi::QueryDisplayBufferMaxResolution(BufferMaxResolution *, const
   Display *). The SDK answers only for its own default display and returns
   0x272 for any other, so with the runtime's display a game never learned
   the largest buffer the screen takes. The answer is the picture the
   runtime presents: 1280x720, or 1920x1080 docked with docked_output =
   1080. The values (0 for 1280x720, 1 for 1920x1080; 2 and 3 for
   2560x1440 and 3840x2160) are those one title's frame size code compares
   against; it caps its frame size to the answer. Unverified against the
   SDK's documentation. */
static uint32_t hk_vi_buffer_max(uint32_t *out, const void *display)
{
    FIRST_CALL(H_VI_BUFFER_MAX);
    if (!out) {
        return RC_BAD_INPUT;
    }
    if (display != &g_display) {
        return 0x272; /* the SDK's answer for a display that is not its default one */
    }
    bool big = o2n_ipc_operation_mode() == 1 && g_o2n_gfx.docked_output == 1080;
    uint32_t v = big ? 1 : 0;
    static uint32_t last = ~0u;
    if (__atomic_exchange_n(&last, v, __ATOMIC_RELAXED) != v) {
        O2N_INFO("nn::vi::QueryDisplayBufferMaxResolution: %s (the picture the runtime "
                 "presents)",
                 big ? "1920x1080" : "1280x720");
    }
    *out = v;
    return 0;
}

static void hk_vi_close_display(void *display)
{
    FIRST_CALL(H_VI_CLOSE_DISPLAY);
    if (display != &g_display || !g_display_opens) {
        O2N_ERR("nn::vi::CloseDisplay(0x%lx): not an open display",
                (unsigned long)(uintptr_t)display);
        return;
    }
    __atomic_sub_fetch(&g_display_opens, 1, __ATOMIC_RELAXED);
    O2N_INFO("nn::vi::CloseDisplay");
}

static uint32_t create_layer(void **out, void *display)
{
    if (!out || display != &g_display) {
        return RC_BAD_INPUT;
    }
    if (!g_o2n_gfx.ready) {
        return RC_NOT_INITIALIZED;
    }
    bool expected = false;
    if (!__atomic_compare_exchange_n(&g_layer_taken, &expected, true, false, __ATOMIC_ACQ_REL,
                                     __ATOMIC_ACQUIRE)) {
        O2N_ERR("nn::vi::CreateLayer: a second layer; the runtime has one (the application's)");
        return RC_ONE_LAYER;
    }
    uint32_t rc = open_layer("nn::vi::CreateLayer");
    if (rc) {
        __atomic_store_n(&g_layer_taken, false, __ATOMIC_RELEASE);
        return rc;
    }
    O2N_INFO("nn::vi::CreateLayer: the application's Switch 1 layer");
    show_hook_colour("nn::vi::CreateLayer");
    *out = &g_layer;
    return 0;
}

static uint32_t hk_vi_create_layer(void **out, void *display)
{
    FIRST_CALL(H_VI_CREATE_LAYER);
    return create_layer(out, display);
}

/* nn::vi::CreateLayer(Layer**, Display*, int, int): the same with the size
   the game wants its layer to be (Mewgenics' SDL calls this one). The layer
   is the runtime's, presented at the screen's size, and the game's window
   textures set what it draws, so the size is only logged. Unhooked, the
   SDK's own code got the runtime's display and the game found no window. */
static uint32_t hk_vi_create_layer_size(void **out, void *display, int32_t w, int32_t h)
{
    FIRST_CALL(H_VI_CREATE_LAYER_SIZE);
    O2N_INFO("nn::vi::CreateLayer: asked for %dx%d", w, h);
    return create_layer(out, display);
}

static void hk_vi_destroy_layer(void *layer)
{
    FIRST_CALL(H_VI_DESTROY_LAYER);
    if (layer != &g_layer) {
        O2N_ERR("nn::vi::DestroyLayer(0x%lx): not a layer", (unsigned long)(uintptr_t)layer);
        return;
    }
    __atomic_store_n(&g_layer_taken, false, __ATOMIC_RELEASE);
    O2N_INFO("nn::vi::DestroyLayer");
}

/* nn::vi::GetNativeWindow(void**, Layer*): the window handle the game passes
   to NVN's window builder. It is the runtime's NWindow. */
static uint32_t hk_vi_get_native_window(void **out, void *layer)
{
    FIRST_CALL(H_VI_GET_NATIVE_WINDOW);
    if (!out || layer != &g_layer || !g_layer_taken) {
        return RC_BAD_INPUT;
    }
    *out = g_o2n_gfx.window;
    O2N_INFO("nn::vi::GetNativeWindow: 0x%lx", (unsigned long)(uintptr_t)g_o2n_gfx.window);
    return 0;
}

/* The game declares that it can use variable refresh rate. The Switch 1 has
   no VRR, so there is nothing to set; the game does not read a result. */
static void hk_vi_set_vrr(void *display, bool enable)
{
    (void)display;
    if (first_call(H_VI_SET_VRR)) {
        O2N_INFO("nn::vi::SetDisplayVrrCapability(%d): no Switch 1 counterpart (no VRR); "
                 "ignored",
                 enable);
    }
}

/* nn::vi::SetLayerExtendedSwapInterval(Layer *, int, int): the Switch 2's
   present rate of a layer. One title's engine calls it from its frame start
   when the frame rate its scripts ask for (CGameEngine::SetFrameRate)
   changes, with 1 and the new rate (30 in its 30 fps graphics mode).
   Unhooked, the game's own SDK code would use the runtime's layer as an SDK
   layer. The runtime paces presents itself (fps_limit), so the call only
   logs its values (the first 8) and succeeds. */
static uint32_t hk_vi_swap_ext(void *layer, int32_t a, int32_t b)
{
    static uint32_t told;
    if (__atomic_fetch_add(&told, 1, __ATOMIC_RELAXED) < 8) {
        O2N_INFO("nn::vi::SetLayerExtendedSwapInterval(%s, %d, %d): the runtime paces "
                 "presents (fps_limit); logged only",
                 layer == (void *)&g_layer ? "the game's layer" : "another layer", a, b);
    }
    return 0;
}

/* HDR luminance metadata for the next frame. The Switch 1 has no HDR output,
   so there is nothing to set; the game does not read a result. */
static void hk_vi_hdr_extended(void *layer, uint16_t a, uint16_t b)
{
    (void)layer;
    if (first_call(H_VI_HDR_EXTENDED)) {
        O2N_INFO("nn::vi::SetLayerNextHdrExtendedContentLuminanceRangeMetadata(%u, %u): no "
                 "Switch 1 counterpart (no HDR); ignored",
                 a, b);
    }
}

static void hk_vi_hdr_standard(void *layer, uint16_t a, uint16_t b)
{
    (void)layer;
    if (first_call(H_VI_HDR_STANDARD)) {
        O2N_INFO("nn::vi::SetLayerNextHdrStandardContentLuminanceRangeMetadata(%u, %u): no "
                 "Switch 1 counterpart (no HDR); ignored",
                 a, b);
    }
}

/* --- not implemented ------------------------------------------------------- */

void o2n_hook_missing(uint32_t idx, uint64_t lr, uint64_t fp) __attribute__((noreturn));
void o2n_hook_missing(uint32_t idx, uint64_t lr, uint64_t fp)
{
    const char *name = idx < g_o2n_gfx_hook_count ? g_o2n_gfx_hooks[idx].name : "?";
    char where[48];
    o2n_gate_describe(lr, where, sizeof(where));
    O2N_ERR("%s is not implemented (the SDK's version needs the Switch 2 graphics "
            "supervisor); called from %s",
            name, where);
    o2n_gate_log_backtrace(O2N_LOG_ERROR, fp);
    o2n_gate_stop_what(O2N_STOP_UNIMPLEMENTED, 1, idx, lr, name);
    o2n_gate_park();
}

/* --- the hook table -------------------------------------------------------- */

#define FN(f) ((uint64_t)(uintptr_t)&(f))
#define MISSING FN(o2n_hook_missing_entry)

const O2nHookDef g_o2n_gfx_hooks[] = {
    [H_INIT_GRAPHICS] = {"_ZN2nv18InitializeGraphicsEPvm", FN(hk_initialize_graphics)},
    [H_SET_ALLOCATOR] = {"_ZN2nv20SetGraphicsAllocatorEPFPvmmS0_EPFvS0_S0_EPFS0_S0_mS0_ES0_",
                         FN(hk_set_graphics_allocator)},
    [H_NVN_BOOTSTRAP] = {"nvnBootstrapLoader", FN(hk_nvn_bootstrap_loader)},
    [H_VI_INITIALIZE] = {"_ZN2nn2vi10InitializeEv", FN(hk_vi_initialize)},
    [H_VI_FINALIZE] = {"_ZN2nn2vi8FinalizeEv", FN(hk_vi_finalize)},
    [H_VI_OPEN_DEFAULT_DISPLAY] = {"_ZN2nn2vi18OpenDefaultDisplayEPPNS0_7DisplayE",
                                   FN(hk_vi_open_default_display)},
    [H_VI_CLOSE_DISPLAY] = {"_ZN2nn2vi12CloseDisplayEPNS0_7DisplayE", FN(hk_vi_close_display)},
    [H_VI_CREATE_LAYER] = {"_ZN2nn2vi11CreateLayerEPPNS0_5LayerEPNS0_7DisplayE",
                           FN(hk_vi_create_layer)},
    [H_VI_DESTROY_LAYER] = {"_ZN2nn2vi12DestroyLayerEPNS0_5LayerE", FN(hk_vi_destroy_layer)},
    [H_VI_GET_NATIVE_WINDOW] = {"_ZN2nn2vi15GetNativeWindowEPPvPNS0_5LayerE",
                                FN(hk_vi_get_native_window)},
    [H_VI_SET_VRR] = {"_ZN2nn2vi23SetDisplayVrrCapabilityEPNS0_7DisplayEb", FN(hk_vi_set_vrr)},
    [H_VI_HDR_EXTENDED] = {"_ZN2nn2vi52SetLayerNextHdrExtendedContentLuminanceRangeMetadataEP"
                           "NS0_5LayerEtt",
                           FN(hk_vi_hdr_extended)},
    [H_VI_HDR_STANDARD] = {"_ZN2nn2vi52SetLayerNextHdrStandardContentLuminanceRangeMetadataEP"
                           "NS0_5LayerEtt",
                           FN(hk_vi_hdr_standard)},
    [H_NV_INIT_CHECK] = {"_ZN2nv9InitCheckEv", FN(hk_nv_init_check)},
    [H_VI_BUFFER_MAX] = {"_ZN2nn2vi31QueryDisplayBufferMaxResolutionEPNS0_19BufferMaxResolutionEP"
                         "KNS0_7DisplayE",
                         FN(hk_vi_buffer_max)},
    [H_VI_SWAP_EXT] = {"_ZN2nn2vi28SetLayerExtendedSwapIntervalEPNS0_5LayerEii",
                       FN(hk_vi_swap_ext)},
    [H_VI_CREATE_LAYER_SIZE] = {"_ZN2nn2vi11CreateLayerEPPNS0_5LayerEPNS0_7DisplayEii",
                                FN(hk_vi_create_layer_size)},

    /* Switch 2 SDK features with no Switch 1 service (s2only.c): no GameShare
       guest, no Joy-Con 2 mouse sensor. Unhooked, their SDK code waits forever
       in sm for a service that is never registered, or sends hid commands
       the Switch 1 lacks. Opening a matchmaking session ends with no guest;
       the calls that need an open session (and the connection event, which
       needs an SDK SystemEvent) stop the game and name themselves. */
    {"_ZN2nn10streamplay21GetRequiredMemorySizeENS0_14StreamPlayTypeENS0_13StreamingModeEi",
     FN(o2n_s2_stpl_memory_size)},
    {"_ZN2nn10streamplay10InitializeENS0_14StreamPlayTypeENS0_13StreamingModeEPvm",
     FN(o2n_s2_stpl_initialize)},
    {"_ZN2nn10streamplay8FinalizeEv", FN(o2n_s2_stpl_finalize)},
    {"_ZN2nn10streamplay24CreateIndividualDisplaysEi", FN(o2n_s2_stpl_create_displays)},
    {"_ZN2nn10streamplay21GetNativeWindowHandleENS0_7GuestIdE", FN(o2n_s2_stpl_native_window)},
    {"_ZN2nn10streamplay18GetConnectionStateEPNS0_15ConnectionStateE",
     FN(o2n_s2_stpl_connection_state)},
    {"_ZN2nn10streamplay29SetSupportedGuestNpadStyleSetENS_4util10BitFlagSetILi32ENS_3hid12"
     "NpadStyleTagEEE",
     FN(o2n_s2_stpl_set_styles)},
    {"_ZN2nn10streamplay23SetGuestNpadJoyHoldTypeENS_3hid15NpadJoyHoldTypeE",
     FN(o2n_s2_stpl_set_hold)},
    {"_ZN2nn10streamplay25SetSupportedHidFeatureSetENS_4util10BitFlagSetILi32ENS0_13"
     "HidFeatureTagEEE",
     FN(o2n_s2_stpl_set_features)},
    {"_ZN2nn10streamplay19GetGuestPadStyleSetERKNS0_10GuestPadIdE", FN(o2n_s2_stpl_pad_styles)},
    {"_ZN2nn10streamplay17GetGuestPadStatesEPNS0_13GuestPadStateINS_3hid16NpadFullKeyStateEEEiRKN"
     "S0_10GuestPadIdE",
     FN(o2n_s2_stpl_pad_states)},
    {"_ZN2nn10streamplay17GetGuestPadStatesEPNS0_13GuestPadStateINS_3hid17NpadHandheldStateEEEiRK"
     "NS0_10GuestPadIdE",
     FN(o2n_s2_stpl_pad_states)},
    {"_ZN2nn10streamplay31OpenSessionWithMatchmakeSupportEPNS0_11SessionInfoERKNS0_15Matchmake"
     "ConfigE",
     FN(o2n_s2_stpl_open_matchmake)},
    {"_ZN2nn10streamplay12CloseSessionEv", FN(o2n_s2_stpl_close_session)},
    {"_ZN2nn10streamplay14StartStreamingEv", MISSING},
    {"_ZN2nn10streamplay13GetGuestNsaIdEPNS_7account23NetworkServiceAccountIdENS0_7GuestIdE",
     MISSING},
    {"_ZN2nn10streamplay16GetGuestNicknameEPNS_7account8NicknameENS0_7GuestIdE", MISSING},
    {"_ZN2nn10streamplay21WriteGuestAudioStreamENS0_7GuestIdEPKvi", MISSING},
    {"_ZN2nn10streamplay30GetConnectionStateChangedEventEv", MISSING},
    {"_ZN2nn3hid14InitializeJcmsEPvm", FN(o2n_s2_jcms_initialize)},
    {"_ZN2nn3hid12FinalizeJcmsEv", FN(o2n_s2_jcms_finalize)},
    {"_ZN2nn3hid13GetJcmsHandleERKjRKNS0_8JcmsTypeE", FN(o2n_s2_jcms_handle)},
    {"_ZN2nn3hid9StartJcmsERKNS0_10JcmsHandleE", FN(o2n_s2_jcms_start)},
    {"_ZN2nn3hid12GetJcmsStateEPNS0_9JcmsStateERKNS0_10JcmsHandleE", FN(o2n_s2_jcms_state)},
    {"_ZN2nn3hid16InitializeNmouseEPvmii", FN(o2n_s2_nmouse_initialize)},
    {"_ZN2nn3hid14FinalizeNmouseEv", FN(o2n_s2_nmouse_finalize)},
    {"_ZN2nn3hid26SetMergedNmouseSourceTypesENS_4util10BitFlagSetILi32ENS0_10NmouseTypeEEE",
     FN(o2n_s2_nmouse_sources)},
    {"_ZN2nn3hid21GetMergedNmouseHandleEPNS0_12NmouseHandleE", FN(o2n_s2_nmouse_merged)},
    {"_ZN2nn3hid28GetStandardMouseNmouseHandleEPNS0_12NmouseHandleE",
     FN(o2n_s2_nmouse_standard)},
    {"_ZN2nn3hid24SetNmousePointerPositionENS0_12NmouseHandleEii", FN(o2n_s2_nmouse_position)},
    {"_ZN2nn3hid16GetNmouseHandlesEPNS0_12NmouseHandleEij", FN(o2n_s2_nmouse_handles)},
    {"_ZN2nn3hid16GetNmouseTypeSetEPNS_4util10BitFlagSetILi32ENS0_10NmouseTypeEEENS0_12"
     "NmouseHandleE",
     FN(o2n_s2_nmouse_types)},
    {"_ZN2nn3hid15GetNmouseStatesEPiPNS0_11NmouseStateEiNS0_12NmouseHandleE",
     FN(o2n_s2_nmouse_states)},
    {"_ZN2nn3hid32SetNmouseButtonConfigJoyLeftJcmsERKNS0_29NmouseButtonConfigJoyLeftJcmsE",
     FN(o2n_s2_nmouse_config)},
    {"_ZN2nn3hid33SetNmouseButtonConfigJoyRightJcmsERKNS0_30NmouseButtonConfigJoyRightJcmsE",
     FN(o2n_s2_nmouse_config)},
    {"_ZN2nn3hid34SetNmouseButtonConfigStandardMouseERKNS0_31NmouseButtonConfigStandardMouseE",
     FN(o2n_s2_nmouse_config)},
    /* Sends Switch 2 IGeneralService command 101, which Switch 1 nifm lacks
       (s2only.c); GetCurrentProxySetting calls it. */
    {"_ZN2nn4nifm24GetCurrentNetworkProfileEPNS0_20NetworkProfileDataV2E",
     FN(o2n_s2_nifm_current_profile)},

    /* SDK exports that a game module imports and whose SDK code reaches
       nn::gsv::GetUserSession (the Switch 2 graphics supervisor), found with a
       static call graph of the SDK. Indirect calls are not in that graph, so
       the list may be incomplete. Calling one stops the game and names it.
       The decoder's entries step aside when the runtime's nn::codec decoder
       is installed (vdec.c; boot.c). */
    {"_ZN2nn5codec5video10InitializeEv", MISSING},
    {"_ZN2nn5codec5video8FinalizeEv", MISSING},
    {"_ZN2nn5codec31CalculateDecoderImagePoolBufferEPmS1_RKNS0_27VideoDecoderImagePreferenceEj",
     MISSING},
    {"_ZN2nn5codec31CalculateEncoderImagePoolBufferEPmS1_RKNS0_27VideoEncoderImagePreferenceEj",
     MISSING},
    {"_ZN2nn5codec24FinalizeDecoderImagePoolEPNS0_25VideoDecoderImagePoolTypeE", MISSING},
    {"_ZN2nn5codec24FinalizeEncoderImagePoolEPNS0_25VideoEncoderImagePoolTypeE", MISSING},
    {"_ZN2nn5codec26InitializeDecoderImagePoolEPNS0_25VideoDecoderImagePoolTypeEPvmRKNS0_"
     "27VideoDecoderImagePreferenceEjNS0_9CodecModeE",
     MISSING},
    {"_ZN2nn5codec26InitializeEncoderImagePoolEPNS0_25VideoEncoderImagePoolTypeEPvmRKNS0_"
     "27VideoEncoderImagePreferenceEj",
     MISSING},
    {"_ZN2nn5codec26ReadDecoderOutputImageNv12EPKNS0_25VideoDecoderImagePoolTypeEjttttPvmmS4_mm",
     MISSING},
    {"_ZN2nn5codec26ReadDecoderOutputImageRgbaEPKNS0_25VideoDecoderImagePoolTypeEjttttPvmm",
     MISSING},
    {"_ZN2nn5codec26WriteEncoderInputImageNv12EPKNS0_25VideoEncoderImagePoolTypeEjPKvmmS5_mmtttt",
     MISSING},
    {"_Z24nvnNativeImageInitializeP14NVNnativeImagePK21NVNnativeImageBuilder", MISSING},
    {"_Z22nvnNativeImageFinalizeP14NVNnativeImage", MISSING},
    {"_Z35nvnTextureInitializeFromNativeImageP10NVNtextureP14NVNnativeImage", MISSING},
};

const uint32_t g_o2n_gfx_hook_count = O2N_ARRAY_SIZE(g_o2n_gfx_hooks);

_Static_assert(H_IMPLEMENTED <= 64, "first-call bits are a uint64_t");
