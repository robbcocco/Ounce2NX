/*
 * nn::codec's video decoders, the SDK entry points (o2n/vdec.h). They run on
 * the game's threads: no libnx thread state and no newlib other than
 * memcpy / memset, only leaf SVCs and the runtime's own game-thread helpers.
 * Memory comes from the worker
 * (vdec_vpx.c), which a call asks and waits for.
 *
 * Ported from nxnative's dm/host/hle_codec_video.c (MIT; the protocol is in
 * src/common/vdec_core.c): the decoder and pool types, the sync handles,
 * and the sync point events.
 */
#include <string.h>
#include <switch.h>

#include "o2n/log.h"
#include "o2n/util.h"
#include "o2n/yuv.h"
#include "vdec_priv.h"

VdState g_vd = {.lk = O2N_SPIN_INIT};

/* nn::os::EventClearMode_ManualClear (0, as in Atmosphère's stratosphere and
   nxnative's port): a look leaves the event signalled. */
#define VD_CLEAR_MANUAL 0
/* A packet larger than this is refused (a 4K key frame is far smaller). */
#define VD_PACKET_MAX (16u << 20)
#define VD_REQ_WAIT_NS 1000000000LL

typedef uint32_t (*CreateEvFn)(void *ev, int mode, bool interprocess);
typedef void (*EventFn)(void *ev);
typedef uint32_t (*ThreadFn)(void *tt, void (*fn)(void *), void *arg, void *stack, size_t size,
                             int prio);
typedef void (*StartFn)(void *tt);
typedef void (*NameFn)(void *tt, const char *name);
typedef void (*HolderFn)(void *holder, void *ev);
typedef bool (*TryWaitFn)(void *ev);

/* nn::gs::NativeSyncHandle, 16 bytes (passed by value in two registers). */
typedef struct {
    uint32_t w[4];
} VdSync;

/* nn::codec::VideoDecoderImagePreference: 64 bytes, returned through x8 (the
   SDK's MakeDecodeImagePreference writes 64). */
typedef struct {
    uint32_t magic;
    uint16_t w, h;
    uint32_t fmt, mode;
    uint8_t pad[48];
} VdPref;
_Static_assert(sizeof(VdPref) == 64, "VideoDecoderImagePreference is 64 bytes");

static const char *const k_codec[] = {"VP8", "VP9", "H.264", "AV1"};

/* Errors logged once (bit per kind). */
static uint32_t g_once;
enum {
    ONCE_UNSUPPORTED = 1u << 0,
    ONCE_ENCRYPTED = 1u << 1,
    ONCE_FOREIGN_SYNC = 1u << 2,
    ONCE_HDR = 1u << 3,
    ONCE_NATIVE = 1u << 4,
    ONCE_ALIAS = 1u << 5,
    ONCE_REGION = 1u << 6,
    ONCE_RGBA_REGION = 1u << 7,
    ONCE_SPT_FULL = 1u << 8,
    ONCE_SPT_FOREIGN = 1u << 9,
    ONCE_PREF = 1u << 10,
    ONCE_FIFO = 1u << 11,
    ONCE_NO_WORKER = 1u << 12,
};

static bool once(uint32_t bit)
{
    return !(__atomic_fetch_or(&g_once, bit, __ATOMIC_RELAXED) & bit);
}

void o2n_vdec_set_sdk(const O2nVdecSdk *sdk)
{
    g_vd.sdk = *sdk;
}

void vd_wake_worker(void)
{
    __atomic_add_fetch(&g_vd.work, 1, __ATOMIC_RELEASE);
    svcSignalToAddress(&g_vd.work, SignalType_Signal, 0, -1);
}

/* --- events ------------------------------------------------------------------ */

/* The player's events are the SDK's in-process system events: an
   application on a Switch 1 may make no kernel events (its resource limit
   allows 0; svcCreateEvent answers 0x10801), and the game
   waits on them through nn::os only. nn::os signals them on threads the SDK
   knows: a game thread does it in its call, and what the worker finishes is
   signalled by the notifier, a thread made with nn::os::CreateThread at the
   first decoder or sync point event. Every signal and clear happens under
   g_vd.lk, and the notifier applies the latest state, so a game thread's
   newer state is never undone by an older one of the worker's. */

/* The notifier's ThreadType (0x1c0 bytes in the SDK; 0x400 leaves room)
   and its stack: nn::os::CreateThread maps the stack into the stack region
   (svcMapMemory), which makes these pages inaccessible meanwhile, so they
   are whole pages that nothing else uses. */
#define VD_NOTIFIER_PRIO 10 /* nn::os priority (16 is the default) */
static uint8_t g_nt_thread[0x400] __attribute__((aligned(16)));
static uint8_t g_nt_stack[0x8000] __attribute__((aligned(0x1000)));
static uint32_t g_nt_state; /* 0 none, 1 being made, 2 running, 3 failed */

/* A game thread: ev becomes an in-process SystemEventType, not signalled. */
static bool event_make(void *ev, const char *what)
{
    uint32_t rc = ((CreateEvFn)g_vd.sdk.create_system_event)(ev, VD_CLEAR_MANUAL, false);
    if (rc) {
        O2N_ERR("vdec: %s: nn::os::CreateSystemEvent failed (0x%x)", what, rc);
        return false;
    }
    return true;
}

/* A thread the SDK knows, g_vd.lk held. */
static void event_do(void *ev, int what)
{
    if (!ev) {
        return;
    }
    if (what == O2N_VD_EV_SIGNAL) {
        ((EventFn)g_vd.sdk.signal_system_event)(ev);
    } else if (what == O2N_VD_EV_CLEAR) {
        ((EventFn)g_vd.sdk.clear_system_event)(ev);
    }
}

/* --- lookups (g_vd.lk held) -------------------------------------------------- */

static VdDec *dec_of(void *t)
{
    const VdTypeHead *h = t;
    if (!h || h->magic != VD_MAGIC) {
        return NULL;
    }
    uint32_t k = (h->key & 0xff) - 1;
    if (k >= VD_MAX_DEC) {
        return NULL;
    }
    VdDec *d = &g_vd.dec[k];
    return d->key == h->key && !d->quit ? d : NULL;
}

/* The pool's number (index + 1), or 0 if the runtime did not make the type. */
static uint32_t pool_of(const void *t)
{
    const VdTypeHead *h = t;
    if (!h || h->magic != VD_MAGIC || !h->key || h->key > VD_MAX_POOL) {
        return 0;
    }
    const VdPool *p = &g_vd.pool[h->key - 1];
    return p->magic == VD_MAGIC && p->type == t ? h->key : 0;
}

static VdSpt *spt_of(void *e)
{
    return (VdSpt *)((uint8_t *)e + VD_SPT_OFF);
}

/* e leaves the armed list, and a signal the worker left for it is dropped. */
static void spt_unarm(void *e)
{
    for (uint32_t k = 0; k < VD_MAX_SPT; k++) {
        if (g_vd.spt[k] == e) {
            g_vd.spt[k] = NULL;
        }
    }
    spt_of(e)->armed = 0;
    spt_of(e)->sig = 0;
}

/* --- the notifier ------------------------------------------------------------------ */

void vd_wake_notifier(void)
{
    __atomic_add_fetch(&g_vd.nseq, 1, __ATOMIC_RELEASE);
    svcSignalToAddress(&g_vd.nseq, SignalType_Signal, 0, -1);
}

/* d's submission-ready event to state ev (O2N_VD_EV_*), g_vd.lk held: at
   once on a thread the SDK knows, else left for the notifier. True when the
   notifier has to be woken. */
static bool dec_event(VdDec *d, int ev, bool sdk)
{
    if (ev == O2N_VD_EV_KEEP) {
        return false;
    }
    if (sdk) {
        event_do(d->event, ev);
        d->ev_pend = false;
        return false;
    }
    d->ev_want = ev;
    d->ev_pend = true;
    return true;
}

/* The notifier, g_vd.lk held: what the worker left. A sync point event
   leaves the armed list only here, so a request, cancel or destroy in
   between drops the signal (spt_unarm). */
