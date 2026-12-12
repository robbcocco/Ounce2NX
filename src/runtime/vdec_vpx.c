/*
 * The nn::codec decoder's worker (vdec_priv.h): a libnx thread that takes
 * the decoders' queued packets in turn, decodes them with libvpx (its
 * threads and frame buffers as the movie decoder's, vpx_glue.h), converts
 * each picture to NV12 and hands it to the protocol core. It also makes and
 * frees all of the decoder's memory, for the game threads that ask
 * (requests): input slots, pictures, and everything at Finalize.
 */
#include <malloc.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>

#include "o2n/arena.h"
#include "o2n/log.h"
#include "o2n/yuv.h"
#include "vdec_priv.h"
#include "vpx_glue.h"

#include "vpx/vp8dx.h"
#include "vpx/vpx_decoder.h"

/* libvpx's stack need on this build is not measured: as the movie decoder's
   worker. From the newlib heap. */
#define WORKER_STACK (1u << 20)
#define WORKER_PRIO 0x2C /* the game's default thread priority */
#define WORKER_CORES 0x7
#define REPORT_PACKETS 600
#define IN_MIN (64u << 10)

static const char *const k_codec[] = {"VP8", "VP9", "H.264", "AV1"};

static Thread g_worker;
static vpx_codec_ctx_t g_vpx[VD_MAX_DEC];
static bool g_vpx_on[VD_MAX_DEC];
static O2nVpxFbSet g_fbs[VD_MAX_DEC];

enum {
    W_ONCE_DECODE = 1u << 0,
    W_ONCE_FORMAT = 1u << 1,
    W_ONCE_NOMEM = 1u << 2,
    W_ONCE_SIZE = 1u << 3,
};

static uint64_t now_ns(void)
{
    return armTicksToNs(armGetSystemTick());
}

/* Big blocks from the GPU arena, else the newlib heap. */
static void *mem_alloc(size_t n)
{
    void *p = o2n_gpu_arena_alloc(64, n);
    return p ? p : malloc(n);
}

static void mem_free(void *p)
{
    if (!p) {
        return;
    }
    if (o2n_gpu_arena_owns(p)) {
        o2n_gpu_arena_free(p);
    } else {
        free(p);
    }
}

/* --- pictures -------------------------------------------------------------------- */

/* A free picture of at least need bytes, referenced for the caller; -1 when
   there is none (logged once per decoder). */
static int frame_get(VdDec *d, uint32_t need)
{
    o2n_spin_lock(&g_vd.lk);
    int pick = -1;
    for (int i = 0; i < VD_MAX_FRAMES && pick < 0; i++) {
        if (!g_vd.frm[i].refs && g_vd.frm[i].mem && g_vd.frm[i].cap >= need) {
            pick = i;
        }
    }
    for (int i = 0; i < VD_MAX_FRAMES && pick < 0; i++) {
        if (!g_vd.frm[i].refs && !g_vd.frm[i].mem) {
            pick = i;
        }
    }
    for (int i = 0; i < VD_MAX_FRAMES && pick < 0; i++) {
        if (!g_vd.frm[i].refs) {
            pick = i;
        }
    }
    if (pick >= 0) {
        g_vd.frm[pick].refs = 1;
    }
    o2n_spin_unlock(&g_vd.lk);
    if (pick < 0) {
        if (!(d->once & W_ONCE_NOMEM)) {
            d->once |= W_ONCE_NOMEM;
            O2N_ERR("vdec: decoder %u: all %u pictures are in use: a picture is dropped",
                    d->key & 0xff, VD_MAX_FRAMES);
        }
        return -1;
    }
    /* A referenced picture is in no buffer: no game thread reads it. */
    VdFrame *f = &g_vd.frm[pick];
    if (f->cap < need) {
        mem_free(f->mem);
        uint8_t *m = mem_alloc(need);
        o2n_spin_lock(&g_vd.lk);
        f->mem = m;
        f->cap = m ? need : 0;
        if (!m) {
            f->refs = 0;
        }
        o2n_spin_unlock(&g_vd.lk);
        if (!m) {
            if (!(d->once & W_ONCE_NOMEM)) {
                d->once |= W_ONCE_NOMEM;
                O2N_ERR("vdec: decoder %u: no memory for a picture of %u bytes: dropped",
                        d->key & 0xff, need);
            }
            return -1;
        }
    }
    return pick;
}

static size_t frames_in_use(uint32_t *n)
{
    size_t bytes = 0;
    *n = 0;
    for (int i = 0; i < VD_MAX_FRAMES; i++) {
        if (g_vd.frm[i].mem) {
            (*n)++;
            bytes += g_vd.frm[i].cap;
        }
    }
    return bytes;
}

/* --- libvpx ------------------------------------------------------------------------ */

