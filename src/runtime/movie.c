#include <stddef.h>
#include <switch/types.h>
#include <switch/arm/counter.h>
#include <switch/kernel/svc.h>
#include <switch/result.h>

#include "movie_priv.h"
#include "o2n/arena.h"
#include "o2n/commit.h"
#include "o2n/gfx.h"
#include "o2n/log.h"
#include "o2n/util.h"
#include "o2n/yuv.h"

#include <string.h>

/*
 * movie::Decoder on the game's threads (see include/o2n/movie.h and
 * movie_priv.h). The protocol bookkeeping is o2n_mv_* (src/common/
 * movie_core.c); this file adds the SDK calls, the locks and the events.
 *
 * Events: nn::os::SignalEvent is game code and needs a thread the SDK
 * knows, so every deferred event is raised by the notifier, a thread made
 * with nn::os::CreateThread at the first decoder. Events wait in one queue
 * (O2nMvDefer) with their due time: "input available" about 2 ms after Start
 * (the SDK raises it from its codec thread; raised inside Start, it can
 * reach a client whose wait holders are not linked yet), and each result of
 * the worker at once. Stop and the destructor drop a decoder's
 * events and wait until the notifier is not signalling for it, so none is
 * raised after Stop.
 */

O2nMovieState g_o2n_movie;

typedef void (*FnSignal)(void *ev);
typedef void (*FnSetData)(void *buf, void *data, size_t cap);
typedef void (*FnSetRange)(void *buf, int off, int size);
typedef void *(*FnData)(const void *buf);
typedef size_t (*FnCap)(const void *buf);
typedef void *(*FnSync)(const void *buf);
typedef void (*FnSetI32)(void *md, const char *k, int v);
typedef void (*FnSetRect)(void *md, const char *k, int l, int t, int r, int b);
typedef bool (*FnFindI32)(const void *md, const char *k, int *v);
typedef uint32_t (*FnCreate)(void *tt, void (*fn)(void *), void *arg, void *stack, size_t size,
                             int prio);
typedef void (*FnStart)(void *tt);
typedef void (*FnSetName)(void *tt, const char *name);

#define SDK(t, f) ((t)(uintptr_t)g_o2n_movie.sdk.f)

#define DEFER_INPUT_NS 2000000ull /* "input available" after Start */
#define NOTIFIER_PRIO 10          /* nn::os priority (16 is the default) */
#define PACE_PICS 300

/* --- small helpers ---------------------------------------------------------- */

uint64_t o2n_movie_now(void)
{
    return armTicksToNs(armGetSystemTick());
}

/* Every block of [p, p + n) readable (the aliased heap splits chunks into
   blocks of their own). */
static bool readable(const void *p, size_t n)
{
    uint64_t a = (uint64_t)(uintptr_t)p, end = a + n;
    if (!p) {
        return false;
    }
    /* Inside the lazy heap a read is always safe: the exception entry maps
       the chunk, or brings it back (compressed, or on probation), as for
       the game's own reads. */
    if (n && o2n_commit_inside(&g_o2n_commit, a) && o2n_commit_inside(&g_o2n_commit, end - 1)) {
        return true;
    }
    do {
        MemoryInfo mi;
        u32 pi;
        if (R_FAILED(svcQueryMemory(&mi, &pi, a)) || !(mi.perm & Perm_R) ||
            mi.type == MemType_Unmapped || mi.addr + mi.size <= a) {
            return false;
        }
        a = mi.addr + mi.size;
    } while (a < end);
    return true;
}

static uint32_t dec_index(const O2nMovieDec *d)
{
    return (uint32_t)(d - g_o2n_movie.dec);
}

static O2nMovieDec *dec_of(void **self)
{
    O2nMovieDec *d = self ? (O2nMovieDec *)self[1] : NULL;
    if (d < g_o2n_movie.dec || d >= g_o2n_movie.dec + MV_MAX_DEC || !d->key) {
        return NULL;
    }
    return d;
}

/* The first 12 calls of each kind, then every power of two (nxnative's
   trace): enough to see the protocol without flooding the log. */
static bool trace(O2nMovieDec *d, unsigned kind)
{
    uint32_t n = __atomic_add_fetch(&d->ncall[kind], 1, __ATOMIC_RELAXED);
    return n <= 12 || !(n & (n - 1));
}

static bool once(O2nMovieDec *d, uint32_t bit)
{
    return !(__atomic_fetch_or(&d->once, bit, __ATOMIC_RELAXED) & bit);
}

enum {
    C_CONFIGURE,
    C_EVENTS,
    C_START,
    C_STOP,
    C_RESET,
    C_FLUSH,
    C_ACQ_IN,
    C_SEND,
    C_ACQ_OUT,
    C_OUT_FMT,
    C_BUF_FMT,
    C_OUT_SIZE,
    C_GET_OUT,
    C_RELEASE,
};

/* --- events -------------------------------------------------------------------- */

static O2nSpin g_dq_lk = O2N_SPIN_INIT;
static O2nMvDefer g_dq;
static uint32_t g_dq_seq;
static O2nMovieDec *g_sig_dec; /* the decoder the notifier is signalling */