static void notify_pending(void)
{
    for (uint32_t k = 0; k < VD_MAX_DEC; k++) {
        VdDec *d = &g_vd.dec[k];
        if (d->key && d->ev_pend) {
            d->ev_pend = false;
            event_do(d->event, d->ev_want);
        }
    }
    for (uint32_t k = 0; k < VD_MAX_SPT; k++) {
        void *e = g_vd.spt[k];
        if (e && spt_of(e)->sig) {
            spt_of(e)->sig = 0;
            g_vd.spt[k] = NULL;
            event_do(e, O2N_VD_EV_SIGNAL);
        }
    }
}

static void notifier_main(void *arg)
{
    (void)arg;
    O2N_INFO("vdec: event notifier running");
    for (;;) {
        uint32_t seq = __atomic_load_n(&g_vd.nseq, __ATOMIC_ACQUIRE);
        o2n_spin_lock(&g_vd.lk);
        notify_pending();
        o2n_spin_unlock(&g_vd.lk);
        svcWaitForAddress(&g_vd.nseq, ArbitrationType_WaitIfEqual, (s32)seq, -1);
    }
}

/* A game thread: the notifier runs (made by the first caller). */
static bool notifier_up(void)
{
    uint32_t st = __atomic_load_n(&g_nt_state, __ATOMIC_ACQUIRE);
    if (st == 0) {
        uint32_t zero = 0;
        if (__atomic_compare_exchange_n(&g_nt_state, &zero, 1, false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) {
            uint32_t rc = ((ThreadFn)g_vd.sdk.create_thread)(g_nt_thread, notifier_main, NULL,
                                                             g_nt_stack, sizeof(g_nt_stack),
                                                             VD_NOTIFIER_PRIO);
            if (rc == 0) {
                if (g_vd.sdk.set_thread_name) {
                    ((NameFn)g_vd.sdk.set_thread_name)(g_nt_thread, "o2n.VdecEvents");
                }
                ((StartFn)g_vd.sdk.start_thread)(g_nt_thread);
                O2N_INFO("vdec: event notifier thread made (nn::os priority %d)",
                         VD_NOTIFIER_PRIO);
            } else {
                O2N_ERR("vdec: nn::os::CreateThread for the event notifier: 0x%x; no decoder "
                        "or sync point event can be made",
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

/* 1 reached, 0 not yet, -1 reached because the handle is not the runtime's. */
static int sync_state(const VdSync *s)
{
    if (s->w[0] != VD_SYNC_MAGIC) {
        return s->w[0] || s->w[1] ? -1 : 1;
    }
    uint32_t k = (s->w[1] & 0xff) - 1;
    if (k >= VD_MAX_DEC || g_vd.dec[k].key != s->w[1]) {
        return 1; /* its decoder is gone */
    }
    return o2n_vd_sync_reached(&g_vd.dec[k].c, s->w[2], s->w[3]) ? 1 : 0;
}

static void log_foreign_sync(const VdSync *s)
{
    if (once(ONCE_FOREIGN_SYNC)) {
        O2N_ERR("vdec: a sync handle the runtime did not make (%08x %08x %08x %08x): taken as "
                "reached",
                s->w[0], s->w[1], s->w[2], s->w[3]);
    }
}

/* Buffer idx of d was filled: the sync point events armed for it fire, at
   once on a thread the SDK knows, else by the notifier (true: wake it). */
static bool spt_fire(const VdDec *d, uint32_t idx, bool sdk)
{
    bool left = false;
    for (uint32_t k = 0; k < VD_MAX_SPT; k++) {
        void *e = g_vd.spt[k];
        if (!e) {
            continue;
        }
        VdSpt *s = spt_of(e);
        if (s->armed && s->want[1] == d->key && s->want[2] == idx &&
            o2n_vd_sync_reached(&d->c, idx, s->want[3])) {
            s->armed = 0;
            if (sdk) {
                g_vd.spt[k] = NULL;
                event_do(e, O2N_VD_EV_SIGNAL);
            } else {
                s->sig = 1;
                left = true;
            }
        }
    }
    return left;
}

bool vd_apply(VdDec *d, const O2nVdFilled *f, const O2nVdDropped *drop, int ev, bool sdk)
{
    for (uint32_t k = 0; drop && k < drop->n; k++) {
        uint32_t p = drop->pic[k];
        if (p < VD_MAX_FRAMES && g_vd.frm[p].refs) {
            g_vd.frm[p].refs--;
        }
    }
    bool left = false;
    for (uint32_t k = 0; f && k < f->n; k++) {
        left |= spt_fire(d, f->idx[k], sdk);
    }
    left |= dec_event(d, ev, sdk);
    return left;
}

/* --- requests to the worker ---------------------------------------------------- */

/* Runs req on the worker and waits for it. False when the worker did not
   manage (it logged why). */
static bool request(VdDec *d, uint32_t req, uint32_t slot, uint64_t size)
{
    o2n_spin_lock(&d->rq);
    d->req_slot = slot;
    d->req_size = size;
    d->req_ok = 0;
    __atomic_store_n(&d->req, req, __ATOMIC_RELEASE);
    vd_wake_worker();
    uint32_t waits = 0;
    for (;;) {
        uint32_t r = __atomic_load_n(&d->req, __ATOMIC_ACQUIRE);
        if (!r) {
            break;
        }
        svcWaitForAddress(&d->req, ArbitrationType_WaitIfEqual, (s32)r, VD_REQ_WAIT_NS);
        if (++waits == 5) {
            O2N_ERR("vdec: decoder %u: the worker has not answered request %u for 5 s",
                    d->key & 0xff, req);
        }
    }
    bool ok = __atomic_load_n(&d->req_ok, __ATOMIC_ACQUIRE) != 0;
    o2n_spin_unlock(&d->rq);
    return ok;
}

/* --- the decoder ----------------------------------------------------------------- */

static uint32_t hk_video_init(void)
{
    return 0;
}

static uint32_t hk_video_fin(void)
{
    return 0;
}

static uint32_t hk_work(uint64_t *size, uint64_t *align, uint64_t bs, uint16_t w, uint16_t h)
{
    (void)bs;
    (void)w;
    (void)h;
    /* The runtime's decoder keeps nothing in the client's work memory. */
    *size = 0x1000;
    *align = 0x1000;
    return 0;
}

static uint32_t dec_init(void *t, int codec, uint16_t w, uint16_t h, uint32_t in, uint32_t out)
{
    if (!t) {
        return O2N_VD_RC_BAD_ARG;
    }
    if (!__atomic_load_n(&g_vd.worker_up, __ATOMIC_ACQUIRE)) {
        if (once(ONCE_NO_WORKER)) {
            O2N_ERR("vdec: the decoder's worker is not running: no %s decoder", k_codec[codec]);
        }
        return O2N_VD_RC_BAD_ARG;
    }
    if (!notifier_up()) {
        return O2N_VD_RC_BAD_ARG;
    }
    o2n_spin_lock(&g_vd.lk);
    VdDec *d = NULL;
    uint32_t k = 0;
    for (; k < VD_MAX_DEC && !d; k++) {
        if (!g_vd.dec[k].key && !__atomic_load_n(&g_vd.dec[k].req, __ATOMIC_ACQUIRE)) {
            d = &g_vd.dec[k];
        }
    }
    if (!d) {
        o2n_spin_unlock(&g_vd.lk);
        O2N_ERR("vdec: more than %u video decoders at once: no %s decoder", VD_MAX_DEC,
                k_codec[codec]);
        return O2N_VD_RC_BAD_ARG;
    }
    d->gen++;
    d->key = k | (d->gen & 0xffffff) << 8; /* k is index + 1 after the loop */
    d->codec = codec;
    d->w = w;
    d->h = h;
    d->type = t;
    d->event = (uint8_t *)t + VD_EVENT_OFF;
    d->ev_pend = false;
    d->quit = false;
    d->dec_n = d->dec_ns = d->dec_max = d->cvt_ns = d->nopic = 0;
    d->props_early = 0;
    d->once = 0;
    o2n_vd_init(&d->c);
    uint32_t key = d->key;
    o2n_spin_unlock(&g_vd.lk);
    memset(t, 0, VD_EVENT_OFF + 0x30);
    if (!event_make(d->event, "a decoder's submission-ready event")) {
        o2n_spin_lock(&g_vd.lk);
        d->key = 0;
        o2n_spin_unlock(&g_vd.lk);
        return O2N_VD_RC_BAD_ARG;
    }
    o2n_spin_lock(&g_vd.lk);
    VdTypeHead *head = t;
    head->magic = VD_MAGIC;
    head->key = key;
    /* As the SDK's: signalled at once (a client may clear it before Start). */
    event_do(d->event, O2N_VD_EV_SIGNAL);
    o2n_spin_unlock(&g_vd.lk);
    O2N_INFO("vdec: %s decoder %u: %ux%u, input format %u, output format %u (libvpx on the "
             "runtime's worker)",
             k_codec[codec], key & 0xff, w, h, in, out);
    return 0;
}

static uint32_t hk_init_vp9_work(void *t, void *work, uint64_t wsize, uint64_t bs, uint16_t w,
                                 uint16_t h, uint32_t refs, uint32_t in, uint32_t out)
{
    (void)work;
    (void)wsize;
    (void)bs;
    (void)refs;
    return dec_init(t, VD_VP9, w, h, in, out);
}

static uint32_t hk_init_vp9(void *t, uint64_t bs, uint16_t w, uint16_t h, uint32_t refs,
                            uint32_t in, uint32_t out)
{
    (void)bs;
    (void)refs;
    return dec_init(t, VD_VP9, w, h, in, out);
}

static uint32_t hk_init_vp8_work(void *t, void *work, uint64_t wsize, uint64_t bs, uint16_t w,
                                 uint16_t h, uint32_t refs, uint32_t in, uint32_t out)
{
    (void)work;
    (void)wsize;
    (void)bs;
    (void)refs;
    return dec_init(t, VD_VP8, w, h, in, out);
}

static uint32_t hk_init_vp8(void *t, uint64_t bs, uint16_t w, uint16_t h, uint32_t refs,
                            uint32_t in, uint32_t out)
{
    (void)bs;
    (void)refs;
    return dec_init(t, VD_VP8, w, h, in, out);
}

/* H.264 and AV1: the runtime has no decoder for them. */
static uint32_t hk_init_unsupported(void *t)
{
    (void)t;
    if (once(ONCE_UNSUPPORTED)) {
        O2N_ERR("vdec: an H.264 or AV1 decoder: not served (the runtime decodes VP8 and VP9 "
                "only); its movie cannot play");
    }
    return O2N_VD_RC_BAD_ARG;
}

static uint32_t hk_fin(void *t)
{
    o2n_spin_lock(&g_vd.lk);
    VdDec *d = dec_of(t);
    if (!d) {
        o2n_spin_unlock(&g_vd.lk);
        return 0;
    }
    d->quit = true;
    /* Sync point events still waiting on its buffers fire: its pictures will
       not come (a sync handle of a decoder that is gone is reached). */
    for (uint32_t k = 0; k < VD_MAX_SPT; k++) {
        void *e = g_vd.spt[k];
        if (e && spt_of(e)->want[1] == d->key) {
            spt_of(e)->armed = 0;
            spt_of(e)->sig = 0;
            g_vd.spt[k] = NULL;
            event_do(e, O2N_VD_EV_SIGNAL);
        }
    }
    void *event = d->event;
    o2n_spin_unlock(&g_vd.lk);
    /* The worker frees what it made and gives the slot back. */
    request(d, VD_REQ_FREE, 0, 0);
    ((EventFn)g_vd.sdk.destroy_system_event)(event);
    ((VdTypeHead *)t)->magic = 0;
    return 0;
}

static uint32_t hk_reg(void *t, uint32_t i, void *pool, uint32_t pidx)
{
    o2n_spin_lock(&g_vd.lk);
    VdDec *d = dec_of(t);
    if (!d) {
        o2n_spin_unlock(&g_vd.lk);
        return O2N_VD_RC_BAD_ARG;
    }
    bool full = false;
    O2nVdFilled f = {.n = 0};
    O2nVdDropped drop = {.n = 0};
    int ev = O2N_VD_EV_KEEP;
    uint32_t rc = o2n_vd_register(&d->c, i, pool_of(pool), pidx, &full, &f, &drop, &ev);
    vd_apply(d, &f, &drop, ev, true);
    o2n_spin_unlock(&g_vd.lk);
    vd_wake_worker(); /* a waiting picture may have gone into it */
    if (rc) {
        O2N_ERR("vdec: Register…DecoderBuffer: index %u is out of range (%u buffers)", i,
                O2N_VD_BUFS);
    } else if (full && once(ONCE_FIFO)) {
        O2N_ERR("vdec: Register…DecoderBuffer %u: %u buffers are acquirable already; this one "
                "is not",
                i, O2N_VD_FIFO);
    }
    return rc;
}

static uint32_t hk_unreg(void *t, uint32_t i)
{
    o2n_spin_lock(&g_vd.lk);
    VdDec *d = dec_of(t);
    uint32_t rc = O2N_VD_RC_BAD_ARG;
    if (d) {
        O2nVdDropped drop = {.n = 0};
        rc = o2n_vd_unregister(&d->c, i, &drop);
        vd_apply(d, NULL, &drop, O2N_VD_EV_KEEP, true);
    }
    o2n_spin_unlock(&g_vd.lk);
    vd_wake_worker();
    return rc;
}

static uint32_t hk_start(void *t)
{
    o2n_spin_lock(&g_vd.lk);
    VdDec *d = dec_of(t);
    if (d) {
        dec_event(d, o2n_vd_start(&d->c), true);
    }
    o2n_spin_unlock(&g_vd.lk);
    return d ? 0 : O2N_VD_RC_BAD_ARG;
}

/* Stop and Flush: the same for the decoder (the movie ends or seeks). */
static uint32_t dec_reset(void *t)
{
    o2n_spin_lock(&g_vd.lk);
    VdDec *d = dec_of(t);
    if (d) {
        O2nVdDropped drop = {.n = 0};
        int ev = o2n_vd_reset(&d->c, &drop);
        vd_apply(d, NULL, &drop, ev, true);
    }
    o2n_spin_unlock(&g_vd.lk);
    vd_wake_worker();
    return 0;
}

static uint32_t hk_stop(void *t)
{
    return dec_reset(t);
}

static uint32_t hk_flush(void *t)
{
    return dec_reset(t);
}

static uint32_t hk_event(void **out, void *t)
{
    o2n_spin_lock(&g_vd.lk);
    VdDec *d = dec_of(t);
    *out = d ? d->event : NULL;
    o2n_spin_unlock(&g_vd.lk);
    return d ? 0 : O2N_VD_RC_BAD_ARG;
}

/* One packet: copied into the decoder's queue, and the call returns, as the
   SDK's does. A refusal (O2N_VD_RC_BUSY) is the decoder's defined answer;
   nn::movie's player turns it into its own retry code. */
static uint32_t hk_submit(uint64_t *out, void *t, const void *data, uint64_t size, int64_t ts,
                          bool eos)
{
    if (size > VD_PACKET_MAX || (size && !data)) {
        O2N_ERR("vdec: a packet of %lu bytes: refused", (unsigned long)size);
        return O2N_VD_RC_BAD_ARG;
    }
    for (int tries = 0; tries < 4; tries++) {
        o2n_spin_lock(&g_vd.lk);
        VdDec *d = dec_of(t);
        if (!d) {
            o2n_spin_unlock(&g_vd.lk);
            return O2N_VD_RC_BAD_ARG;
        }
        uint32_t next = (d->c.qhead + d->c.qcount) % O2N_VD_HOLD;
        if (size && o2n_vd_pending(&d->c) < O2N_VD_HOLD && d->in_cap[next] < size) {
            o2n_spin_unlock(&g_vd.lk);
            if (!request(d, VD_REQ_GROW, next, size)) {
                O2N_ERR("vdec: decoder %u: no memory for a packet of %lu bytes: refused",
                        d->key & 0xff, (unsigned long)size);
                return O2N_VD_RC_BUSY;
            }
            continue; /* the queue may have moved meanwhile */
        }
        uint32_t slot = 0;
        int ev = O2N_VD_EV_KEEP;
        uint32_t rc = o2n_vd_submit(&d->c, size, ts, eos, &slot, &ev);
        if (!rc && size) {
            memcpy(d->in[slot], data, size);
        }
        if (!rc) {
            *out = d->c.submits;
        }
        dec_event(d, ev, true);
        uint32_t refused = d->c.refused, nheld = d->c.nheld, queued = d->c.qcount + d->c.busy;
        uint32_t key = d->key;
        o2n_spin_unlock(&g_vd.lk);
        if (rc && refused <= 4) {
            O2N_INFO("vdec: decoder %u: busy (result 3603): a packet refused with %u pictures "
                     "waiting for a buffer and %u packets to decode",
                     key & 0xff, nheld, queued);
        }
        if (!rc) {
            vd_wake_worker();
        }
        return rc;
    }
    O2N_ERR("vdec: a packet of %lu bytes found no room after 4 tries: refused",
            (unsigned long)size);
    return O2N_VD_RC_BUSY;
}

static uint32_t hk_submit_encrypted(void)
{
    if (once(ONCE_ENCRYPTED)) {
        O2N_ERR("vdec: an encrypted input buffer: protected streams are not served");
    }
    return O2N_VD_RC_BAD_ARG;
}

static uint32_t hk_acquire(uint32_t *idx, VdSync *sync, void *t)
{
    o2n_spin_lock(&g_vd.lk);
    VdDec *d = dec_of(t);
    uint32_t rc = O2N_VD_RC_BAD_ARG;
    if (d) {
        uint32_t i = 0, gen = 0;
        rc = o2n_vd_acquire(&d->c, &i, &gen);
        if (!rc) {
            *idx = i;
            sync->w[0] = VD_SYNC_MAGIC;
            sync->w[1] = d->key;
            sync->w[2] = i;
            sync->w[3] = gen;
        }
    }
    o2n_spin_unlock(&g_vd.lk);
    return rc;
}

static uint32_t hk_release(void *t, uint32_t i, VdSync sync)
{
    (void)sync;
    o2n_spin_lock(&g_vd.lk);
    VdDec *d = dec_of(t);
    uint32_t rc = O2N_VD_RC_BAD_ARG;
    if (d) {
        O2nVdFilled f = {.n = 0};
        O2nVdDropped drop = {.n = 0};
        int ev = O2N_VD_EV_KEEP;
        rc = o2n_vd_release(&d->c, i, &f, &drop, &ev);
        vd_apply(d, &f, &drop, ev, true);
    }
    o2n_spin_unlock(&g_vd.lk);
    if (rc) {
        O2N_ERR("vdec: Release…DecoderOutputBuffer: buffer %u is not registered", i);
    }
    vd_wake_worker();
    return rc;
}

static uint32_t hk_props(uint16_t *w, uint16_t *h, uint16_t *cw, uint16_t *ch, int64_t *ts,
                         bool *eos, void *t, uint32_t i)
{
    o2n_spin_lock(&g_vd.lk);
    VdDec *d = dec_of(t);
    uint32_t rc = O2N_VD_RC_BAD_ARG, key = 0;
    bool first_early = false;
    if (d) {
        uint16_t pw = 0, ph = 0;
        int64_t pts = 0;
        bool peos = false;
        rc = o2n_vd_props(&d->c, i, &pw, &ph, &pts, &peos);
        if (!rc) {
            *w = *cw = pw;
            *h = *ch = ph;
            *ts = pts;
            *eos = peos;
        } else if (rc == O2N_VD_RC_NONE) {
            first_early = ++d->props_early == 1;
            key = d->key;
        }
    }
    o2n_spin_unlock(&g_vd.lk);
    if (first_early) {
        O2N_ERR("vdec: decoder %u: picture properties asked for buffer %u before its picture "
                "came (result 3604); a movie player may then read a frame it never got",
                key & 0xff, i);
    }
    return rc;
}

/* --- image pools and pictures ------------------------------------------------- */

static VdPref hk_pref(uint16_t w, uint16_t h, uint32_t fmt, uint32_t mode)
{
    VdPref p;
    memset(&p, 0, sizeof(p));
    p.magic = VD_MAGIC;
    p.w = w;
    p.h = h;
    p.fmt = fmt;
    p.mode = mode;
    return p;
}

static uint32_t hk_pool_size(uint64_t *size, uint64_t *align, const VdPref *p, uint32_t n)
{
    (void)p;
    /* The pictures are the runtime's (copied out by the Read… calls), so the
       pool needs no memory of its own; a page each keeps it valid. */
    *size = 0x1000ull * (n ? n : 1);
    *align = 0x1000;
    return 0;
}

static uint32_t hk_pool_init(void *t, void *mem, uint64_t size, const VdPref *p, uint32_t n,
                             uint32_t mode)
{
    (void)mem;
    (void)size;
    (void)mode;
    if (!t || !p) {
        return O2N_VD_RC_BAD_ARG;
    }
    if (p->magic != VD_MAGIC && once(ONCE_PREF)) {
        O2N_ERR("vdec: an image pool from a preference the runtime did not make");
    }
    o2n_spin_lock(&g_vd.lk);
    uint32_t k = 0;
    while (k < VD_MAX_POOL && g_vd.pool[k].magic) {
        k++;
    }
    if (k < VD_MAX_POOL) {
        VdPool *o = &g_vd.pool[k];
        o->magic = VD_MAGIC;
        o->w = p->w;
        o->h = p->h;
        o->fmt = p->fmt;
        o->count = n ? n : 1;
        o->type = t;
        VdTypeHead *head = t;
        head->magic = VD_MAGIC;
        head->key = k + 1;
    }
    o2n_spin_unlock(&g_vd.lk);
    if (k == VD_MAX_POOL) {
        O2N_ERR("vdec: more than %u image pools at once", VD_MAX_POOL);
        return O2N_VD_RC_BAD_ARG;
    }
    return 0;
}

static void hk_pool_fin(void *t)
{
    o2n_spin_lock(&g_vd.lk);
    uint32_t n = pool_of(t);
    if (n) {
        /* A buffer of a decoder still registered with it keeps its picture
           until released, with no pool to read it through. */
        memset(&g_vd.pool[n - 1], 0, sizeof(g_vd.pool[0]));
        ((VdTypeHead *)t)->magic = 0;
    }
    o2n_spin_unlock(&g_vd.lk);
}

/* The picture image i of pool n shows: the filled buffer registered with it.
   Referenced for the reader; -1 when there is none. */
static int frame_take(uint32_t n, uint32_t i, VdFrame *copy)
{
    if (!n) {
        return -1;
    }
    for (uint32_t k = 0; k < VD_MAX_DEC; k++) {
        const VdDec *d = &g_vd.dec[k];
        if (!d->key) {
            continue;
        }
        for (uint32_t b = 0; b < O2N_VD_BUFS; b++) {
            const O2nVdBuf *x = &d->c.buf[b];
            if (x->reg && x->filled && x->pool == n && x->pidx == i && x->pic < VD_MAX_FRAMES &&
                g_vd.frm[x->pic].mem) {
                g_vd.frm[x->pic].refs++;
                *copy = g_vd.frm[x->pic];
                return (int)x->pic;
            }
        }
    }
    return -1;
}

static void frame_drop(int f)
{
    if (f < 0) {
        return;
    }
    o2n_spin_lock(&g_vd.lk);
    if (g_vd.frm[f].refs) {
        g_vd.frm[f].refs--;
    }
    o2n_spin_unlock(&g_vd.lk);
}

static void rows_set(uint8_t *dst, uint64_t stride, uint32_t w, uint32_t rows, uint8_t v)
{
    for (uint32_t r = 0; r < rows; r++) {
        memset(dst + r * stride, v, w);
    }
}

/* Cleans the data cache over [p, p + n): a picture read lands in the game's
   memory, which the GPU reads next (a movie player may copy it into
   textures with no flush of its own; a Switch 2's decoder output needs none).
   Game threads make no libnx calls, so not armDCacheFlush. */
static void dcache_clean(const void *p, uint64_t n)
{
    uintptr_t a = (uintptr_t)p & ~(uintptr_t)63, end = (uintptr_t)p + n;
    for (; a < end; a += 64) {
        __asm__ volatile("dc cvac, %0" ::"r"(a) : "memory");
    }
    __asm__ volatile("dsb ish" ::: "memory");
}

/* The first picture the game reads out: the centre of the region in the
   decoded picture and, read back, in the game's memory (they differ when the
   write did not land). One line per boot. */
static void read_note(const VdFrame *fr, uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                      const void *ydst, uint64_t ystride, const void *uvdst, uint64_t uvstride)
{
    uint32_t cy = h / 2u, cx = (w / 2u) & ~1u;
    uint32_t sy = y + cy < fr->h ? y + cy : fr->h - 1u, sx = x + cx < fr->w ? x + cx : fr->w - 1u;
    const uint8_t *src = fr->mem;
    const volatile uint8_t *yd = (const volatile uint8_t *)ydst + cy * ystride + cx;
    const volatile uint8_t *uvd = (const volatile uint8_t *)uvdst + (cy / 2u) * uvstride + cx;
    size_t suv = (size_t)fr->w * fr->h + (size_t)(sy / 2u) * fr->w + (sx & ~1u);
    O2N_INFO("vdec: the game's first picture read: %ux%u into 0x%lx / 0x%lx (strides %lu / %lu); "
             "centre Y %u U %u V %u decoded, %u %u %u read back from the game's memory",
             w, h, (unsigned long)(uintptr_t)ydst, (unsigned long)(uintptr_t)uvdst,
             (unsigned long)ystride, (unsigned long)uvstride, src[(size_t)sy * fr->w + sx],
             src[suv], src[suv + 1], yd[0], uvd[0], uvd[1]);
}

/* The picture of pool image i, the region x, y, w, h, as NV12: luma rows at
   ystride, interleaved chroma rows at uvstride. A missing picture reads as
   black. The region may reach the picture's size rounded up to even (a
   player sizes its pool so, as (w + 1) & ~1): the luma
   column and row past an odd picture repeat its last ones. */
static uint32_t hk_read_nv12(const void *t, uint32_t i, uint16_t x, uint16_t y, uint16_t w,
                             uint16_t h, void *ydst, uint64_t ystride, uint64_t ysize,
                             void *uvdst, uint64_t uvstride, uint64_t uvsize)
{
    uint32_t ch = (h + 1u) / 2u, cw = (w + 1u) & ~1u;
    bool ok = ydst && uvdst && w && h && !(x & 1) && !(y & 1) && ystride >= w &&
              uvstride >= cw && ysize >= (uint64_t)(h - 1) * ystride + w &&
              uvsize >= (uint64_t)(ch - 1) * uvstride + cw;
    VdFrame fr;
    o2n_spin_lock(&g_vd.lk);
    int f = ok ? frame_take(pool_of(t), i, &fr) : -1;
    o2n_spin_unlock(&g_vd.lk);
    if (f >= 0 && ((uint32_t)x + w > ((fr.w + 1u) & ~1u) ||
                   (uint32_t)y + h > ((fr.h + 1u) & ~1u))) {
        ok = false;
    }
    if (!ok) {
        frame_drop(f);
        if (once(ONCE_REGION)) {
            O2N_ERR("vdec: ReadDecoderOutputImageNv12: region %u,%u %ux%u, strides %lu / %lu, "
                    "sizes %lu / %lu: not a region of the picture these buffers hold",
                    x, y, w, h, (unsigned long)ystride, (unsigned long)uvstride,
                    (unsigned long)ysize, (unsigned long)uvsize);
        }
        return O2N_VD_RC_BAD_ARG;
    }
    __atomic_fetch_add(&g_vd.reads, 1, __ATOMIC_RELAXED);
    if (f < 0) {
        __atomic_fetch_add(&g_vd.reads_black, 1, __ATOMIC_RELAXED);
        rows_set(ydst, ystride, w, h, 16);
        rows_set(uvdst, uvstride, cw, ch, 128);
        dcache_clean(ydst, (uint64_t)(h - 1) * ystride + w);
        dcache_clean(uvdst, (uint64_t)(ch - 1) * uvstride + cw);
        return 0;
    }
    const uint8_t *ys = fr.mem + (size_t)y * fr.w + x;
    const uint8_t *uvs = fr.mem + (size_t)fr.w * fr.h + (size_t)(y / 2) * fr.w + x;
    /* The picture has fr.h / 2 chroma rows of fr.w bytes (o2n/yuv.h): an odd
       size reads its last chroma row and column as neutral. */
    uint32_t src_ch = fr.h / 2u - y / 2u, src_cw = fr.w - x;
    uint32_t rows = ch < src_ch ? ch : src_ch, cols = cw < src_cw ? cw : src_cw;
    /* x and y are even, so an odd picture leaves at least one column and row. */
    uint32_t ycols = fr.w - x < w ? fr.w - x : w, yrows = fr.h - y < h ? fr.h - y : h;
    if (!x && w == fr.w && h == yrows && ystride == w && uvstride == w && rows == ch &&
        cols == cw) {
        memcpy(ydst, ys, (size_t)w * h);
        memcpy(uvdst, uvs, (size_t)w * ch);
    } else {
        for (uint32_t r = 0; r < h; r++) {
            uint8_t *row = (uint8_t *)ydst + r * ystride;
            memcpy(row, ys + (size_t)(r < yrows ? r : yrows - 1) * fr.w, ycols);
            if (ycols < w) {
                memset(row + ycols, row[ycols - 1], w - ycols);
            }
        }
        for (uint32_t r = 0; r < ch; r++) {
            uint8_t *row = (uint8_t *)uvdst + r * uvstride;
            uint32_t n = r < rows ? cols : 0;
            memcpy(row, uvs + (size_t)r * fr.w, n);
            memset(row + n, 128, cw - n);
        }
    }
    dcache_clean(ydst, (uint64_t)(h - 1) * ystride + w);
    dcache_clean(uvdst, (uint64_t)(ch - 1) * uvstride + cw);
    if (!__atomic_exchange_n(&g_vd.read_noted, true, __ATOMIC_RELAXED)) {
        read_note(&fr, x, y, w, h, ydst, ystride, uvdst, uvstride);
    }
    frame_drop(f);
    return 0;
}

/* The whole picture as 4-byte pixels at stride 4 w (only that is served). */
static uint32_t read_rgb(const void *t, uint32_t i, uint16_t x, uint16_t y, uint16_t w,
                         uint16_t h, void *dst, uint64_t stride, uint64_t size, bool bgr)
{
    bool ok = dst && !x && !y && stride == (uint64_t)w * 4 && size >= (uint64_t)w * h * 4;
    VdFrame fr;
    o2n_spin_lock(&g_vd.lk);
    int f = ok ? frame_take(pool_of(t), i, &fr) : -1;
    o2n_spin_unlock(&g_vd.lk);
    if (f >= 0 && (w > fr.w || h > fr.h)) {
        ok = false;
    }
    if (!ok) {
        frame_drop(f);
        if (once(ONCE_RGBA_REGION)) {
            O2N_ERR("vdec: ReadDecoderOutputImage%s: region %u,%u %ux%u stride %lu: only the "
                    "picture's top left at a tight stride is served",
                    bgr ? "Bgra" : "Rgba", x, y, w, h, (unsigned long)stride);
        }
        return O2N_VD_RC_BAD_ARG;
    }
    if (f < 0) {
        memset(dst, 0, (size_t)w * h * 4);
        dcache_clean(dst, (uint64_t)w * h * 4);
        return 0;
    }
    o2n_nv12_to_rgba(fr.mem, fr.w, fr.h, dst, w, h, fr.bt709 ? O2N_YUV_BT709 : O2N_YUV_BT601,
                     fr.full, bgr);
    frame_drop(f);
    dcache_clean(dst, (uint64_t)w * h * 4);
    return 0;
}

static uint32_t hk_read_rgba(const void *t, uint32_t i, uint16_t x, uint16_t y, uint16_t w,
                             uint16_t h, void *dst, uint64_t stride, uint64_t size)
{
    return read_rgb(t, i, x, y, w, h, dst, stride, size, false);
}

static uint32_t hk_read_bgra(const void *t, uint32_t i, uint16_t x, uint16_t y, uint16_t w,
                             uint16_t h, void *dst, uint64_t stride, uint64_t size)
{
    return read_rgb(t, i, x, y, w, h, dst, stride, size, true);
}

static uint32_t hk_read_hdr(void)
{
    if (once(ONCE_HDR)) {
        O2N_ERR("vdec: ReadDecoderOutputImageRgbaHdr: HDR pictures are not served");
    }
    return O2N_VD_RC_BAD_ARG;
}

static uint32_t hk_pool_alias(void)
{
    if (once(ONCE_ALIAS)) {
        O2N_ERR("vdec: InitializeDecoderAliasImagePool: pools over native images are not "
                "served");
    }
    return O2N_VD_RC_BAD_ARG;
}

static uint32_t hk_pool_native(const void *t, uint32_t i)
{
    (void)t;
    (void)i;
    if (once(ONCE_NATIVE)) {
        O2N_ERR("vdec: GetDecoderImagePoolNativeImageHandle: the GPU route to a picture is not "
                "served (no handle)");
    }
    return 0;
}

/* --- sync handles ------------------------------------------------------------------ */

static bool hk_sync_trywait(const VdSync *s)
{
    o2n_spin_lock(&g_vd.lk);
    int st = sync_state(s);
    o2n_spin_unlock(&g_vd.lk);
    if (st < 0) {
        log_foreign_sync(s);
    }
    return st != 0;
}

static void hk_sync_wait(const VdSync *s)
{
    while (!hk_sync_trywait(s)) {
        svcSleepThread(1000000);
    }
}

static bool hk_sync_timedwait(const VdSync *s, int64_t ns)
{
    for (int64_t left = ns;; left -= 1000000) {
        if (hk_sync_trywait(s)) {
            return true;
        }
        if (left <= 0) {
            return false;
        }
        svcSleepThread(left < 1000000 ? left : 1000000);
    }
}

/* --- sync point events (nn::syncpt::sdk) ------------------------------------------- */

static uint32_t hk_spt_create(void *e)
{
    if (!e) {
        return O2N_VD_RC_BAD_ARG;
    }
    if (!notifier_up()) {
        return O2N_VD_RC_BAD_ARG;
    }
    memset(e, 0, VD_SPT_OFF + sizeof(VdSpt));
    if (!event_make(e, "a sync point event")) {
        return O2N_VD_RC_BAD_ARG;
    }
    spt_of(e)->magic = VD_SPT_MAGIC;
    return 0;
}

static void hk_spt_holder(void *holder, void *e)
{
    ((HolderFn)g_vd.sdk.holder_system_event)(holder, e);
}

static uint32_t hk_spt_request(void *e, const VdSync *want)
{
    VdSpt *s = spt_of(e);
    if (s->magic != VD_SPT_MAGIC) {
        if (once(ONCE_SPT_FOREIGN)) {
            O2N_ERR("vdec: RequestSyncPointEvent on an event the runtime did not make");
        }
        return O2N_VD_RC_BAD_ARG;
    }
    o2n_spin_lock(&g_vd.lk);
    spt_unarm(e);
    event_do(e, O2N_VD_EV_CLEAR);
    memcpy(s->want, want->w, sizeof(s->want));
    int st = sync_state(want);
    bool full = false;
    if (st == 0) {
        uint32_t k = 0;
        while (k < VD_MAX_SPT && g_vd.spt[k]) {
            k++;
        }
        if (k < VD_MAX_SPT) {
            g_vd.spt[k] = e;
            s->armed = 1;
        } else {
            full = true;
        }
    }
    if (st != 0 || full) {
        event_do(e, O2N_VD_EV_SIGNAL);
    }
    o2n_spin_unlock(&g_vd.lk);
    if (st < 0) {
        log_foreign_sync(want);
    }
    if (full && once(ONCE_SPT_FULL)) {
        O2N_ERR("vdec: more than %u sync point events armed at once: signalled at once",
                VD_MAX_SPT);
    }
    return 0;
}

static void hk_spt_cancel(void *e)
{
    VdSpt *s = spt_of(e);
    if (s->magic != VD_SPT_MAGIC) {
        return;
    }
    o2n_spin_lock(&g_vd.lk);
    spt_unarm(e);
    event_do(e, O2N_VD_EV_CLEAR);
    o2n_spin_unlock(&g_vd.lk);
}

/* Whether the awaited picture is in its buffer: the event is signalled. */
static bool hk_spt_trywait(const void *e)
{
    return (((TryWaitFn)g_vd.sdk.trywait_system_event)((void *)e) & 0xff) != 0;
}

static void hk_spt_destroy(void *e)
{
    VdSpt *s = spt_of(e);
    if (s->magic != VD_SPT_MAGIC) {
        return;
    }
    o2n_spin_lock(&g_vd.lk);
    spt_unarm(e);
    o2n_spin_unlock(&g_vd.lk);
    ((EventFn)g_vd.sdk.destroy_system_event)(e);
    s->magic = 0;
}

/* --- tables ---------------------------------------------------------------------------- */

#define FN(f) ((uint64_t)(uintptr_t)&(f))

/* Required first (the Vp9 family and what every player needs), then the
   functions hooked when the game defines them. */
#define VD_HOOKS(X) \
    X("_ZN2nn2gs17TryWaitNativeSyncERKNS0_16NativeSyncHandleE", hk_sync_trywait, false) \
    X("_ZN2nn5codec14StopVp9DecoderEPNS0_14Vp9DecoderTypeE", hk_stop, false) \
    X("_ZN2nn5codec15FlushVp9DecoderEPNS0_14Vp9DecoderTypeE", hk_flush, false) \
    X("_ZN2nn5codec15StartVp9DecoderEPNS0_14Vp9DecoderTypeE", hk_start, false) \
    X("_ZN2nn5codec18FinalizeVp9DecoderEPNS0_14Vp9DecoderTypeE", hk_fin, false) \
    X("_ZN2nn5codec20InitializeVp9DecoderEPNS0_14Vp9DecoderTypeEPvmmttjNS0_23VideoDecod" \
      "erInputFormatENS0_24VideoDecoderOutputFormatE", hk_init_vp9_work, false) \
    X("_ZN2nn5codec20InitializeVp9DecoderEPNS0_14Vp9DecoderTypeEmttjNS0_23VideoDecoderI" \
      "nputFormatENS0_24VideoDecoderOutputFormatE", hk_init_vp9, false) \
    X("_ZN2nn5codec24FinalizeDecoderImagePoolEPNS0_25VideoDecoderImagePoolTyp" \
      "eE", hk_pool_fin, false) \
    X("_ZN2nn5codec24RegisterVp9DecoderBufferEPNS0_14Vp9DecoderTypeEjPNS0_25VideoDecode" \
      "rImagePoolTypeEj", hk_reg, false) \
    X("_ZN2nn5codec25MakeDecodeImagePreferenceEttNS0_24VideoDecoderOutputFormatENS0_9Co" \
      "decModeE", hk_pref, false) \
    X("_ZN2nn5codec26InitializeDecoderImagePoolEPNS0_25VideoDecoderImagePoolTypeEPvmRKN" \
      "S0_27VideoDecoderImagePreferenceEjNS0_9CodecModeE", hk_pool_init, false) \
    X("_ZN2nn5codec26ReadDecoderOutputImageNv12EPKNS0_25VideoDecoderImagePoolTypeEjtttt" \
      "PvmmS4_mm", hk_read_nv12, false) \
    X("_ZN2nn5codec26UnregisterVp9DecoderBufferEPNS0_14Vp9DecoderTypeEj", hk_unreg, false) \
    X("_ZN2nn5codec27SubmitVp9DecoderInputBufferEPmPNS0_14Vp9DecoderTypeEPKvmNS_8TimeSp" \
      "anEb", hk_submit, false) \
    X("_ZN2nn5codec29AcquireVp9DecoderOutputBufferEPjPNS_2gs16NativeSyncHandleEPNS0_14V" \
      "p9DecoderTypeE", hk_acquire, false) \
    X("_ZN2nn5codec29CalculateVp9DecoderWorkBufferEPmS1_mtt", hk_work, false) \
    X("_ZN2nn5codec29ReleaseVp9DecoderOutputBufferEPNS0_14Vp9DecoderTypeEjNS_2gs16Nativ" \
      "eSyncHandleE", hk_release, false) \
    X("_ZN2nn5codec31CalculateDecoderImagePoolBufferEPmS1_RKNS0_27VideoDecoderImagePref" \
      "erenceEj", hk_pool_size, false) \
    X("_ZN2nn5codec33GetVp9DecoderSubmissionReadyEventEPPNS_2os15SystemEventTypeEPNS0_1" \
      "4Vp9DecoderTypeE", hk_event, false) \
    X("_ZN2nn5codec35GetVp9DecoderOutputBufferPropertiesEPtS1_S1_S1_PNS_8TimeSpanEPbPNS" \
      "0_14Vp9DecoderTypeEj", hk_props, false) \
    X("_ZN2nn5codec5video10InitializeEv", hk_video_init, false) \
    X("_ZN2nn5codec5video8FinalizeEv", hk_video_fin, false) \
    X("_ZN2nn6syncpt3sdk20CancelSyncPointEventEPNS1_18SyncPointEventTypeE", hk_spt_cancel, false) \
    X("_ZN2nn6syncpt3sdk20CreateSyncPointEventEPNS1_18SyncPointEventTypeE", hk_spt_create, false) \
    X("_ZN2nn6syncpt3sdk21DestroySyncPointEventEPNS1_18SyncPointEventTypeE" \
      "", hk_spt_destroy, false) \
    X("_ZN2nn6syncpt3sdk21RequestSyncPointEventEPNS1_18SyncPointEventTypeERKNS1_15SyncP" \
      "ointHandleE", hk_spt_request, false) \
    X("_ZN2nn6syncpt3sdk25InitializeMultiWaitHolderEPNS_2os19MultiWaitHolderTypeEPNS1_1" \
      "8SyncPointEventTypeE", hk_spt_holder, false) \
    X("_ZN2nn2gs14WaitNativeSyncERKNS0_16NativeSyncHandleE", hk_sync_wait, true) \
    X("_ZN2nn2gs19TimedWaitNativeSyncERKNS0_16NativeSyncHandleENS_8TimeSpanE" \
      "", hk_sync_timedwait, true) \
    X("_ZN2nn5codec14StopAv1DecoderEPNS0_14Av1DecoderTypeE", hk_stop, true) \
    X("_ZN2nn5codec14StopVp8DecoderEPNS0_14Vp8DecoderTypeE", hk_stop, true) \
    X("_ZN2nn5codec15FlushAv1DecoderEPNS0_14Av1DecoderTypeE", hk_flush, true) \
    X("_ZN2nn5codec15FlushVp8DecoderEPNS0_14Vp8DecoderTypeE", hk_flush, true) \
    X("_ZN2nn5codec15StartAv1DecoderEPNS0_14Av1DecoderTypeE", hk_start, true) \
    X("_ZN2nn5codec15StartVp8DecoderEPNS0_14Vp8DecoderTypeE", hk_start, true) \
    X("_ZN2nn5codec15StopH264DecoderEPNS0_15H264DecoderTypeE", hk_stop, true) \
    X("_ZN2nn5codec16FlushH264DecoderEPNS0_15H264DecoderTypeE", hk_flush, true) \
    X("_ZN2nn5codec16StartH264DecoderEPNS0_15H264DecoderTypeE", hk_start, true) \
    X("_ZN2nn5codec18FinalizeAv1DecoderEPNS0_14Av1DecoderTypeE", hk_fin, true) \
    X("_ZN2nn5codec18FinalizeVp8DecoderEPNS0_14Vp8DecoderTypeE", hk_fin, true) \
    X("_ZN2nn5codec19FinalizeH264DecoderEPNS0_15H264DecoderTypeE", hk_fin, true) \
    X("_ZN2nn5codec20InitializeAv1DecoderEPNS0_14Av1DecoderTypeEPvmmttjNS0_23VideoDecod" \
      "erInputFormatENS0_24VideoDecoderOutputFormatE", hk_init_unsupported, true) \
    X("_ZN2nn5codec20InitializeAv1DecoderEPNS0_14Av1DecoderTypeEmttjNS0_23VideoDecoderI" \
      "nputFormatENS0_24VideoDecoderOutputFormatE", hk_init_unsupported, true) \
    X("_ZN2nn5codec20InitializeVp8DecoderEPNS0_14Vp8DecoderTypeEPvmmttjNS0_23VideoDecod" \
      "erInputFormatENS0_24VideoDecoderOutputFormatE", hk_init_vp8_work, true) \
    X("_ZN2nn5codec20InitializeVp8DecoderEPNS0_14Vp8DecoderTypeEmttjNS0_23VideoDecoderI" \
      "nputFormatENS0_24VideoDecoderOutputFormatE", hk_init_vp8, true) \
    X("_ZN2nn5codec21InitializeH264DecoderEPNS0_15H264DecoderTypeEPvmmttjNS0_23VideoDec" \
      "oderInputFormatENS0_24VideoDecoderOutputFormatENS0_22VideoDecoderOutputMod" \
      "eEPKvm", hk_init_unsupported, true) \
    X("_ZN2nn5codec21InitializeH264DecoderEPNS0_15H264DecoderTypeEPvmmttjNS0_23VideoDec" \
      "oderInputFormatENS0_24VideoDecoderOutputFormatEPKvm", hk_init_unsupported, true) \
    X("_ZN2nn5codec21InitializeH264DecoderEPNS0_15H264DecoderTypeEmttjNS0_23VideoDecode" \
      "rInputFormatENS0_24VideoDecoderOutputFormatEPKvm", hk_init_unsupported, true) \
    X("_ZN2nn5codec24RegisterAv1DecoderBufferEPNS0_14Av1DecoderTypeEjPNS0_25VideoDecode" \
      "rImagePoolTypeEj", hk_reg, true) \
    X("_ZN2nn5codec24RegisterVp8DecoderBufferEPNS0_14Vp8DecoderTypeEjPNS0_25VideoDecode" \
      "rImagePoolTypeEj", hk_reg, true) \
    X("_ZN2nn5codec25RegisterH264DecoderBufferEPNS0_15H264DecoderTypeEjPNS0_25VideoDeco" \
      "derImagePoolTypeEj", hk_reg, true) \
    X("_ZN2nn5codec26ReadDecoderOutputImageBgraEPKNS0_25VideoDecoderImagePoolTypeEjtttt" \
      "Pvmm", hk_read_bgra, true) \
    X("_ZN2nn5codec26ReadDecoderOutputImageRgbaEPKNS0_25VideoDecoderImagePoolTypeEjtttt" \
      "Pvmm", hk_read_rgba, true) \
    X("_ZN2nn5codec26UnregisterAv1DecoderBufferEPNS0_14Av1DecoderTypeEj", hk_unreg, true) \
    X("_ZN2nn5codec26UnregisterVp8DecoderBufferEPNS0_14Vp8DecoderTypeEj", hk_unreg, true) \
    X("_ZN2nn5codec27SubmitAv1DecoderInputBufferEPmPNS0_14Av1DecoderTypeEPKvmNS_8TimeSp" \
      "anEb", hk_submit, true) \
    X("_ZN2nn5codec27SubmitVp8DecoderInputBufferEPmPNS0_14Vp8DecoderTypeEPKvmNS_8TimeSp" \
      "anEb", hk_submit, true) \
    X("_ZN2nn5codec27UnregisterH264DecoderBufferEPNS0_15H264DecoderTypeEj", hk_unreg, true) \
    X("_ZN2nn5codec28SubmitH264DecoderInputBufferEPmPNS0_15H264DecoderTypeEPKvmNS_8Time" \
      "SpanEb", hk_submit, true) \
    X("_ZN2nn5codec29AcquireAv1DecoderOutputBufferEPjPNS_2gs16NativeSyncHandleEPNS0_14A" \
      "v1DecoderTypeE", hk_acquire, true) \
    X("_ZN2nn5codec29AcquireVp8DecoderOutputBufferEPjPNS_2gs16NativeSyncHandleEPNS0_14V" \
      "p8DecoderTypeE", hk_acquire, true) \
    X("_ZN2nn5codec29CalculateAv1DecoderWorkBufferEPmS1_mtt", hk_work, true) \
    X("_ZN2nn5codec29CalculateVp8DecoderWorkBufferEPmS1_mtt", hk_work, true) \
    X("_ZN2nn5codec29ReadDecoderOutputImageRgbaHdrEPKNS0_25VideoDecoderImagePoolTypeEjt" \
      "tttPvmm", hk_read_hdr, true) \
    X("_ZN2nn5codec29ReleaseAv1DecoderOutputBufferEPNS0_14Av1DecoderTypeEjNS_2gs16Nativ" \
      "eSyncHandleE", hk_release, true) \
    X("_ZN2nn5codec29ReleaseVp8DecoderOutputBufferEPNS0_14Vp8DecoderTypeEjNS_2gs16Nativ" \
      "eSyncHandleE", hk_release, true) \
    X("_ZN2nn5codec30AcquireH264DecoderOutputBufferEPjPNS_2gs16NativeSyncHandleEPNS0_15" \
      "H264DecoderTypeE", hk_acquire, true) \
    X("_ZN2nn5codec30CalculateH264DecoderWorkBufferEPmS1_mtt", hk_work, true) \
    X("_ZN2nn5codec30ReleaseH264DecoderOutputBufferEPNS0_15H264DecoderTypeEjNS_2gs16Nat" \
      "iveSyncHandleE", hk_release, true) \
    X("_ZN2nn5codec31InitializeDecoderAliasImagePoolEPNS0_25VideoDecoderImagePoolTypeEN" \
      "S_2gs17NativeImageHandleEj", hk_pool_alias, true) \
    X("_ZN2nn5codec33GetAv1DecoderSubmissionReadyEventEPPNS_2os15SystemEventTypeEPNS0_1" \
      "4Av1DecoderTypeE", hk_event, true) \
    X("_ZN2nn5codec33GetVp8DecoderSubmissionReadyEventEPPNS_2os15SystemEventTypeEPNS0_1" \
      "4Vp8DecoderTypeE", hk_event, true) \
    X("_ZN2nn5codec34GetH264DecoderSubmissionReadyEventEPPNS_2os15SystemEventTypeEPNS0_" \
      "15H264DecoderTypeE", hk_event, true) \
    X("_ZN2nn5codec34ReadDecoderOutputImageRgbaHdrFloatEPKNS0_25VideoDecoderImagePoolTy" \
      "peEjttttPvmm", hk_read_hdr, true) \
    X("_ZN2nn5codec35GetAv1DecoderOutputBufferPropertiesEPtS1_S1_S1_PNS_8TimeSpanEPbPNS" \
      "0_14Av1DecoderTypeEj", hk_props, true) \
    X("_ZN2nn5codec35GetVp8DecoderOutputBufferPropertiesEPtS1_S1_S1_PNS_8TimeSpanEPbPNS" \
      "0_14Vp8DecoderTypeEj", hk_props, true) \
    X("_ZN2nn5codec36GetDecoderImagePoolNativeImageHandleEPKNS0_25VideoDecoderImagePool" \
      "TypeEj", hk_pool_native, true) \
    X("_ZN2nn5codec36GetH264DecoderOutputBufferPropertiesEPtS1_S1_S1_PNS_8TimeSpanEPbPN" \
      "S0_15H264DecoderTypeEj", hk_props, true) \
    X("_ZN2nn5codec36SubmitEncryptedAv1DecoderInputBufferEPmPNS0_14Av1DecoderTypeEPKNS0" \
      "_18EncryptionPropertyEPKvmNS_8TimeSpanEb", hk_submit_encrypted, true) \
    X("_ZN2nn5codec36SubmitEncryptedVp8DecoderInputBufferEPmPNS0_14Vp8DecoderTypeEPKNS0" \
      "_18EncryptionPropertyEPKvmNS_8TimeSpanEb", hk_submit_encrypted, true) \
    X("_ZN2nn5codec36SubmitEncryptedVp9DecoderInputBufferEPmPNS0_14Vp9DecoderTypeEPKNS0" \
      "_18EncryptionPropertyEPKvmNS_8TimeSpanEb", hk_submit_encrypted, true) \
    X("_ZN2nn5codec37SubmitEncryptedH264DecoderInputBufferEPmPNS0_15H264DecoderTypeEPKN" \
      "S0_18EncryptionPropertyEPKvmNS_8TimeSpanEb", hk_submit_encrypted, true) \
    X("_ZN2nn6syncpt3sdk21TryWaitSyncPointEventEPKNS1_18SyncPointEventTypeE" \
      "", hk_spt_trywait, true) \


#define X_DEF(n, f, o) {n, FN(f)},
#define X_OPT(n, f, o) o,

const O2nHookDef g_o2n_vdec_hooks[] = {VD_HOOKS(X_DEF)};
const bool g_o2n_vdec_hook_optional[] = {VD_HOOKS(X_OPT)};
const uint32_t g_o2n_vdec_hook_count = O2N_ARRAY_SIZE(g_o2n_vdec_hooks);
_Static_assert(O2N_ARRAY_SIZE(g_o2n_vdec_hooks) == O2N_ARRAY_SIZE(g_o2n_vdec_hook_optional),
               "one flag per hook");

#define SYM(n, field) {n, (uint16_t)__builtin_offsetof(O2nVdecSdk, field), false, false}
#define SYM_OPT(n, field) {n, (uint16_t)__builtin_offsetof(O2nVdecSdk, field), false, true}

const O2nHookSym g_o2n_vdec_syms[] = {
    SYM("_ZN2nn2os17CreateSystemEventEPNS0_15SystemEventTypeENS0_14EventClearModeEb",
        create_system_event),
    SYM("_ZN2nn2os17SignalSystemEventEPNS0_15SystemEventTypeE", signal_system_event),
    SYM("_ZN2nn2os16ClearSystemEventEPNS0_15SystemEventTypeE", clear_system_event),
    SYM("_ZN2nn2os18DestroySystemEventEPNS0_15SystemEventTypeE", destroy_system_event),
    SYM("_ZN2nn2os25InitializeMultiWaitHolderEPNS0_19MultiWaitHolderTypeEPNS0_15SystemEventTy"
        "peE",
        holder_system_event),
    SYM("_ZN2nn2os18TryWaitSystemEventEPNS0_15SystemEventTypeE", trywait_system_event),
    SYM("_ZN2nn2os12CreateThreadEPNS0_10ThreadTypeEPFvPvES3_S3_mi", create_thread),
    SYM("_ZN2nn2os11StartThreadEPNS0_10ThreadTypeE", start_thread),
    SYM_OPT("_ZN2nn2os13SetThreadNameEPNS0_10ThreadTypeEPKc", set_thread_name),
};
const uint32_t g_o2n_vdec_sym_count = O2N_ARRAY_SIZE(g_o2n_vdec_syms);