static void codec_close(uint32_t k)
{
    if (g_vpx_on[k]) {
        vpx_codec_destroy(&g_vpx[k]);
        g_vpx_on[k] = false;
    }
    o2n_vpx_fb_unuse(&g_fbs[k]);
}

static bool codec_open(VdDec *d, uint32_t k)
{
    const char *name = k_codec[d->codec];
    vpx_codec_dec_cfg_t cfg = {.threads = O2N_VPX_THREADS, .w = d->w, .h = d->h};
    vpx_codec_iface_t *iface = d->codec == VD_VP8 ? vpx_codec_vp8_dx() : vpx_codec_vp9_dx();
    vpx_codec_err_t e = vpx_codec_dec_init(&g_vpx[k], iface, &cfg, 0);
    if (e) {
        O2N_ERR("vdec: decoder %u: libvpx cannot make a %s decoder: %s", d->key & 0xff, name,
                vpx_codec_err_to_string(e));
        return false;
    }
    if (d->codec == VD_VP9) {
        g_fbs[k].who = "vdec";
        g_fbs[k].k = d->key & 0xff;
        e = vpx_codec_set_frame_buffer_functions(&g_vpx[k], o2n_vpx_get_fb, o2n_vpx_release_fb,
                                                 &g_fbs[k]);
        if (e) {
            O2N_ERR("vdec: decoder %u: libvpx frame buffer callbacks: %s; its own allocation "
                    "is used",
                    d->key & 0xff, vpx_codec_err_to_string(e));
        }
        vpx_codec_control(&g_vpx[k], VP9D_SET_ROW_MT, 1);
        vpx_codec_control(&g_vpx[k], VP9D_SET_LOOP_FILTER_OPT, 1);
    }
    g_vpx_on[k] = true;
    O2N_INFO("vdec: decoder %u: libvpx %s, %s decoder, %d threads", d->key & 0xff,
             vpx_codec_version_str(), name, O2N_VPX_THREADS);
    return true;
}

static void report(VdDec *d, uint32_t k, const char *when)
{
    uint64_t n = d->dec_n ? d->dec_n : 1;
    uint32_t nf;
    o2n_spin_lock(&g_vd.lk);
    size_t fb = frames_in_use(&nf);
    o2n_spin_unlock(&g_vd.lk);
    O2N_INFO_LONG("vdec: %s decoder %u%s: %lu packets: libvpx %lu.%02lu ms a packet (longest "
                  "%lu ms), to NV12 %lu.%02lu ms; %lu without a picture; %u frame buffers (%lu "
                  "MiB), %u pictures (%lu MiB); the game has read out %u pictures (%u of them "
                  "black: no picture to read); properties asked for before the picture %u times",
                  k_codec[d->codec], d->key & 0xff, when, (unsigned long)d->dec_n,
                  (unsigned long)(d->dec_ns / n / 1000000),
                  (unsigned long)(d->dec_ns / n / 10000 % 100),
                  (unsigned long)(d->dec_max / 1000000), (unsigned long)(d->cvt_ns / n / 1000000),
                  (unsigned long)(d->cvt_ns / n / 10000 % 100), (unsigned long)d->nopic,
                  o2n_vpx_fb_count(&g_fbs[k]), (unsigned long)(g_fbs[k].bytes >> 20), nf,
                  (unsigned long)(fb >> 20), __atomic_load_n(&g_vd.reads, __ATOMIC_RELAXED),
                  __atomic_load_n(&g_vd.reads_black, __ATOMIC_RELAXED),
                  __atomic_load_n(&d->props_early, __ATOMIC_RELAXED));
}

/* One packet through the codec; its picture (the last the packet gave) to
   the core. */