/* The notifier's thread: its ThreadType (0x1c0 bytes in this SDK) and its
   stack. nn::os::CreateThread maps the stack into the stack region
   (svcMapMemory), which makes these pages inaccessible meanwhile: whole
   pages that nothing else uses, in the runtime's .bss (CodeData, which the
   kernel lets a process alias). */
static uint8_t g_nt_thread[0x400] __attribute__((aligned(16)));
static uint8_t g_nt_stack[0x10000] __attribute__((aligned(0x1000)));
static uint32_t g_nt_state; /* 0 none, 1 being made, 2 running, 3 failed */

static const char *const k_ev_name[4] = {"input", "output", "format", "error"};

/* Signals event i of d. The SDK reads the client's DecoderEvents entry at
   signal time (a client may fill its struct after registering it); an entry
   that is not an event (any more) falls back to the one at registration. */
static void deliver(O2nMovieDec *d, int32_t i)
{
    void *p = NULL;
    if (d->evc && readable(&d->evc[i], sizeof(void *))) {
        p = d->evc[i];
    }
    void *live = p;
    if (!p || ((uintptr_t)p & 7) || !readable(p, 8)) {
        p = d->ev[i];
    }
    if (p) {
        SDK(FnSignal, signal_event)(p);
    } else if (live && once(d, 1u << (8 + i))) {
        O2N_ERR("movie: decoder %u: %s event not raised: the client's entry %p is not an event",
                dec_index(d), k_ev_name[i], live);
    }
}

void o2n_movie_post(O2nMovieDec *d, int32_t ev, uint64_t due)
{
    o2n_spin_lock(&g_dq_lk);
    bool ok = o2n_mv_defer_add(&g_dq, d->key, ev, due);
    g_dq_seq++;
    o2n_spin_unlock(&g_dq_lk);
    if (!ok && once(d, 1u << 12)) {
        O2N_ERR("movie: decoder %u: deferred event queue full, a %s event dropped",
                dec_index(d), k_ev_name[ev & 3]);
    }
    svcSignalToAddress(&g_dq_seq, SignalType_Signal, 0, -1);
}

static void notifier_main(void *arg)
{
    (void)arg;
    O2N_INFO("movie: event notifier running");
    for (;;) {
        o2n_spin_lock(&g_dq_lk);
        uint64_t now = o2n_movie_now(), next = 0;
        uint32_t key;
        int32_t ev;
        if (o2n_mv_defer_next(&g_dq, now, &key, &ev, &next)) {
            uint32_t k = (key & 0xff) - 1;
            O2nMovieDec *d = k < MV_MAX_DEC ? &g_o2n_movie.dec[k] : NULL;
            /* Stop clears started under g_dq_lk: checked here, nothing is
               raised after it. */
            bool go = d && d->key == key && d->c.started;
            if (go) {
                __atomic_store_n(&g_sig_dec, d, __ATOMIC_RELEASE);
            }
            o2n_spin_unlock(&g_dq_lk);
            if (go) {
                deliver(d, ev);
                __atomic_store_n(&g_sig_dec, NULL, __ATOMIC_RELEASE);
            }
            continue;
        }
        uint32_t seq = g_dq_seq;
        o2n_spin_unlock(&g_dq_lk);
        int64_t timeout = next ? (int64_t)(next - now) : -1;
        svcWaitForAddress(&g_dq_seq, ArbitrationType_WaitIfEqual, (s32)seq, timeout);
    }
}