static void decode_one(VdDec *d, uint32_t k, uint32_t slot, const O2nVdPacket *p, uint32_t epoch,
                       bool reopen)
{
    if (reopen) {
        codec_close(k); /* a new stream starts at the next key frame */
    }
    uint32_t pic = O2N_VD_NO_PIC;
    uint16_t pw = 0, ph = 0;
    if (p->size && (g_vpx_on[k] || codec_open(d, k))) {
        uint64_t t0 = now_ns();
        vpx_image_t *last = NULL;
        if (vpx_codec_decode(&g_vpx[k], d->in[slot], (unsigned)p->size, NULL, 0)) {
            if (!(d->once & W_ONCE_DECODE)) {
                d->once |= W_ONCE_DECODE;
                const char *det = vpx_codec_error_detail(&g_vpx[k]);
                O2N_ERR("vdec: decoder %u: %s decode error (first case, %lu bytes): %s %s",
                        d->key & 0xff, k_codec[d->codec], (unsigned long)p->size,
                        vpx_codec_error(&g_vpx[k]), det ? det : "");
            }
        } else {
            vpx_codec_iter_t it = NULL;
            vpx_image_t *im;
            while ((im = vpx_codec_get_frame(&g_vpx[k], &it))) {
                last = im;
            }
        }
        uint64_t t1 = now_ns();
        d->dec_n++;
        d->dec_ns += t1 - t0;
        if (t1 - t0 > d->dec_max) {
            d->dec_max = t1 - t0;
        }
        if (last && last->fmt != VPX_IMG_FMT_I420) {
            if (!(d->once & W_ONCE_FORMAT)) {
                d->once |= W_ONCE_FORMAT;
                O2N_ERR("vdec: decoder %u: picture format 0x%x is not 8-bit 4:2:0: no picture",
                        d->key & 0xff, last->fmt);
            }
            last = NULL;
        }
        if (last && (last->d_w > 0xffff || last->d_h > 0xffff)) {
            last = NULL;
        }
        if (last) {
            if ((last->d_w != d->w || last->d_h != d->h) && !(d->once & W_ONCE_SIZE)) {
                d->once |= W_ONCE_SIZE;
                O2N_INFO("vdec: decoder %u: pictures are %ux%u (made for %ux%u)", d->key & 0xff,
                         last->d_w, last->d_h, d->w, d->h);
            }
            int fi = frame_get(d, (uint32_t)o2n_nv12_size((int)last->d_w, (int)last->d_h));
            if (fi >= 0) {
                VdFrame *f = &g_vd.frm[fi];
                o2n_i420_to_nv12(last->planes[0], last->stride[0], last->planes[1],
                                 last->stride[1], last->planes[2], last->stride[2],
                                 (int)last->d_w, (int)last->d_h, f->mem, (int)last->d_w,
                                 (int)last->d_h);
                pw = (uint16_t)last->d_w;
                ph = (uint16_t)last->d_h;
                f->w = pw;
                f->h = ph;
                f->bt709 = last->cs == VPX_CS_BT_709 || (last->cs == VPX_CS_UNKNOWN && ph >= 720);
                f->full = last->range == VPX_CR_FULL_RANGE;
                pic = (uint32_t)fi;
                d->cvt_ns += now_ns() - t1;
            }
        } else {
            d->nopic++;
        }
    }
    O2nVdFilled f = {.n = 0};
    O2nVdDropped drop = {.n = 0};
    o2n_spin_lock(&g_vd.lk);
    uint64_t before = d->c.pictures;
    int ev = o2n_vd_done(&d->c, epoch, pic, pw, ph, p->ts, p->eos, &f, &drop);
    bool post = vd_apply(d, &f, &drop, ev, false);
    bool first = !before && d->c.pictures;
    o2n_spin_unlock(&g_vd.lk);
    if (post) {
        vd_wake_notifier();
    }
    if (first) {
        O2N_INFO("vdec: %s decoder %u: first picture %ux%u", k_codec[d->codec], d->key & 0xff,
                 pw, ph);
    }
    if (p->eos) {
        O2N_INFO("vdec: %s decoder %u: end of stream after %lu packets", k_codec[d->codec],
                 d->key & 0xff, (unsigned long)d->dec_n);
    }
    if (d->dec_n && d->dec_n % REPORT_PACKETS == 0) {
        report(d, k, "");
    }
}

/* --- requests ------------------------------------------------------------------------ */

static bool any_decoder(void)
{
    for (int k = 0; k < VD_MAX_DEC; k++) {
        if (g_vd.dec[k].key) {
            return true;
        }
    }
    return false;
}

static void do_request(VdDec *d, uint32_t k, uint32_t req)
{
    bool ok = true;
    if (req == VD_REQ_GROW) {
        uint32_t s = d->req_slot;
        uint64_t want = d->req_size;
        if (s < O2N_VD_HOLD && d->in_cap[s] < want) {
            uint64_t cap = (want + want / 4 + 0xfff) & ~0xfffull;
            cap = cap < IN_MIN ? IN_MIN : cap;
            uint8_t *m = mem_alloc(cap);
            if (m) {
                o2n_spin_lock(&g_vd.lk);
                uint8_t *old = d->in[s];
                d->in[s] = m;
                d->in_cap[s] = (uint32_t)cap;
                o2n_spin_unlock(&g_vd.lk);
                mem_free(old);
            } else {
                ok = false;
            }
        }
    } else if (req == VD_REQ_FREE) {
        report(d, k, " finalized");
        codec_close(k);
        o2n_vpx_fb_free_all(&g_fbs[k]);
        uint8_t *in[O2N_VD_HOLD];
        o2n_spin_lock(&g_vd.lk);
        O2nVdDropped drop = {.n = 0};
        for (uint32_t b = 0; b < O2N_VD_BUFS; b++) {
            if (d->c.buf[b].pic != O2N_VD_NO_PIC) { /* 32 buffers + 4 waiting fit */
                drop.pic[drop.n++] = d->c.buf[b].pic;
            }
        }
        for (uint32_t h = 0; h < d->c.nheld; h++) {
            drop.pic[drop.n++] = d->c.held[h].pic;
        }
        for (uint32_t i = 0; i < drop.n; i++) {
            uint32_t p = drop.pic[i];
            if (p < VD_MAX_FRAMES && g_vd.frm[p].refs) {
                g_vd.frm[p].refs--;
            }
        }
        o2n_vd_init(&d->c);
        memcpy(in, d->in, sizeof(in));
        memset(d->in, 0, sizeof(d->in));
        memset(d->in_cap, 0, sizeof(d->in_cap));
        d->ev_pend = false;
        d->key = 0;
        /* With no decoder left, the pictures' memory goes too. */
        uint8_t *mem[VD_MAX_FRAMES];
        uint32_t nmem = 0;
        if (!any_decoder()) {
            for (int i = 0; i < VD_MAX_FRAMES; i++) {
                if (!g_vd.frm[i].refs && g_vd.frm[i].mem) {
                    mem[nmem++] = g_vd.frm[i].mem;
                    g_vd.frm[i].mem = NULL;
                    g_vd.frm[i].cap = 0;
                }
            }
        }
        o2n_spin_unlock(&g_vd.lk);
        for (int i = 0; i < O2N_VD_HOLD; i++) {
            mem_free(in[i]);
        }
        for (uint32_t i = 0; i < nmem; i++) {
            mem_free(mem[i]);
        }
        if (nmem) {
            /* The last decoder is gone: its pictures and libvpx's frame
               buffers (about 64 MiB for a 1440p movie) go back to the
               system as far as they lie at the arena's end. */
            o2n_gpu_arena_trim();
        }
    }
    __atomic_store_n(&d->req_ok, ok ? 1u : 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&d->req, 0, __ATOMIC_RELEASE);
    svcSignalToAddress(&d->req, SignalType_Signal, 0, -1);
}

static void worker_main(void *arg)
{
    (void)arg;
    for (;;) {
        uint32_t seq = __atomic_load_n(&g_vd.work, __ATOMIC_ACQUIRE);
        bool did = false;
        /* Requests first, then one packet per decoder per round. */
        for (uint32_t k = 0; k < VD_MAX_DEC; k++) {
            VdDec *d = &g_vd.dec[k];
            uint32_t req = __atomic_load_n(&d->req, __ATOMIC_ACQUIRE);
            if (req) {
                do_request(d, k, req);
                did = true;
                continue;
            }
            uint32_t slot = 0, epoch = 0;
            O2nVdPacket p;
            bool reopen = false;
            o2n_spin_lock(&g_vd.lk);
            bool ok = d->key && !d->quit && o2n_vd_take(&d->c, &slot, &p, &epoch, &reopen);
            o2n_spin_unlock(&g_vd.lk);
            if (ok) {
                decode_one(d, k, slot, &p, epoch, reopen);
                did = true;
            }
        }
        if (!did) {
            svcWaitForAddress(&g_vd.work, ArbitrationType_WaitIfEqual, (s32)seq, -1);
        }
    }
}

bool vd_worker_start(void)
{
    Result rc = threadCreate(&g_worker, worker_main, NULL, NULL, WORKER_STACK, WORKER_PRIO, -2);
    if (R_SUCCEEDED(rc)) {
        svcSetThreadCoreMask(g_worker.handle, -3, WORKER_CORES);
        rc = threadStart(&g_worker);
        if (R_FAILED(rc)) {
            threadClose(&g_worker);
        }
    }
    if (R_FAILED(rc)) {
        O2N_ERR("vdec: decoder worker thread: 0x%x; nn::codec movies cannot play", rc);
        return false;
    }
    __atomic_store_n(&g_vd.worker_up, true, __ATOMIC_RELEASE);
    return true;
}

bool o2n_vdec_start(void)
{
    uint8_t *scratch = malloc(O2N_YUV_SELFTEST_BYTES);
    size_t bad = scratch ? o2n_yuv_selftest(scratch) : 0;
    free(scratch);
    if (bad) {
        O2N_ERR("vdec: picture conversion self-test: the fast path differs at byte %lu",
                (unsigned long)(bad - 1));
    }
    bool ok = vd_worker_start();
    if (ok) {
        O2N_INFO("vdec: nn::codec decoder worker up (priority 0x%x, cores 0x%x, %d libvpx "
                 "threads); picture conversion self-test %s",
                 WORKER_PRIO, WORKER_CORES, O2N_VPX_THREADS, bad ? "FAILED" : "ok");
    }
    return ok;
}