static bool notifier_up(void)
{
    uint32_t st = __atomic_load_n(&g_nt_state, __ATOMIC_ACQUIRE);
    if (st == 0) {
        uint32_t zero = 0;
        if (__atomic_compare_exchange_n(&g_nt_state, &zero, 1, false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) {
            uint32_t rc = SDK(FnCreate, create_thread)(g_nt_thread, notifier_main, NULL,
                                                        g_nt_stack, sizeof(g_nt_stack),
                                                        NOTIFIER_PRIO);
            if (rc == 0) {
                if (g_o2n_movie.sdk.set_thread_name) {
                    SDK(FnSetName, set_thread_name)(g_nt_thread, "o2n.MovieEvents");
                }
                SDK(FnStart, start_thread)(g_nt_thread);
                O2N_INFO("movie: event notifier thread made (nn::os priority %d)",
                         NOTIFIER_PRIO);
            } else {
                O2N_ERR("movie: nn::os::CreateThread for the event notifier: 0x%x; movies "
                        "cannot play",
                        rc);
            }
            __atomic_store_n(&g_nt_state, rc == 0 ? 2 : 3, __ATOMIC_RELEASE);
        }
    }
    while ((st = __atomic_load_n(&g_nt_state, __ATOMIC_ACQUIRE)) == 1) {
        svcSleepThread(100000);
    }
    return st == 2;
}

/* No event of d after this returns (Stop, destructor). */
static void events_off(O2nMovieDec *d)
{
    o2n_spin_lock(&g_dq_lk);
    o2n_spin_lock(&d->lk);
    d->c.started = false;
    o2n_spin_unlock(&d->lk);
    o2n_mv_defer_drop(&g_dq, d->key);
    o2n_spin_unlock(&g_dq_lk);
    while (__atomic_load_n(&g_sig_dec, __ATOMIC_ACQUIRE) == d) {
        svcSleepThread(100000);
    }
}

static void events_drop(O2nMovieDec *d)
{
    o2n_spin_lock(&g_dq_lk);
    o2n_mv_defer_drop(&g_dq, d->key);
    o2n_spin_unlock(&g_dq_lk);
}

/* --- the worker ------------------------------------------------------------------ */

void o2n_movie_wake_worker(void)
{
    __atomic_add_fetch(&g_o2n_movie.work, 1, __ATOMIC_RELEASE);
    svcSignalToAddress(&g_o2n_movie.work, SignalType_Signal, 0, -1);
}

/* Hands a reset to the worker and waits for it: the worker does it between
   packets, so the queues are never cleared under a decode. */
static void request(O2nMovieDec *d, uint32_t req)
{
    o2n_spin_lock(&d->rq);
    __atomic_store_n(&d->req, req, __ATOMIC_RELEASE);
    o2n_movie_wake_worker();
    for (unsigned s = 1; __atomic_load_n(&d->req, __ATOMIC_ACQUIRE); s++) {
        Result rc = svcWaitForAddress(&d->req, ArbitrationType_WaitIfEqual, (s32)req,
                                      1000000000ll);
        if (R_FAILED(rc) && __atomic_load_n(&d->req, __ATOMIC_ACQUIRE) && s <= 5) {
            O2N_ERR("movie: decoder %u: the worker has not done request %u after %u s",
                    dec_index(d), req, s);
        }
    }
    o2n_spin_unlock(&d->rq);
}

/* --- constructor and destructor -------------------------------------------------- */

static void hk_ctor(void **self, int type, int fmt, int mode, int prio)
{
    self[0] = (void *)(uintptr_t)(g_o2n_movie.sdk.vtable + 0x10);
    self[1] = NULL;
    static const char *const k_type[] = {"?", "H.264", "VP8", "VP9", "AAC", "Vorbis"};
    const char *tn = type >= 0 && type <= 5 ? k_type[type] : "?";
    bool video = type == MV_TYPE_VP8 || type == MV_TYPE_VP9;
    bool ok_fmt = fmt == MV_FMT_NV12 || (fmt == MV_FMT_ABGR && mode == MV_MODE_TEX);
    if (!video || !ok_fmt) {
        O2N_ERR("movie: decoder %p: type %d (%s), output format %d, mode %d is not implemented "
                "(VP8 / VP9 to NV12, or to RGBA in texture mode, are); every method fails",
                (void *)self, type, tn, fmt, mode);
        return;
    }
    if (!__atomic_load_n(&g_o2n_movie.worker_up, __ATOMIC_ACQUIRE)) {
        O2N_ERR("movie: decoder %p: the decoder's worker did not start at boot; every method "
                "fails",
                (void *)self);
        return;
    }
    if (!notifier_up()) {
        return;
    }
    /* An entry is free when its key is 0 and the worker freed its buffers.
       Claiming it clears everything past lk / key / gen; the notifier and
       the worker skip it until the constructor's inputs are in place
       (o2n_mv_init leaves started false and no packet queued). */
    O2nMovieDec *d = NULL;
    for (uint32_t i = 0; i < MV_MAX_DEC && !d; i++) {
        O2nMovieDec *e = &g_o2n_movie.dec[i];
        o2n_spin_lock(&e->lk);
        if (!e->key && !e->in[0]) {
            size_t o = offsetof(O2nMovieDec, self);
            memset((uint8_t *)e + o, 0, sizeof(*e) - o);
            e->gen = (e->gen + 1) & 0xffffff;
            e->key = (i + 1) | (e->gen << 8);
            o2n_mv_init(&e->c, MV_INCAP, O2N_MV_NOUT);
            d = e;
        }
        o2n_spin_unlock(&e->lk);
    }
    if (!d) {
        O2N_ERR("movie: decoder %p: more than %u decoders at once; every method fails",
                (void *)self, MV_MAX_DEC);
        return;
    }
    for (int i = 0; i < O2N_MV_NIN; i++) {
        uint8_t *p = o2n_gpu_arena_alloc(0x1000, MV_INCAP);
        if (!p) {
            O2N_ERR("movie: decoder %p: no memory for its %u MiB of input buffers (the GPU "
                    "arena needs lazy memory and room); every method fails",
                    (void *)self, (O2N_MV_NIN * MV_INCAP) >> 20);
            o2n_spin_lock(&d->lk);
            for (int k = 0; k < i; k++) {
                o2n_gpu_arena_free(d->in[k]);
                d->in[k] = NULL;
            }
            d->key = 0;
            o2n_spin_unlock(&d->lk);
            return;
        }
        d->in[i] = p;
    }
    d->self = self;
    d->type = type;
    d->fmt = fmt;
    d->mode = mode;
    d->prio = prio;
    d->bt709 = true;
    self[1] = d;
    O2N_INFO("movie: decoder %u (%p): %s, output format %d (%s), mode %d (%s), priority %d",
             dec_index(d), (void *)self, tn, fmt, fmt == MV_FMT_NV12 ? "NV12" : "RGBA", mode,
             mode == MV_MODE_TEX ? "native texture" : "CPU", prio);
}

static void hk_dtor(void **self)
{
    O2nMovieDec *d = dec_of(self);
    if (!d) {
        return;
    }
    events_off(d);
    request(d, MV_REQ_FREE);
    uint64_t dn = d->dec_n ? d->dec_n : 1, tn = d->tex_n ? d->tex_n : 1;
    O2N_INFO("movie: decoder %u destroyed: %u packets in, %u pictures out, most held %d; "
             "libvpx %lu.%02lu ms a packet (longest %lu ms), to NV12 %lu.%02lu ms; "
             "texture frames %lu: to RGBA %lu.%02lu ms, upload %lu.%02lu ms (longest %lu ms)",
             dec_index(d), d->ncall[C_SEND], d->ncall[C_ACQ_OUT], d->c.held_max,
             (unsigned long)(d->dec_ns / dn / 1000000),
             (unsigned long)(d->dec_ns / dn / 10000 % 100), (unsigned long)(d->dec_max / 1000000),
             (unsigned long)(d->cvt_ns / dn / 1000000),
             (unsigned long)(d->cvt_ns / dn / 10000 % 100), (unsigned long)d->tex_n,
             (unsigned long)(d->rgb_ns / tn / 1000000),
             (unsigned long)(d->rgb_ns / tn / 10000 % 100),
             (unsigned long)(d->up_ns / tn / 1000000), (unsigned long)(d->up_ns / tn / 10000 % 100),
             (unsigned long)(d->up_max / 1000000));
    /* The worker freed the buffers. */
    o2n_spin_lock(&d->lk);
    for (int i = 0; i < O2N_MV_NIN; i++) {
        d->in[i] = NULL;
    }
    d->key = 0;
    o2n_spin_unlock(&d->lk);
    self[1] = NULL;
}

/* --- configuration and control ------------------------------------------------------- */

static uint32_t hk_configure(void **self, void *md)
{
    O2nMovieDec *d = dec_of(self);
    if (!d) {
        return O2N_MV_NO_IMPL;
    }
    int w = 0, h = 0;
    if (md) {
        SDK(FnFindI32, md_find_i32)(md, "width", &w);
        SDK(FnFindI32, md_find_i32)(md, "height", &h);
    }
    o2n_spin_lock(&d->lk);
    if (w > 0 && h > 0 && !d->fmt_sent) {
        d->w = w;
        d->h = h;
    }
    o2n_spin_unlock(&d->lk);
    if (trace(d, C_CONFIGURE)) {
        O2N_INFO("movie: decoder %u: Configure: width %d height %d", dec_index(d), w, h);
    }
    return 0;
}

static uint32_t hk_register_events(void **self, void **ev)
{
    O2nMovieDec *d = dec_of(self);
    if (!d) {
        return O2N_MV_NO_IMPL;
    }
    int late = 0;
    bool ok = ev && readable(ev, 4 * sizeof(void *));
    for (int i = 0; i < 4; i++) {
        void *p = ok ? ev[i] : NULL;
        d->ev[i] = p && !((uintptr_t)p & 7) && readable(p, 8) ? p : NULL;
        late += !d->ev[i];
    }
    d->evc = ok ? ev : NULL;
    if (trace(d, C_EVENTS)) {
        O2N_INFO("movie: decoder %u: RegisterClientEvents %p: %p %p %p %p%s", dec_index(d),
                 (void *)ev, d->ev[0], d->ev[1], d->ev[2], d->ev[3],
                 late ? " (not all events yet: each entry is read when it is raised)" : "");
    }
    return 0;
}

static uint32_t hk_start(void **self)
{
    O2nMovieDec *d = dec_of(self);
    if (!d) {
        return 0x2002;
    }
    o2n_spin_lock(&d->lk);
    o2n_mv_start(&d->c);
    o2n_spin_unlock(&d->lk);
    if (trace(d, C_START)) {
        O2N_INFO("movie: decoder %u: Start", dec_index(d));
    }
    o2n_movie_post(d, O2N_MV_EV_INPUT, o2n_movie_now() + DEFER_INPUT_NS);
    return 0;
}

static uint32_t hk_stop(void **self)
{
    O2nMovieDec *d = dec_of(self);
    if (!d) {
        return 0x2003;
    }
    if (trace(d, C_STOP)) {
        O2N_INFO("movie: decoder %u: Stop", dec_index(d));
    }
    events_off(d);
    request(d, MV_REQ_CLOSE);
    events_drop(d);
    return 0;
}

static uint32_t hk_reset(void **self)
{
    O2nMovieDec *d = dec_of(self);
    if (!d) {
        return O2N_MV_NO_IMPL;
    }
    if (trace(d, C_RESET)) {
        O2N_INFO("movie: decoder %u: Reset", dec_index(d));
    }
    events_drop(d);
    request(d, MV_REQ_CLOSE);
    events_drop(d);
    o2n_spin_lock(&d->lk);
    d->fmt_sent = false;
    o2n_spin_unlock(&d->lk);
    return 0;
}

/* No "input available" after a flush: as with MediaCodec, nothing is
   announced until the next Start. */
static uint32_t hk_flush(void **self)
{
    O2nMovieDec *d = dec_of(self);
    if (!d) {
        return O2N_MV_NO_IMPL;
    }
    if (trace(d, C_FLUSH)) {
        O2N_INFO("movie: decoder %u: Flush", dec_index(d));
    }
    events_drop(d);
    request(d, MV_REQ_FLUSH);
    events_drop(d);
    return 0;
}

/* --- input ------------------------------------------------------------------------------ */

static uint32_t hk_acquire_input(void **self, int32_t *idx, int32_t *left)
{
    O2nMovieDec *d = dec_of(self);
    if (!d) {
        return O2N_MV_NO_IMPL;
    }
    if (!idx || !left) {
        return O2N_MV_BAD_ARG;
    }
    uint64_t wake;
    o2n_spin_lock(&d->lk);
    uint32_t r = o2n_mv_acquire_input(&d->c, o2n_movie_now(), idx, left, &wake);
    o2n_spin_unlock(&d->lk);
    if (wake) {
        o2n_movie_post(d, O2N_MV_EV_INPUT, wake);
    }
    if (trace(d, C_ACQ_IN)) {
        O2N_INFO("movie: decoder %u: AcquireInputBufferIndex -> 0x%x, index %d, %d left",
                 dec_index(d), r, *idx, *left);
    }
    return r;
}

static uint32_t hk_get_input(void **self, int32_t i, void *buf)
{
    O2nMovieDec *d = dec_of(self);
    if (!d) {
        return O2N_MV_NO_IMPL;
    }
    if (!buf || i < 0 || i >= O2N_MV_NIN) {
        return O2N_MV_BAD_ARG;
    }
    SDK(FnSetData, buf_set_data)(buf, d->in[i], MV_INCAP);
    SDK(FnSetRange, buf_set_range)(buf, 0, (int)MV_INCAP);
    return 0;
}

static uint32_t hk_send_input(void **self, int32_t i, int32_t off, int32_t size, int64_t pts,
                              uint32_t flags)
{
    O2nMovieDec *d = dec_of(self);
    if (!d) {
        return O2N_MV_NO_IMPL;
    }
    bool sized = false, first = false;
    uint32_t what = 0;
    o2n_spin_lock(&d->lk);
    bool in_range = i >= 0 && i < O2N_MV_NIN && off >= 0 && size > 0 &&
                    (uint64_t)(uint32_t)off + (uint32_t)size <= MV_INCAP;
    if (!d->w && in_range) {
        const uint8_t *p = d->in[i] + off;
        sized = d->type == MV_TYPE_VP9 ? o2n_vp9_frame_size(p, (size_t)size, &d->w, &d->h)
                                       : o2n_vp8_frame_size(p, (size_t)size, &d->w, &d->h);
    }
    uint32_t r = o2n_mv_send(&d->c, i, off, size, pts, flags, &what);
    if (r == 0 && (what & O2N_MV_SENT_QUEUED) && !d->fmt_sent) {
        /* The size is fixed from here on (the client sizes its buffers by
           it). */
        d->fmt_sent = true;
        first = true;
        if (!d->w) {
            d->w = 1920;
            d->h = 1080;
        }
    }
    int32_t w = d->w, h = d->h, queued = d->c.npend;
    o2n_spin_unlock(&d->lk);
    if (sized) {
        O2N_INFO("movie: decoder %u: key frame %d x %d", dec_index(d), w, h);
    }
    if (r && once(d, 1u << 0)) {
        O2N_ERR("movie: decoder %u: SendInputBufferForDecode(index %d, offset %d, length %d) "
                "refused (0x%x; first case)",
                dec_index(d), i, off, size, r);
    }
    if (trace(d, C_SEND)) {
        O2N_INFO("movie: decoder %u: SendInputBufferForDecode index %d offset %d length %d time "
                 "%ld us flags 0x%x -> 0x%x (%d queued)",
                 dec_index(d), i, off, size, (long)pts, flags, r, queued);
    }
    if (first) {
        O2N_INFO("movie: decoder %u: output %d x %d, format changed", dec_index(d), w, h);
        deliver(d, O2N_MV_EV_FORMAT);
    }
    if (what & O2N_MV_SENT_QUEUED) {
        o2n_movie_wake_worker();
    }
    return r;
}

/* --- output ---------------------------------------------------------------------------- */

static void size_of(O2nMovieDec *d, int *w, int *h)
{
    *w = d->w > 0 ? d->w : 1920;
    *h = d->h > 0 ? d->h : 1080;
}

static uint32_t hk_acquire_output(void **self, int32_t *idx, int64_t *pts, uint32_t *flags,
                                  int32_t *left)
{
    O2nMovieDec *d = dec_of(self);
    if (!d) {
        return O2N_MV_NO_IMPL;
    }
    if (!idx || !pts || !flags || !left) {
        return O2N_MV_BAD_ARG;
    }
    bool next;
    o2n_spin_lock(&d->lk);
    uint32_t r = o2n_mv_acquire_output(&d->c, idx, pts, flags, left, &next);
    o2n_spin_unlock(&d->lk);
    if (r) {
        return r;
    }
    if (next) {
        o2n_movie_post(d, O2N_MV_EV_OUTPUT, o2n_movie_now() + DEFER_INPUT_NS);
    }
    if (trace(d, C_ACQ_OUT)) {
        O2N_INFO("movie: decoder %u: AcquireOutputBufferIndex -> index %d time %ld us flags "
                 "0x%x, %d left",
                 dec_index(d), *idx, (long)*pts, *flags, *left);
    }
    /* Pace: pictures handed out against wall time and stream time. */
    uint64_t now = o2n_movie_now();
    if (!d->pace_n) {
        d->pace_t0 = now;
        d->pace_pts0 = *pts;
    }
    if (++d->pace_n > PACE_PICS) {
        uint64_t ms = (now - d->pace_t0) / 1000000;
        O2N_INFO("movie: decoder %u: %u pictures in %lu ms (%lu per second), stream %ld ms",
                 dec_index(d), PACE_PICS, (unsigned long)ms,
                 (unsigned long)(ms ? PACE_PICS * 1000ull / ms : 0),
                 (long)((*pts - d->pace_pts0) / 1000));
        d->pace_n = 0;
    }
    d->pics++;
    return 0;
}

static void set_format(O2nMovieDec *d, void *md)
{
    int w, h;
    size_of(d, &w, &h);
    FnSetI32 set = SDK(FnSetI32, md_set_i32);
    set(md, "width", w);
    set(md, "height", h);
    SDK(FnSetRect, md_set_rect)(md, "crop", 0, 0, w - 1, h - 1);
    set(md, "stride", w);
    set(md, "slice-height", h);
    set(md, "nv12-y-stride", w);
    set(md, "nv12-y-offset", 0);
    set(md, "nv12-uv-offset", w * h);
    set(md, "nv12-uv-stride", w);
    set(md, "nv12-width", w);
    set(md, "nv12-height", h);
    /* 1 BT.601 video range, 2 BT.601 full, 3 BT.709 video, 4 BT.709 full
       (the SDK's DecoderImpl sets it from the hardware decoder). */
    set(md, "nv12-colorspace", (d->bt709 ? 3 : 1) + (d->full ? 1 : 0));
}

static uint32_t hk_output_format(void **self, void *md)
{
    O2nMovieDec *d = dec_of(self);
    if (!d) {
        return O2N_MV_NO_IMPL;
    }
    if (!md) {
        return O2N_MV_BAD_ARG;
    }
    set_format(d, md);
    if (trace(d, C_OUT_FMT)) {
        O2N_INFO("movie: decoder %u: GetOutputFormat", dec_index(d));
    }
    return 0;
}

static uint32_t hk_buffer_format(void **self, int32_t i, void *md)
{
    O2nMovieDec *d = dec_of(self);
    if (!d) {
        return O2N_MV_NO_IMPL;
    }
    if (!md) {
        return O2N_MV_BAD_ARG;
    }
    set_format(d, md);
    if (trace(d, C_BUF_FMT)) {
        O2N_INFO("movie: decoder %u: GetOutputBufferFormat index %d", dec_index(d), i);
    }
    return 0;
}

static uint32_t hk_output_size(void **self, int32_t *size, int32_t *mode)
{
    O2nMovieDec *d = dec_of(self);
    if (!d) {
        return O2N_MV_NO_IMPL;
    }
    if (!size || !mode) {
        return O2N_MV_BAD_ARG;
    }
    int w, h;
    size_of(d, &w, &h);
    *size = (int32_t)o2n_nv12_size(w, h);
    *mode = d->mode; /* the SDK puts the decoder mode in the second output */
    if (trace(d, C_OUT_SIZE)) {
        O2N_INFO("movie: decoder %u: GetOutputBufferSize -> %d (%d x %d)", dec_index(d), *size,
                 w, h);
    }
    return 0;
}

/* Native texture mode: the client's Buffer holds its NVNtexture object (and
   an NVNsync). The SDK draws the frame into the texture on the GPU and
   signals the sync; here the frame is converted on this thread and copied
   into the texture by the graphics service. */
static uint32_t out_texture(O2nMovieDec *d, int32_t i, void *buf)
{
    uint8_t *p = SDK(FnData, buf_data)(buf);
    size_t cap = SDK(FnCap, buf_capacity)(buf);
    int tw = 0, th = 0;
    uint32_t f = 0;
    if (!p || cap < 8 || !readable(p, 0x80) || !o2n_nvn_movie_texture(p, &tw, &th, &f)) {
        if (once(d, 1u << 1)) {
            O2N_ERR("movie: decoder %u: texture-mode buffer %p (%lu bytes) is not a texture "
                    "the runtime made",
                    dec_index(d), (void *)p, (unsigned long)cap);
        }
        return O2N_MV_BAD_ARG;
    }
    bool bgr = f >= 0x99 && f <= 0x9C; /* BGRX8 / BGRA8 and their sRGB forms */
    bool rgb = f == 0x25 || f == 0x37 || f == 0x38 || f == 0x6D || bgr;
    if (!rgb && once(d, 1u << 2)) {
        O2N_ERR("movie: decoder %u: client texture format 0x%x is not RGBA8 / RGBX8 / BGRA8 / "
                "BGRX8; written as RGBA bytes",
                dec_index(d), f);
    }
    int w, h;
    size_of(d, &w, &h);
    int ow = w < tw ? w : tw, oh = h < th ? h : th;
    bool pic = d->c.out[i].pic && d->frm[i] && d->frm_cap[i] >= o2n_nv12_size(w, h);
    uint32_t rc = 0;
    uint64_t t0 = o2n_movie_now(), t1 = t0, t2 = t0;
    if (pic && ow > 0 && oh > 0) {
        uint32_t need = (uint32_t)ow * (uint32_t)oh * 4;
        if (d->rgba_cap < need) {
            o2n_gpu_arena_free(d->rgba);
            d->rgba = o2n_gpu_arena_alloc(0x1000, need);
            d->rgba_cap = d->rgba ? need : 0;
        }
        if (!d->rgba) {
            if (once(d, 1u << 3)) {
                O2N_ERR("movie: decoder %u: no memory for a %d x %d RGBA picture", dec_index(d),
                        ow, oh);
            }
            return O2N_MV_BAD_ARG;
        }
        o2n_nv12_to_rgba(d->frm[i], w, h, d->rgba, ow, oh,
                         d->bt709 ? O2N_YUV_BT709 : O2N_YUV_BT601, d->full, bgr);
        t1 = o2n_movie_now();
        rc = o2n_nvn_movie_write(p, d->rgba, ow, oh);
        t2 = o2n_movie_now();
        d->tex_n++;
        d->rgb_ns += t1 - t0;
        d->up_ns += t2 - t1;
        if (t2 - t1 > d->up_max) {
            d->up_max = t2 - t1;
        }
        if (rc && once(d, 1u << 4)) {
            O2N_ERR("movie: decoder %u: writing the frame into texture %p: 0x%x", dec_index(d),
                    (void *)p, rc);
        }
    }
    /* No picture (an end-of-stream output): the texture keeps its last
       frame, as the SDK's consumer draws nothing. */
    void *sync = g_o2n_movie.sdk.buf_nvn_sync ? SDK(FnSync, buf_nvn_sync)(buf) : NULL;
    if (sync && o2n_nvn_movie_signal(sync) && once(d, 1u << 5)) {
        O2N_ERR("movie: decoder %u: the buffer's sync %p is not an NVNsync the runtime made",
                dec_index(d), sync);
    }
    if (trace(d, C_GET_OUT)) {
        O2N_INFO("movie: decoder %u: GetOutputBuffer index %d -> texture %p (%d x %d, format "
                 "0x%x)%s, to RGBA %lu us, upload %lu us",
                 dec_index(d), i, (void *)p, tw, th, f,
                 pic ? "" : " (no picture: the texture keeps its last frame)",
                 (unsigned long)((t1 - t0) / 1000), (unsigned long)((t2 - t1) / 1000));
    }
    /* The SDK's texture mode returns the output index here
       (renderOutputBufferAndRelease); a client need not release it. */
    o2n_spin_lock(&d->lk);
    int n = o2n_mv_rendered(&d->c, i);
    bool pend = o2n_mv_pending(&d->c);
    o2n_spin_unlock(&d->lk);
    if (n && pend) {
        o2n_movie_wake_worker();
    }
    return 0;
}

static uint32_t hk_get_output(void **self, int32_t i, void *buf)
{
    O2nMovieDec *d = dec_of(self);
    if (!d) {
        return O2N_MV_NO_IMPL;
    }
    if (!buf || i < 0 || i >= d->c.nout) {
        return O2N_MV_BAD_ARG;
    }
    if (d->mode == MV_MODE_TEX) {
        return out_texture(d, i, buf);
    }
    /* From the start of the client's buffer: Data() is Base() + Offset(),
       so the range is reset first. */
    SDK(FnSetRange, buf_set_range)(buf, 0, 0);
    int w, h;
    size_of(d, &w, &h);
    size_t need = o2n_nv12_size(w, h), cap = SDK(FnCap, buf_capacity)(buf);
    uint8_t *p = SDK(FnData, buf_data)(buf);
    if (!p || cap < need) {
        if (once(d, 1u << 6)) {
            O2N_ERR("movie: decoder %u: client output buffer is %lu bytes, a frame needs %lu",
                    dec_index(d), (unsigned long)cap, (unsigned long)need);
        }
        return O2N_MV_BAD_ARG;
    }
    bool pic = d->c.out[i].pic && d->frm[i] && d->frm_cap[i] >= need;
    if (pic) {
        memcpy(p, d->frm[i], need);
    } else { /* black, video range */
        memset(p, 16, (size_t)w * (size_t)h);
        memset(p + (size_t)w * (size_t)h, 128, need - (size_t)w * (size_t)h);
    }
    SDK(FnSetRange, buf_set_range)(buf, 0, (int)need);
    if (trace(d, C_GET_OUT)) {
        O2N_INFO("movie: decoder %u: GetOutputBuffer index %d -> %lu bytes%s", dec_index(d), i,
                 (unsigned long)need, pic ? "" : " (black frame)");
    }
    return 0;
}

static uint32_t hk_get_output_fmt(void **self, int32_t i, void *buf, void *md)
{
    O2nMovieDec *d = dec_of(self);
    if (!d) {
        return O2N_MV_NO_IMPL;
    }
    if (md) {
        set_format(d, md);
    }
    return hk_get_output(self, i, buf);
}

static uint32_t hk_release_output(void **self, int32_t i)
{
    O2nMovieDec *d = dec_of(self);
    if (!d) {
        return O2N_MV_NO_IMPL;
    }
    if (i < 0 || i >= d->c.nout) {
        return O2N_MV_BAD_ARG;
    }
    o2n_spin_lock(&d->lk);
    bool held = o2n_mv_release(&d->c, i);
    bool pend = o2n_mv_pending(&d->c);
    o2n_spin_unlock(&d->lk);
    if (trace(d, C_RELEASE)) {
        O2N_INFO("movie: decoder %u: ReleaseOutputBufferIndex %d%s", dec_index(d), i,
                 held ? "" : " (not held: nothing to release)");
    }
    if (held && pend) {
        o2n_movie_wake_worker();
    }
    return 0;
}

static uint32_t hk_last_error(void **self)
{
    (void)self;
    return 0;
}

/* --- tables ------------------------------------------------------------------------------ */

void o2n_movie_set_sdk(const O2nMovieSdk *sdk)
{
    g_o2n_movie.sdk = *sdk;
}

#define FN(f) ((uint64_t)(uintptr_t)&(f))

/* The five-argument constructor: the shorter ones call it, and so does C1
   where it is not the same function. D2 likewise (D1 and the deleting D0
   call it; D0 then frees the object with the game's operator delete). */
const O2nHookDef g_o2n_movie_hooks[] = {
    {"_ZN5movie7DecoderC2ENS_11DecoderTypeENS_19DecoderOutputFormatENS_11DecoderModeEi",
     FN(hk_ctor)},
    {"_ZN5movie7DecoderD2Ev", FN(hk_dtor)},
    {"_ZN5movie7Decoder9ConfigureEPNS_9MediaDataE", FN(hk_configure)},
    {"_ZN5movie7Decoder20RegisterClientEventsEPNS_13DecoderEventsE", FN(hk_register_events)},
    {"_ZN5movie7Decoder5StartEv", FN(hk_start)},
    {"_ZN5movie7Decoder4StopEv", FN(hk_stop)},
    {"_ZN5movie7Decoder5ResetEv", FN(hk_reset)},
    {"_ZN5movie7Decoder5FlushEv", FN(hk_flush)},
    {"_ZN5movie7Decoder23AcquireInputBufferIndexEPiS1_", FN(hk_acquire_input)},
    {"_ZN5movie7Decoder14GetInputBufferEiPNS_6BufferE", FN(hk_get_input)},
    {"_ZN5movie7Decoder24SendInputBufferForDecodeEiiilj", FN(hk_send_input)},
    {"_ZN5movie7Decoder24AcquireOutputBufferIndexEPiPlPjS1_", FN(hk_acquire_output)},
    {"_ZN5movie7Decoder15GetOutputFormatEPNS_9MediaDataE", FN(hk_output_format)},
    {"_ZN5movie7Decoder21GetOutputBufferFormatEiPNS_9MediaDataE", FN(hk_buffer_format)},
    {"_ZN5movie7Decoder19GetOutputBufferSizeEPiS1_", FN(hk_output_size)},
    {"_ZN5movie7Decoder15GetOutputBufferEiPNS_6BufferE", FN(hk_get_output)},
    {"_ZN5movie7Decoder15GetOutputBufferEiPNS_6BufferEPNS_9MediaDataE", FN(hk_get_output_fmt)},
    {"_ZN5movie7Decoder24ReleaseOutputBufferIndexEi", FN(hk_release_output)},
    {"_ZN5movie7Decoder12GetLastErrorEv", FN(hk_last_error)},
};

const uint32_t g_o2n_movie_hook_count = O2N_ARRAY_SIZE(g_o2n_movie_hooks);

#define SYM(n, f, obj, opt) {n, (uint16_t)offsetof(O2nMovieSdk, f), obj, opt}

const O2nMovieSym g_o2n_movie_syms[] = {
    SYM("_ZTVN5movie7DecoderE", vtable, true, false),
    SYM("_ZN2nn2os11SignalEventEPNS0_9EventTypeE", signal_event, false, false),
    SYM("_ZN2nn2os12CreateThreadEPNS0_10ThreadTypeEPFvPvES3_S3_mi", create_thread, false, false),
    SYM("_ZN2nn2os11StartThreadEPNS0_10ThreadTypeE", start_thread, false, false),
    SYM("_ZN2nn2os13SetThreadNameEPNS0_10ThreadTypeEPKc", set_thread_name, false, true),
    SYM("_ZN5movie6Buffer18SetDataAndCapacityEPvm", buf_set_data, false, false),
    SYM("_ZN5movie6Buffer8SetRangeEii", buf_set_range, false, false),
    SYM("_ZNK5movie6Buffer4DataEv", buf_data, false, false),
    SYM("_ZNK5movie6Buffer8CapacityEv", buf_capacity, false, false),
    SYM("_ZNK5movie6Buffer10GetNvnSyncEv", buf_nvn_sync, false, true),
    SYM("_ZN5movie9MediaData8SetInt32EPKci", md_set_i32, false, false),
    SYM("_ZN5movie9MediaData7SetRectEPKciiii", md_set_rect, false, false),
    SYM("_ZNK5movie9MediaData9FindInt32EPKcPi", md_find_i32, false, false),
};

const uint32_t g_o2n_movie_sym_count = O2N_ARRAY_SIZE(g_o2n_movie_syms);
