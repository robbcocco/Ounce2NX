/*
 * NVN virtual memory pools on the Switch 1's GPU address space (service
 * thread). A virtual pool (NVN_POOL_VIRTUAL) is a GPU address range with no
 * memory; nvnMemoryPoolMapVirtual maps pages of physical pools into it and
 * out again, and the game may swap the memory behind a range while textures
 * made in it keep their GPU addresses. That is what the GPU's page table
 * does, so it is done there:
 *
 *  - the pool gets a range of deko3d's GPU address space of its own, reserved
 *    sparse (unmapped pages read 0, writes to them are dropped) at its first
 *    use;
 *  - each request maps the physical pages at their place in the range: an
 *    nvmap handle over that part of the physical pool's memory, mapped at a
 *    fixed address (deko3d maps its code segment the same way) as pitch
 *    memory, as deko3d maps a memory block's own address: the game's
 *    addresses (buffers, copies) and linear textures read their data as it
 *    lies. Mapped as generic 16Bx2 the GPU sees linear data reordered;
 *  - a texture in the pool gets a deko3d image whose GPU address is in one
 *    of the pool's ranges (deko3d makes images only on its memory blocks:
 *    the image is made on a small carrier block and its address replaced,
 *    see vtex). As deko3d gives each memory block a generic mapping for
 *    block-linear images and one more whose kind it changes per depth
 *    image, the pool gets those two ranges too, with every run mapped there
 *    again, at its first texture of each sort (xrange): block-linear
 *    textures point into the generic range, depth textures into the depth
 *    range, where their pages get their kind (rekind). Colour textures,
 *    which may alias a depth texture's memory, never see a depth kind.
 *
 * deko3d has no API for its address space; it is found in the device as
 * deko3d 0.5.0 lays it out and checked before use (dev_as). Whether all of
 * this works on the console is what the boot self-test checks
 * (nvn_selftest.c, vpool_test); when it does not, a virtual pool can still
 * be aliased onto a physical pool mapped whole into it (alias_*), which
 * gives the pool storage but not a later swap.
 */

#include <switch.h>

#include <stdlib.h>
#include <string.h>

#include "nvn_priv.h"
#include "o2n/gfx.h"
#include "o2n/log.h"
#include "o2n/nvn_vmap.h"

#define ONCE_AT(level, ...)                                                                        \
    do {                                                                                           \
        static bool once_;                                                                         \
        if (!once_) {                                                                              \
            once_ = true;                                                                          \
            level(__VA_ARGS__);                                                                    \
        }                                                                                          \
    } while (0)
#define ONCE(...) ONCE_AT(O2N_ERR, __VA_ARGS__)
#define ONCE_INFO(...) ONCE_AT(O2N_INFO, __VA_ARGS__)

static const Result k_fail = MAKERESULT(Module_Libnx, LibnxError_BadInput);

/* deko3d 0.5.0 (dk_device.h): class Device { DkDeviceMaker m_maker; mutable
   NvAddressSpace m_addrSpace; ... }, no virtual functions. */
#define AS_OFFSET ((sizeof(DkDeviceMaker) + _Alignof(NvAddressSpace) - 1) & ~(_Alignof(NvAddressSpace) - 1))
/* deko3d 0.5.0 (dk_image.h): ImageLayout::m_memKind, Image::m_iova. */
#define LAYOUT_KIND 37u
#define IMAGE_IOVA 64u
_Static_assert(sizeof(DkImageLayout) >= 64 && sizeof(DkImage) >= IMAGE_IOVA + 8, "deko3d image");

#define KIND_PITCH 0x00u
#define KIND_GENERIC 0xfeu

/* The pool's ranges besides its own (pitch): block-linear images, depth
   images. */
enum { XR_GENERIC, XR_DEPTH, XR_N };
static const char *const k_xr_name[XR_N] = {"block-linear", "depth"};

typedef struct {
    O2nVmapRun r;
    NvMap map;       /* over the physical pages of the run */
    bool xmap[XR_N]; /* also mapped in that range of the pool */
    /* Not mapped yet: its physical pages are not all committed (lazy memory
       or given back, o2n/giveback.h) and the CPU may not touch them, so it
       is mapped, a window at a time, when a texture or buffer there needs
       it (o2n_nvn_vpool_ensure). */
    bool pending;
} VpRun;

struct NvnVPool {
    uint64_t span; /* bytes reserved: the pool's size in whole pages */
    bool sparse;
    uint64_t xgpu[XR_N]; /* the other ranges (0: none yet) */
    VpRun *run;
    uint32_t n, cap;
    uint32_t textures;
    uint32_t rekinded; /* depth textures whose pages got their kind */
    /* Each page's kind in the depth range as rekind gave it, 0 for generic,
       not mapped there or not known (dkind_note); NULL until the first
       rekind. */
    uint8_t *dkind;
};

uint8_t g_nvn_vp_mode;
uint8_t g_nvn_vp_rekind;

static NvAddressSpace *g_as;
static bool g_as_checked;
static DkMemBlock g_carrier;
static uint64_t g_requests;
static uint32_t g_deferred;

/* --- deko3d's address space ---------------------------------------------------- */

static NvAddressSpace *dev_as(void)
{
    if (g_as_checked) {
        return g_as;
    }
    if (!g_nvn.dev) {
        return NULL;
    }
    g_as_checked = true;
    NvAddressSpace *as = (NvAddressSpace *)((uint8_t *)g_nvn.dev + AS_OFFSET);
    nvioctl_va_region reg[2];
    memset(reg, 0, sizeof(reg));
    if (!as->has_init || as->page_size != O2N_VMAP_PAGE || as->fd == UINT32_MAX ||
        R_FAILED(nvioctlNvhostAsGpu_GetVARegions(as->fd, reg))) {
        O2N_ERR("NVN: deko3d's GPU address space is not where deko3d 0.5.0 keeps it (init %d, "
                "page 0x%x); virtual memory pools get no GPU range",
                (int)as->has_init, (unsigned)as->page_size);
        return NULL;
    }
    ONCE_INFO("NVN: GPU address space: 0x%lx pages of 0x%x at 0x%lx, 0x%lx pages of 0x%x at "
              "0x%lx (virtual memory pools take their ranges from it)",
              (unsigned long)reg[0].pages, (unsigned)reg[0].page_size,
              (unsigned long)reg[0].offset, (unsigned long)reg[1].pages,
              (unsigned)reg[1].page_size, (unsigned long)reg[1].offset);
    g_as = as;
    return as;
}

static void idle_queues(void)
{
    for (int i = 0; i < NVN_MAX_QUEUES; i++) {
        if (g_nvn.queues[i].q) {
            dkQueueWaitIdle(g_nvn.queues[i].q);
        }
    }
}

void o2n_nvn_vpool_device_reset(void)
{
    if (g_carrier) {
        dkMemBlockDestroy(g_carrier);
        g_carrier = NULL;
    }
    g_as = NULL;
    g_as_checked = false;
}

/* --- ranges and runs ------------------------------------------------------------ */

uint32_t o2n_nvn_vpool_reserve(uint32_t slot)
{
    NvnPoolHost *h = &g_nvn.pools[slot - 1];
    if (g_nvn_vp_mode == 2) {
        /* No range: the pool waits for a whole-pool mapping to alias. */
        ONCE_INFO("NVN: virtual memory pool %u gets no GPU range (the boot self-test found GPU "
                  "page mapping not working): it has memory only once a physical pool is "
                  "mapped into it whole",
                  slot);
        return k_fail;
    }
    NvAddressSpace *as = dev_as();
    if (!as || !h->size || h->size > (64ull << 30)) {
        __atomic_store_n(&h->state, 2, __ATOMIC_RELEASE);
        return k_fail;
    }
    struct NvnVPool *vp = calloc(1, sizeof(*vp));
    if (!vp) {
        __atomic_store_n(&h->state, 2, __ATOMIC_RELEASE);
        return k_fail;
    }
    vp->span = (h->size + O2N_VMAP_PAGE - 1) & ~(O2N_VMAP_PAGE - 1);
    iova_t iova = 0;
    Result rc = nvAddressSpaceAlloc(as, true, vp->span, &iova);
    vp->sparse = R_SUCCEEDED(rc);
    if (R_FAILED(rc)) {
        Result rc2 = nvAddressSpaceAlloc(as, false, vp->span, &iova);
        if (R_FAILED(rc2)) {
            O2N_ERR("NVN: virtual memory pool %u: no GPU range of 0x%lx bytes (sparse 0x%x, plain "
                    "0x%x)",
                    slot, (unsigned long)vp->span, rc, rc2);
            free(vp);
            __atomic_store_n(&h->state, 2, __ATOMIC_RELEASE);
            return k_fail;
        }
        O2N_ERR("NVN: virtual memory pool %u: a sparse GPU range was refused (0x%x); a plain one "
                "is used, and the GPU faults on its pages that are not mapped",
                slot, rc);
    }
    h->vp = vp;
    h->mb = NULL;
    h->gpu = iova;
    o2n_nvn_gpu_span_add(slot, iova, h->size, 0);
    __atomic_store_n(&h->state, 1, __ATOMIC_RELEASE);
    O2N_INFO("NVN: virtual memory pool %u: GPU range 0x%lx..0x%lx (%s); MapVirtual maps pages "
             "into it",
             slot, (unsigned long)iova, (unsigned long)(iova + vp->span),
             vp->sparse ? "sparse" : "plain");
    return 0;
}

/* Notes kind for the pages of [lo, hi) in the pool's depth range: only
   whole pages inside for a kind, every page touched for 0 (a mapping made
   or taken away there leaves generic pages or none). */
static void dkind_note(struct NvnVPool *vp, uint64_t lo, uint64_t hi, uint8_t kind)
{
    uint64_t n = vp->span / O2N_VMAP_PAGE;
    if (!vp->dkind) {
        if (!kind) {
            return; /* nothing noted yet: every page is 0 */
        }
        vp->dkind = calloc(n, 1);
        if (!vp->dkind) {
            return;
        }
    }
    uint64_t a = kind ? (lo + O2N_VMAP_PAGE - 1) / O2N_VMAP_PAGE : lo / O2N_VMAP_PAGE;
    uint64_t b = kind ? hi / O2N_VMAP_PAGE : (hi + O2N_VMAP_PAGE - 1) / O2N_VMAP_PAGE;
    for (b = b < n ? b : n; a < b; a++) {
        vp->dkind[a] = kind;
    }
}

static void unmap_at(uint64_t gpu)
{
    Result rc = nvAddressSpaceUnmap(g_as, gpu);
    if (R_FAILED(rc)) {
        O2N_ERR("NVN: unmapping GPU pages at 0x%lx failed: 0x%x", (unsigned long)gpu, rc);
    }
}

static void run_unmap(NvnPoolHost *v, struct NvnVPool *vp, uint32_t i)
{
    VpRun *e = &vp->run[i];
    dkind_note(vp, e->r.voff, e->r.voff + e->r.size, 0);
    if (e->pending) {
        vp->run[i] = vp->run[vp->n - 1];
        vp->n--;
        __atomic_sub_fetch(&v->vpend, 1, __ATOMIC_RELEASE);
        __atomic_sub_fetch(&g_nvn_vp_runs, 1, __ATOMIC_RELAXED);
        return;
    }
    if (g_as) {
        unmap_at(v->gpu + e->r.voff);
        for (int x = 0; x < XR_N; x++) {
            if (e->xmap[x]) {
                unmap_at(vp->xgpu[x] + e->r.voff);
            }
        }
    }
    nvMapClose(&e->map);
    vp->run[i] = vp->run[vp->n - 1];
    vp->n--;
    __atomic_sub_fetch(&g_nvn_vp_runs, 1, __ATOMIC_RELAXED);
}

/* Maps run e into range x of the pool too, as generic 16Bx2 (a depth
   texture in the depth range changes its own pages' kind). A failure is
   logged; textures over the run then fall back (tex_gpu). */
static void xmap_run(uint32_t vslot, NvnPoolHost *v, struct NvnVPool *vp, VpRun *e, int x)
{
    Result res = nvAddressSpaceMapFixed(g_as, nvMapGetHandle(&e->map),
                                        !o2n_nvn_pool_gpu_uncached(v->flags), NvKind_Generic_16BX2,
                                        vp->xgpu[x] + e->r.voff);
    e->xmap[x] = R_SUCCEEDED(res);
    if (!e->xmap[x]) {
        O2N_ERR("NVN: virtual memory pool %u: mapping 0x%lx bytes into its %s range failed: 0x%x",
                vslot, (unsigned long)e->r.size, k_xr_name[x], res);
    }
}

static bool run_room(struct NvnVPool *vp)
{
    if (vp->n < vp->cap) {
        return true;
    }
    uint32_t cap = vp->cap ? vp->cap * 2 : 8;
    VpRun *nr = realloc(vp->run, cap * sizeof(*nr));
    if (!nr) {
        return false;
    }
    vp->run = nr;
    vp->cap = cap;
    return true;
}

/* Records run r as pending: nothing is committed or mapped yet. */
static uint32_t run_pending(NvnPoolHost *v, struct NvnVPool *vp, const O2nVmapRun *r)
{
    if (!run_room(vp)) {
        return k_fail;
    }
    VpRun *e = &vp->run[vp->n];
    memset(e, 0, sizeof(*e));
    e->r = *r;
    e->pending = true;
    vp->n++;
    __atomic_add_fetch(&v->vpend, 1, __ATOMIC_RELEASE);
    __atomic_add_fetch(&g_nvn_vp_runs, 1, __ATOMIC_RELAXED);
    return 0;
}

static uint32_t run_map(uint32_t vslot, NvnPoolHost *v, struct NvnVPool *vp, const O2nVmapRun *r)
{
    NvAddressSpace *as = dev_as();
    NvnPoolHost *p = &g_nvn.pools[r->pslot - 1];
    if (!as) {
        return k_fail;
    }
    if (r->size > 0xFFFF0000ull) {
        /* nvmap handles are sized in 32 bits. */
        ONCE("NVN: virtual memory pool %u: a mapping of 0x%lx bytes is larger than one nvmap "
             "handle; refused",
             vslot, (unsigned long)r->size);
        return k_fail;
    }
    if (!run_room(vp)) {
        return k_fail;
    }
    uint8_t *cpu = p->cpu + r->poff;
    uint32_t rc = o2n_nvn_commit(p, r->pslot, (uint64_t)(uintptr_t)cpu, r->size);
    if (rc) {
        return rc;
    }
    /* No CPU line of the pages may be written back over what the GPU puts
       there later. */
    armDCacheFlush(cpu, r->size);
    VpRun *e = &vp->run[vp->n];
    memset(e, 0, sizeof(*e));
    e->r = *r;
    Result res = nvMapCreate(&e->map, cpu, (u32)r->size, (u32)O2N_VMAP_PAGE, NvKind_Pitch,
                             o2n_nvn_pool_cpu_cached(p->flags));
    if (R_FAILED(res)) {
        O2N_ERR("NVN: virtual memory pool %u: no nvmap handle over 0x%lx bytes of pool %u: 0x%x",
                vslot, (unsigned long)r->size, r->pslot, res);
        return k_fail;
    }
    res = nvAddressSpaceMapFixed(as, nvMapGetHandle(&e->map), !o2n_nvn_pool_gpu_uncached(v->flags),
                                 NvKind_Pitch, v->gpu + r->voff);
    if (R_FAILED(res)) {
        O2N_ERR("NVN: virtual memory pool %u: mapping 0x%lx bytes of pool %u at GPU 0x%lx failed: "
                "0x%x",
                vslot, (unsigned long)r->size, r->pslot, (unsigned long)(v->gpu + r->voff), res);
        nvMapClose(&e->map);
        return k_fail;
    }
    for (int x = 0; x < XR_N; x++) {
        if (vp->xgpu[x]) {
            xmap_run(vslot, v, vp, e, x);
        }
    }
    dkind_note(vp, r->voff, r->voff + r->size, 0); /* generic in the depth range */
    vp->n++;
    __atomic_add_fetch(&g_nvn_vp_runs, 1, __ATOMIC_RELAXED);
    return 0;
}

/* Takes [lo, hi) out of the pool's runs; the parts of a run outside it are
   mapped again (the GPU is idle first: they are unmapped for a moment). */
static void cut(uint32_t vslot, NvnPoolHost *v, struct NvnVPool *vp, uint64_t lo, uint64_t hi)
{
    bool idled = false;
    /* The counters do not drop to 0 while runs are cut and put back. */
    __atomic_add_fetch(&v->vpend, 1, __ATOMIC_ACQ_REL);
    __atomic_add_fetch(&g_nvn_vp_runs, 1, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < vp->n;) {
        if (!o2n_vmap_overlaps(&vp->run[i].r, lo, hi)) {
            i++;
            continue;
        }
        O2nVmapRun keep[2];
        uint32_t k = o2n_vmap_cut(&vp->run[i].r, lo, hi, keep);
        if (vp->run[i].pending) {
            run_unmap(v, vp, i);
            for (uint32_t j = 0; j < k; j++) {
                (void)run_pending(v, vp, &keep[j]);
            }
            continue;
        }
        if (k && !idled) {
            idle_queues();
            idled = true;
        }
        run_unmap(v, vp, i);
        for (uint32_t j = 0; j < k; j++) {
            if (run_map(vslot, v, vp, &keep[j])) {
                O2N_ERR("NVN: virtual memory pool %u: 0x%lx bytes at 0x%lx left unmapped by a "
                        "smaller request could not be mapped again",
                        vslot, (unsigned long)keep[j].size, (unsigned long)keep[j].voff);
            }
        }
    }
    __atomic_sub_fetch(&g_nvn_vp_runs, 1, __ATOMIC_RELAXED);
    __atomic_sub_fetch(&v->vpend, 1, __ATOMIC_RELEASE);
}

static void note_request(uint32_t vslot, const NvnVmapReq *q)
{
    uint64_t k = ++g_requests;
    if (k > 16 && (k & (k - 1))) {
        return;
    }
    if (q->pslot) {
        O2N_INFO("NVN: MapVirtual %lu: pool %u + 0x%lx..0x%lx <- pool %u + 0x%lx (class 0x%x)",
                 (unsigned long)k, vslot, (unsigned long)q->voff,
                 (unsigned long)(q->voff + (int64_t)q->size), q->pslot, (unsigned long)q->poff,
                 (unsigned)q->storage_class);
    } else {
        O2N_INFO("NVN: MapVirtual %lu: pool %u + 0x%lx..0x%lx unmapped", (unsigned long)k, vslot,
                 (unsigned long)q->voff, (unsigned long)(q->voff + (int64_t)q->size));
    }
}

/* The physical pool of a request, or NULL (logged). */
static NvnPoolHost *phys_pool(uint32_t vslot, uint32_t pslot)
{
    NvnPoolHost *p = pslot && pslot <= NVN_MAX_POOLS ? &g_nvn.pools[pslot - 1] : NULL;
    if (!p || !p->used || !p->cpu || ((uintptr_t)p->cpu & 0xFFF) ||
        (p->flags & NVN_POOL_VIRTUAL) || pslot == vslot) {
        ONCE("NVN: MapVirtual into pool %u names pool %u, which is no physical pool with memory "
             "(flags 0x%x)",
             vslot, pslot, p ? p->flags : 0);
        return NULL;
    }
    return p;
}

/* --- the alias when page mapping does not work ------------------------------------ */

static uint32_t alias_req(uint32_t vslot, NvnPoolHost *v, const NvnVmapReq *q)
{
    if (!q->pslot) {
        return 0; /* the storage stays (it is the physical pool's memory) */
    }
    if (q->pslot == v->alias && q->poff - q->voff == (int64_t)v->alias_off) {
        return 0;
    }
    ONCE("NVN: virtual memory pool %u (aliased onto pool %u + 0x%lx) is mapped onto other "
         "memory (pool %u + 0x%lx at 0x%lx): not possible without GPU page mapping; refused",
         vslot, v->alias, (unsigned long)v->alias_off, q->pslot, (unsigned long)q->poff,
         (unsigned long)q->voff);
    return k_fail;
}

static uint32_t alias_first(uint32_t vslot, NvnPoolHost *v, const NvnVmapReq *q, uint32_t n)
{
    const NvnVmapReq *f = NULL;
    for (uint32_t i = 0; i < n && !f; i++) {
        f = q[i].pslot ? &q[i] : NULL;
    }
    if (!f) {
        return 0;
    }
    NvnPoolHost *p = phys_pool(vslot, f->pslot);
    if (!p || f->voff != 0 || f->size != v->size || f->poff < 0 ||
        (uint64_t)f->poff + f->size > p->size || ((uint64_t)f->poff & 0xFFF)) {
        ONCE("NVN: virtual memory pool %u: without GPU page mapping only a mapping of the whole "
             "pool from offset 0 can give it memory (this one: 0x%lx bytes at 0x%lx); refused",
             vslot, (unsigned long)f->size, (unsigned long)f->voff);
        return k_fail;
    }
    v->cpu = p->cpu + f->poff;
    v->alias = f->pslot;
    v->alias_off = (uint64_t)f->poff;
    v->flags &= ~NVN_POOL_VIRTUAL;
    O2N_INFO("NVN: virtual memory pool %u aliased onto memory pool %u + 0x%lx (no GPU page "
             "mapping: a later swap of its memory is refused)",
             vslot, f->pslot, (unsigned long)f->poff);
    for (uint32_t i = 0; i < n; i++) {
        if (alias_req(vslot, v, &q[i])) {
            return k_fail;
        }
    }
    return 0;
}

/* --- requests ------------------------------------------------------------------------- */

uint32_t o2n_nvn_vmap(uint32_t slot, const NvnVmapReq *q, uint32_t n)
{
    NvnPoolHost *v = &g_nvn.pools[slot - 1];
    if (v->alias) {
        for (uint32_t i = 0; i < n; i++) {
            note_request(slot, &q[i]);
            if (alias_req(slot, v, &q[i])) {
                return k_fail;
            }
        }
        return 0;
    }
    struct NvnVPool *vp = v->vp;
    if (!vp) {
        if (g_nvn_vp_mode == 2 && __atomic_load_n(&v->state, __ATOMIC_ACQUIRE) == 0) {
            return alias_first(slot, v, q, n);
        }
        ONCE("NVN: MapVirtual into pool %u, which has no GPU range; refused", slot);
        return k_fail;
    }
    for (uint32_t i = 0; i < n; i++) {
        bool known = true;
        if (q[i].pslot) {
            (void)o2n_vmap_kind(q[i].storage_class, &known);
        }
        note_request(slot, &q[i]);
        NvnPoolHost *p = q[i].pslot ? phys_pool(slot, q[i].pslot) : NULL;
        if (q[i].pslot && !p) {
            return k_fail;
        }
        uint32_t why = o2n_vmap_check(q[i].voff, q[i].size, v->size, p != NULL, q[i].poff,
                                      p ? p->size : 0);
        if (why) {
            ONCE("NVN: MapVirtual into pool %u: request 0x%lx bytes at 0x%lx (pool %u + 0x%lx) "
                 "is %s; refused",
                 slot, (unsigned long)q[i].size, (unsigned long)q[i].voff, q[i].pslot,
                 (unsigned long)q[i].poff, o2n_vmap_why(why));
            return k_fail;
        }
        if (!known) {
            ONCE_INFO("NVN: MapVirtual storage class 0x%x is none the Switch 2 driver gives out "
                      "(the pages are mapped as the textures there need all the same)",
                      (unsigned)q[i].storage_class);
        }
        if (vp->rekinded) {
            ONCE_INFO("NVN: virtual memory pool %u is mapped again while depth textures in it have "
                      "pages of their own kind: the new pages are generic in its depth range",
                      slot);
        }
        uint64_t lo = (uint64_t)q[i].voff, hi = lo + q[i].size;
        cut(slot, v, vp, lo, hi);
        if (p) {
            O2nVmapRun r = {.voff = lo,
                            .size = q[i].size,
                            .poff = (uint64_t)q[i].poff,
                            .pslot = q[i].pslot,
                            .kind = KIND_PITCH};
            /* Nothing points into the pool yet (no texture, buffer or
               address of it was handed out), the pages are not committed
               and either the CPU may not touch them or the GPU reaches them
               only through virtual pools (a CPU touch commits them, the data
               stays): they are mapped when the first texture or buffer over
               them is made. */
            bool defer = g_nvn_gb_test != 2 && !__atomic_load_n(&v->vraw, __ATOMIC_ACQUIRE) &&
                         (p->flags & (NVN_POOL_CPU_NO_ACCESS | NVN_POOL_GPU_NO_ACCESS)) &&
                         o2n_nvn_uncommitted((uint64_t)(uintptr_t)(p->cpu + r.poff), r.size) != 0;
            uint32_t rc = defer ? run_pending(v, vp, &r) : run_map(slot, v, vp, &r);
            if (rc) {
                return rc;
            }
            if (defer && g_deferred++ < 8) {
                O2N_INFO("NVN: virtual memory pool %u + 0x%lx..0x%lx: pool %u's pages are mapped "
                         "only where textures or buffers use them (%lu MiB not committed)",
                         slot, (unsigned long)lo, (unsigned long)hi, q[i].pslot,
                         (unsigned long)(o2n_nvn_uncommitted((uint64_t)(uintptr_t)(p->cpu + r.poff),
                                                             r.size) >> 20));
            }
        }
    }
    return 0;
}

void o2n_nvn_vpool_destroy(uint32_t slot)
{
    NvnPoolHost *h = &g_nvn.pools[slot - 1];
    if (__atomic_load_n(&g_nvn_vp_runs, __ATOMIC_RELAXED)) {
        /* The game finalizes a physical pool whose pages are still mapped:
           they are unmapped, so its memory can go. */
        bool idled = false;
        for (uint32_t s = 1, ptop = nvn_pools_top(); s <= ptop; s++) {
            NvnPoolHost *v = &g_nvn.pools[s - 1];
            for (uint32_t i = 0; v->vp && i < v->vp->n;) {
                if (v->vp->run[i].r.pslot != slot) {
                    i++;
                    continue;
                }
                if (!idled) {
                    idle_queues();
                    idled = true;
                    O2N_INFO("NVN: memory pool %u is finalized while its pages are mapped into "
                             "virtual memory pool %u; they are unmapped",
                             slot, s);
                }
                run_unmap(v, v->vp, i);
            }
        }
    }
    struct NvnVPool *vp = h->vp;
    if (vp) {
        if (vp->n) {
            idle_queues();
        }
        while (vp->n) {
            run_unmap(h, vp, vp->n - 1);
        }
        if (g_as) {
            Result rc = nvAddressSpaceFree(g_as, h->gpu, vp->span);
            if (R_FAILED(rc)) {
                O2N_ERR("NVN: virtual memory pool %u: freeing its GPU range failed: 0x%x", slot,
                        rc);
            }
        }
        for (int x = 0; x < XR_N; x++) {
            if (g_as && vp->xgpu[x]) {
                Result rc = nvAddressSpaceFree(g_as, vp->xgpu[x], vp->span);
                if (R_FAILED(rc)) {
                    O2N_ERR("NVN: virtual memory pool %u: freeing its %s range failed: 0x%x", slot,
                            k_xr_name[x], rc);
                }
            }
        }
        free(vp->run);
        free(vp->dkind);
        free(vp);
        h->vp = NULL;
    }
    if (h->alias) {
        h->alias = 0;
        h->alias_off = 0;
        h->cpu = NULL;
        h->flags |= NVN_POOL_VIRTUAL;
    }
}

/* Maps the pending runs under [off, off + size), widened to whole windows,
   now: each such run is cut into the part inside, mapped, and the parts
   outside, still pending. Returns 0, or the first failed mapping's result
   (that part stays pending; logged by run_map). */
#define VP_WINDOW (2ull << 20)
static uint32_t ensure_runs(uint32_t slot, NvnPoolHost *v, struct NvnVPool *vp, uint64_t off,
                            uint64_t size);
uint32_t o2n_nvn_vpool_ensure(uint32_t slot, uint64_t off, uint64_t size)
{
    NvnPoolHost *v = &g_nvn.pools[slot - 1];
    struct NvnVPool *vp = v->vp;
    /* What the pool's users reach (memory status): its windows, and the
       largest range asked for at once. */
    for (uint64_t w = off / VP_WINDOW; w < 128 && w * VP_WINDOW < off + (size ? size : 1); w++) {
        v->vwin[w / 64] |= 1ull << (w % 64);
    }
    v->vbig = size > v->vbig ? size : v->vbig;
    if (!vp || !__atomic_load_n(&v->vpend, __ATOMIC_ACQUIRE) || off >= vp->span) {
        return 0;
    }
    /* The counters do not drop to 0 while runs are cut and put back (a game
       thread would take the fast path into a run still pending). */
    __atomic_add_fetch(&v->vpend, 1, __ATOMIC_ACQ_REL);
    __atomic_add_fetch(&g_nvn_vp_runs, 1, __ATOMIC_RELAXED);
    uint32_t rc = ensure_runs(slot, v, vp, off, size);
    __atomic_sub_fetch(&g_nvn_vp_runs, 1, __ATOMIC_RELAXED);
    __atomic_sub_fetch(&v->vpend, 1, __ATOMIC_RELEASE);
    return rc;
}

static uint32_t ensure_runs(uint32_t slot, NvnPoolHost *v, struct NvnVPool *vp, uint64_t off,
                            uint64_t size)
{
    uint64_t end = size > vp->span - off ? vp->span : off + (size ? size : 1);
    uint64_t lo = off & ~(VP_WINDOW - 1);
    uint64_t hi = (end + VP_WINDOW - 1) & ~(VP_WINDOW - 1);
    hi = hi < vp->span ? hi : vp->span;
    for (uint32_t i = 0; i < vp->n;) {
        if (!vp->run[i].pending || !o2n_vmap_overlaps(&vp->run[i].r, lo, hi)) {
            i++;
            continue;
        }
        O2nVmapRun r = vp->run[i].r;
        run_unmap(v, vp, i); /* the last run moves to i: looked at next */
        uint64_t a = lo > r.voff ? lo : r.voff;
        uint64_t b = hi < r.voff + r.size ? hi : r.voff + r.size;
        O2nVmapRun keep[2];
        uint32_t k = o2n_vmap_cut(&r, a, b, keep);
        for (uint32_t j = 0; j < k; j++) {
            (void)run_pending(v, vp, &keep[j]); /* outside [lo, hi): not looked at again */
        }
        O2nVmapRun mid = r;
        mid.voff = a;
        mid.poff = r.poff + (a - r.voff);
        mid.size = b - a;
        uint32_t rc = run_map(slot, v, vp, &mid);
        if (rc) {
            (void)run_pending(v, vp, &mid);
            return rc;
        }
    }
    return 0;
}

/* --- textures ----------------------------------------------------------------------- */

static bool carrier(void)
{
    if (g_carrier) {
        return true;
    }
    DkMemBlockMaker mm;
    dkMemBlockMakerDefaults(&mm, g_nvn.dev, (uint32_t)O2N_VMAP_PAGE);
    mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
    g_carrier = o2n_nvn_memblock(&mm);
    if (!g_carrier) {
        ONCE("NVN: no carrier memory block for textures in virtual memory pools");
    }
    return g_carrier != NULL;
}

/* Range x of the pool: the size of its own range, with every run mapped
   there too. Made at the pool's first texture that needs it. */
static bool xrange(uint32_t slot, NvnPoolHost *h, struct NvnVPool *vp, int x)
{
    if (vp->xgpu[x]) {
        return true;
    }
    if (!g_as) {
        return false;
    }
    iova_t iova = 0;
    Result rc = nvAddressSpaceAlloc(g_as, true, vp->span, &iova);
    if (R_FAILED(rc) && R_FAILED(nvAddressSpaceAlloc(g_as, false, vp->span, &iova))) {
        ONCE("NVN: virtual memory pool %u: no %s range of 0x%lx bytes (0x%x)", slot, k_xr_name[x],
             (unsigned long)vp->span, rc);
        return false;
    }
    vp->xgpu[x] = iova;
    for (uint32_t i = 0; i < vp->n; i++) {
        if (!vp->run[i].pending) {
            xmap_run(slot, h, vp, &vp->run[i], x);
        }
    }
    static uint32_t logged;
    if (logged++ < 8) {
        O2N_INFO("NVN: virtual memory pool %u: %s range 0x%lx..0x%lx (its pages mapped again for "
                 "%s textures)",
                 slot, k_xr_name[x], (unsigned long)iova, (unsigned long)(iova + vp->span),
                 k_xr_name[x]);
    }
    return true;
}

/* Whether every run under [lo, hi) is mapped in range x (and pages are
   mapped there at all). */
static bool xcovered(const struct NvnVPool *vp, uint64_t lo, uint64_t hi, int x)
{
    bool any = false;
    for (uint32_t i = 0; i < vp->n; i++) {
        if (o2n_vmap_overlaps(&vp->run[i].r, lo, hi)) {
            if (vp->run[i].pending || !vp->run[i].xmap[x]) {
                return false;
            }
            any = true;
        }
    }
    return any;
}

/* Gives the pages of [off, off + size) in the pool's depth range page kind
   kind (deko3d dk_memblock.cpp getGpuAddrForImage: nvAddressSpaceModify over
   the block's mapping). The texture starts on a page (checked by the
   caller); its last page changes whole. Returns false if a run is not in
   the depth range or a change failed (logged). */
static bool rekind(uint32_t slot, struct NvnVPool *vp, uint64_t off, uint64_t size, uint32_t kind)
{
    uint64_t lo = off, hi = (off + size + O2N_VMAP_PAGE - 1) & ~(O2N_VMAP_PAGE - 1);
    if (!xcovered(vp, lo, hi, XR_DEPTH)) {
        return false;
    }
    for (uint32_t i = 0; i < vp->n; i++) {
        const O2nVmapRun *r = &vp->run[i].r;
        if (vp->run[i].pending || !o2n_vmap_overlaps(r, lo, hi)) {
            continue;
        }
        uint64_t a = lo > r->voff ? lo : r->voff;
        uint64_t b = hi < r->voff + r->size ? hi : r->voff + r->size;
        Result rc = nvAddressSpaceModify(g_as, vp->xgpu[XR_DEPTH] + r->voff, a - r->voff, b - a,
                                         (NvKind)kind);
        if (R_FAILED(rc)) {
            O2N_ERR("NVN: virtual memory pool %u: giving 0x%lx bytes at 0x%lx page kind 0x%x "
                    "failed: 0x%x",
                    slot, (unsigned long)(b - a), (unsigned long)a, kind, rc);
            dkind_note(vp, a, b, 0); /* not known */
            return false;
        }
        dkind_note(vp, a, b, (uint8_t)kind);
    }
    if (!vp->rekinded++) {
        O2N_INFO("NVN: virtual memory pool %u: a depth texture's pages (0x%lx..0x%lx) got its page "
                 "kind 0x%x in the depth range",
                 slot, (unsigned long)lo, (unsigned long)hi, kind);
    }
    return true;
}

/* The GPU address of a texture at off in the pool: the pool's own range
   (pitch) for a pitch texture, the block-linear range for a generic one,
   the depth range with its pages given the texture's kind for a depth one.
   *failed: it could not get its range (logged); the address given is the
   nearest fallback (a depth texture the block-linear range; a block-linear
   one the pool's range, whose pitch pages show its data reordered). */
static uint64_t tex_gpu(uint32_t slot, NvnPoolHost *h, struct NvnVPool *vp, uint64_t off,
                        uint64_t size, uint32_t kind, bool *failed)
{
    *failed = false;
    if (kind == KIND_PITCH) {
        return h->gpu + off;
    }
    uint64_t lo = off, hi = off + (size ? size : 1);
    if (kind != KIND_GENERIC) {
        uint64_t phi = (off + size + O2N_VMAP_PAGE - 1) & ~(O2N_VMAP_PAGE - 1);
        const char *why = g_nvn_vp_rekind == 2         ? "the boot self-test found it not working"
                          : (off & (O2N_VMAP_PAGE - 1)) ? "the texture does not start on a page"
                          : !xrange(slot, h, vp, XR_DEPTH) ? "the pool has no depth range"
                          : !xcovered(vp, off, phi, XR_DEPTH) ? "its pages are not mapped (yet)"
                                                              : NULL;
        if (!why && rekind(slot, vp, off, size, kind)) {
            return vp->xgpu[XR_DEPTH] + off;
        }
        *failed = true;
        ONCE("NVN: a depth texture (page kind 0x%x) in virtual memory pool %u gets generic pages "
             "(%s): depth rendering there faults the GPU",
             kind, slot, why ? why : "the kind change failed");
    }
    if (xrange(slot, h, vp, XR_GENERIC) && xcovered(vp, lo, hi, XR_GENERIC)) {
        return vp->xgpu[XR_GENERIC] + off;
    }
    *failed = true;
    ONCE("NVN: a block-linear texture in virtual memory pool %u has no generic pages: it points at "
         "the pool's pitch pages, where its data shows reordered",
         slot);
    return h->gpu + off;
}

/* deko3d makes an image only on one of its memory blocks: it copies the
   layout, takes the block's address (and for a depth kind remaps the
   block's pages to that kind), and records block and offset, which only a
   swapchain reads. Here the image is made on the carrier block with the
   layout's kind set to generic (the carrier is not remapped); the caller
   then sets its address (carrier_place). *kind: the layout's kind. */
static bool carrier_image(DkImage *img, const DkImageLayout *l, uint8_t *kind)
{
    if (!carrier()) {
        return false;
    }
    *kind = ((const uint8_t *)l)[LAYOUT_KIND];
    uint32_t align = dkImageLayoutGetAlignment(l);
    bool special = *kind != KIND_PITCH && *kind != KIND_GENERIC;
    bool sane = special ? align == O2N_VMAP_PAGE : *kind == KIND_PITCH ? align <= 128 : align == 512;
    if (!sane) {
        ONCE("NVN: deko3d's image layout is not as deko3d 0.5.0 lays it out (kind byte 0x%x, "
             "alignment 0x%x); textures in virtual memory pools or in image mappings of the "
             "runtime's own are not made",
             *kind, align);
        return false;
    }
    DkImageLayout l2;
    memcpy(&l2, l, sizeof(l2));
    if (special) {
        ((uint8_t *)&l2)[LAYOUT_KIND] = KIND_GENERIC;
    }
    uint32_t err0 = o2n_nvn_dk_errors();
    dkImageInitialize(img, &l2, g_carrier, 0);
    uint64_t *iova = (uint64_t *)((uint8_t *)img + IMAGE_IOVA);
    if (o2n_nvn_dk_errors() != err0 || !*iova || *iova != dkImageGetGpuAddr(img)) {
        ONCE("NVN: deko3d's image is not as deko3d 0.5.0 lays it out (address 0x%lx); textures in "
             "virtual memory pools or in image mappings of the runtime's own are not made",
             (unsigned long)dkImageGetGpuAddr(img));
        return false;
    }
    return true;
}

/* Points an image made by carrier_image at gpu with page kind kind. */
static bool carrier_place(DkImage *img, uint64_t gpu, uint8_t kind)
{
    *(uint64_t *)((uint8_t *)img + IMAGE_IOVA) = gpu;
    ((uint8_t *)img)[LAYOUT_KIND] = kind;
    return dkImageGetGpuAddr(img) == gpu;
}

bool o2n_nvn_vtex_kind_kept(const DkImageLayout *l, uint32_t slot, uint64_t off)
{
    struct NvnVPool *vp = slot && slot <= NVN_MAX_POOLS ? g_nvn.pools[slot - 1].vp : NULL;
    uint8_t kind = ((const uint8_t *)l)[LAYOUT_KIND];
    uint64_t size = dkImageLayoutGetSize(l);
    if (!vp || !vp->dkind || !vp->xgpu[XR_DEPTH] || kind == KIND_PITCH || kind == KIND_GENERIC ||
        (off & (O2N_VMAP_PAGE - 1)) || !size || off >= vp->span || size > vp->span - off) {
        return false;
    }
    uint64_t hi = (off + size + O2N_VMAP_PAGE - 1) & ~(O2N_VMAP_PAGE - 1);
    if (!xcovered(vp, off, hi, XR_DEPTH)) {
        return false;
    }
    for (uint64_t p = off / O2N_VMAP_PAGE; p < hi / O2N_VMAP_PAGE; p++) {
        if (vp->dkind[p] != kind) {
            return false;
        }
    }
    return true;
}

bool o2n_nvn_vtex(DkImage *img, const DkImageLayout *l, uint32_t slot, uint64_t off)
{
    NvnPoolHost *h = &g_nvn.pools[slot - 1];
    struct NvnVPool *vp = h->vp;
    uint8_t kind = 0;
    if (!vp || !carrier_image(img, l, &kind)) {
        return false;
    }
    bool failed = false;
    __atomic_store_n(&h->vraw, 1, __ATOMIC_RELEASE); /* later runs map at once */
    (void)o2n_nvn_vpool_ensure(slot, off, dkImageLayoutGetSize(l));
    uint64_t gpu = tex_gpu(slot, h, vp, off, dkImageLayoutGetSize(l), kind, &failed);
    if (failed && g_nvn_vp_rekind == 3) {
        return false; /* the self-test: it is the verdict (a game's texture stays) */
    }
    if (!carrier_place(img, gpu, kind)) {
        return false;
    }
    static uint32_t logged;
    if (!vp->textures++ && logged < 8) {
        logged++;
        O2N_INFO("NVN: virtual memory pool %u: first texture (+ 0x%lx, 0x%lx bytes, page kind "
                 "0x%x): its image points into the pool's GPU range",
                 slot, (unsigned long)off, (unsigned long)dkImageLayoutGetSize(l), kind);
    }
    return true;
}

/* --- image mappings of the runtime's own ---------------------------------------------
 *
 * A deko3d block with DkMemBlockFlags_Image maps its memory twice more when
 * it is made: as generic 16Bx2 for block-linear images and as C32_2CRA, a
 * compressible kind, whose pages a depth image takes over with its own kind
 * (the runtime never asks for compressed images, so nothing else uses that
 * mapping). Image blocks stop working long before plain blocks do, and the
 * GPU driver's memory for the process runs out soon after (gfx_service.c).
 * So, once they pass the boot self-test, a game pool's blocks are plain, and
 * their memory gets image mappings here: the block's own nvmap handle, mapped
 * as generic 16Bx2 at the block's first block-linear texture and again at its
 * first depth texture of each page kind, whose pages get that kind as in a
 * virtual pool's depth range. One depth mapping per kind, so a page that
 * depth textures of two kinds share has both kinds (a Z16 target can start in
 * the last page of a live Z24S8 one: one mapping giving that page Z16 makes
 * the GPU fault). No compressible mapping, and none at all for a block
 * without textures. Service thread. */
#define XIMG_DEPTH_N 6 /* deko3d's depth kinds: Z16, S8Z24, S8, Z24S8, ZF32, ZF32_X24S8 */
struct NvnXImg {
    NvMap map;       /* own: an nvmap handle of its own (not the block's) */
    uint32_t handle; /* the nvmap handle mapped */
    bool own;
    uint64_t size;
    uint64_t generic;                /* the block-linear mapping (0: not mapped yet) */
    uint64_t depth[XIMG_DEPTH_N];    /* the depth mappings, in the order made (0: none) */
    uint8_t depth_kind[XIMG_DEPTH_N]; /* the page kind each one gives */
    bool gpu_cached;
};

/* deko3d 0.5.0 keeps a block's nvmap object right after its device pointer
   (dk::detail::MemBlock: ObjBase { DkDevice m_device }, then NvMap
   m_mapObj; no virtual functions). The handle is used only when that
   object's size and CPU address are the block's; 0 otherwise. */
static uint32_t block_nvmap_handle(DkMemBlock mb, const void *cpu, uint64_t size)
{
    if (!mb) {
        return 0;
    }
    const NvMap *m = (const NvMap *)(const void *)((const uint8_t *)mb + sizeof(void *));
    return m->has_init && m->size == size && m->cpu_addr == cpu ? m->handle : 0;
}

static uint32_t g_ximg_made, g_ximg_depth, g_ximg_kinds2;
uint8_t g_nvn_ximg_test;
uint8_t g_nvn_ximg_offpage;

struct NvnXImg *o2n_nvn_ximg_create(uint32_t slot, DkMemBlock mb, uint8_t *cpu, uint64_t size,
                                    uint32_t flags)
{
    NvAddressSpace *as = dev_as();
    if (g_nvn_ximg_test == 2) {
        ONCE("NVN: memory pool %u has no deko3d image mappings, and image mappings of the "
             "runtime's own failed the boot self-test: its textures are not drawn",
             slot);
        return NULL;
    }
    if (!as || !cpu || !size || size > 0xFFFF0000ull) {
        return NULL;
    }
    struct NvnXImg *x = calloc(1, sizeof(*x));
    if (!x) {
        return NULL;
    }
    x->size = size;
    x->gpu_cached = !o2n_nvn_pool_gpu_uncached(flags);
    x->handle = block_nvmap_handle(mb, cpu, size);
    if (!x->handle) {
        Result rc = nvMapCreate(&x->map, cpu, (u32)size, (u32)O2N_VMAP_PAGE, NvKind_Pitch,
                                o2n_nvn_pool_cpu_cached(flags));
        if (R_FAILED(rc)) {
            O2N_ERR("NVN: memory pool %u: no nvmap handle for image mappings of its own over "
                    "0x%lx bytes: 0x%x; its textures are not drawn",
                    slot, (unsigned long)size, rc);
            o2n_nv_out_of_memory("an nvmap handle for image mappings");
            free(x);
            return NULL;
        }
        x->own = true;
        x->handle = nvMapGetHandle(&x->map);
    }
    if (!g_ximg_made++) {
        O2N_INFO("NVN: memory pool %u: 0x%lx bytes get image mappings of the runtime's own, "
                 "generic 16Bx2 at their first texture, on %s",
                 slot, (unsigned long)size,
                 x->own ? "an nvmap handle of their own (the block's could not be read)"
                        : "the block's nvmap handle");
    }
    return x;
}

/* Which of x's image mappings holds GPU address addr (its name, NULL for
   none) and how far into the mapping it lies; with near, the mapping
   nearest to addr and its distance instead. The GPU fault report. */
#define XIMG_MAPS (1 + XIMG_DEPTH_N)

/* x's mapping i: 0 the block-linear one, then the depth ones (0: none). */
static uint64_t ximg_gpu(const struct NvnXImg *x, int i)
{
    return i == 0 ? x->generic : x->depth[i - 1];
}

const char *o2n_nvn_ximg_find(const struct NvnXImg *x, uint64_t addr, uint64_t *off, bool near)
{
    const char *name = NULL;
    uint64_t best = UINT64_MAX;
    for (int i = 0; x && i < XIMG_MAPS; i++) {
        uint64_t g = ximg_gpu(x, i);
        const char *what = k_xr_name[i == 0 ? XR_GENERIC : XR_DEPTH];
        if (!g) {
            continue;
        }
        if (addr >= g && addr - g < x->size) {
            *off = addr - g;
            return what;
        }
        uint64_t d = addr < g ? g - addr : addr - (g + x->size) + 1;
        if (near && d < best) {
            best = d;
            name = what;
        }
    }
    if (name) {
        *off = best;
    }
    return name;
}

void o2n_nvn_ximg_destroy(struct NvnXImg *x)
{
    if (!x) {
        return;
    }
    for (int i = 0; i < XIMG_MAPS; i++) {
        uint64_t g = ximg_gpu(x, i);
        if (g && g_as) {
            o2n_nvn_gone_note(0, g, x->size);
            unmap_at(g);
        }
    }
    if (x->own) {
        nvMapClose(&x->map);
    }
    free(x);
}

/* Page kind changes in depth mappings, the newest last (the GPU fault
   report: o2n_nvn_kind_log). Service thread. */
#define KIND_LOG_N 128
static struct {
    uint64_t gpu, lo, n, off, size, submits;
    uint32_t slot;
    uint8_t kind;
} g_kind_log[KIND_LOG_N];
static uint32_t g_kind_log_n;

static void kind_note(uint32_t slot, uint64_t gpu, uint64_t lo, uint64_t n, uint64_t off,
                      uint64_t size, uint8_t kind)
{
    uint32_t k = g_kind_log_n++ % KIND_LOG_N;
    g_kind_log[k].gpu = gpu;
    g_kind_log[k].lo = lo;
    g_kind_log[k].n = n;
    g_kind_log[k].off = off;
    g_kind_log[k].size = size;
    g_kind_log[k].submits = o2n_nvn_submits_all();
    g_kind_log[k].slot = slot;
    g_kind_log[k].kind = kind;
}

void o2n_nvn_kind_log(uint64_t addr)
{
    uint64_t page = addr & ~(uint64_t)(O2N_VMAP_PAGE - 1), now = o2n_nvn_submits_all();
    uint32_t top = g_kind_log_n < KIND_LOG_N ? g_kind_log_n : KIND_LOG_N, shown = 0;
    for (uint32_t j = 0; j < top && shown < 8; j++) {
        uint32_t k = (g_kind_log_n - 1 - j) % KIND_LOG_N;
        uint64_t a = g_kind_log[k].gpu + g_kind_log[k].lo;
        if (page + O2N_VMAP_PAGE <= a || page >= a + g_kind_log[k].n) {
            continue;
        }
        shown++;
        O2N_ERR("NVN:   page kind 0x%x given to +0x%lx..+0x%lx of pool %u's depth mapping at "
                "0x%lx (its depth texture at +0x%lx, 0x%lx bytes), %lu submits before",
                g_kind_log[k].kind, (unsigned long)g_kind_log[k].lo,
                (unsigned long)(g_kind_log[k].lo + g_kind_log[k].n), g_kind_log[k].slot,
                (unsigned long)g_kind_log[k].gpu, (unsigned long)g_kind_log[k].off,
                (unsigned long)g_kind_log[k].size, (unsigned long)(now - g_kind_log[k].submits));
    }
    if (!shown) {
        O2N_ERR("NVN:   no page kind change over that page among the last %u", top);
    }
}

bool o2n_nvn_ximg_tex(DkImage *img, const DkImageLayout *l, uint32_t slot, struct NvnXImg *x,
                      uint64_t pitch_gpu, uint64_t off)
{
    uint8_t kind = 0;
    uint64_t size = dkImageLayoutGetSize(l);
    if (!x || off >= x->size || size > x->size - off || !carrier_image(img, l, &kind)) {
        return false;
    }
    uint64_t gpu = 0;
    if (kind == KIND_PITCH) {
        gpu = pitch_gpu + off;
    } else if (kind == KIND_GENERIC) {
        if (!x->generic) {
            iova_t iova = 0;
            Result rc = nvAddressSpaceMap(g_as, x->handle, x->gpu_cached, NvKind_Generic_16BX2,
                                          &iova);
            if (R_FAILED(rc)) {
                ONCE("NVN: memory pool %u: mapping 0x%lx bytes for block-linear images failed: "
                     "0x%x",
                     slot, (unsigned long)x->size, rc);
                o2n_nv_out_of_memory("a mapping for block-linear images");
                return false;
            }
            x->generic = iova;
            o2n_nvn_space_note(O2N_SPACE_XGENERIC, slot, iova, x->size);
        }
        gpu = x->generic + off;
    } else {
        if (g_nvn_vp_rekind == 2) {
            ONCE("NVN: a depth texture (page kind 0x%x) in memory pool %u cannot get its kind "
                 "(the boot self-test found it not working); it is not drawn",
                 kind, slot);
            return false;
        }
        /* The depth mapping of this kind: each kind has its own, made at
           its first texture. */
        int d = 0;
        while (d < XIMG_DEPTH_N && x->depth[d] && x->depth_kind[d] != kind) {
            d++;
        }
        if (d == XIMG_DEPTH_N) {
            ONCE("NVN: memory pool %u: a depth texture of page kind 0x%x after %d other kinds in "
                 "one block; it is not drawn",
                 slot, kind, XIMG_DEPTH_N);
            return false;
        }
        if (!x->depth[d]) {
            iova_t iova = 0;
            Result rc = nvAddressSpaceMap(g_as, x->handle, x->gpu_cached, NvKind_Generic_16BX2,
                                          &iova);
            if (R_FAILED(rc)) {
                ONCE("NVN: memory pool %u: mapping 0x%lx bytes for depth images failed: 0x%x", slot,
                     (unsigned long)x->size, rc);
                o2n_nv_out_of_memory("a mapping for depth images");
                return false;
            }
            x->depth[d] = iova;
            x->depth_kind[d] = (uint8_t)kind;
            o2n_nvn_space_note(O2N_SPACE_XDEPTH, slot, iova, x->size);
            if (d == 1 && !g_ximg_kinds2++) {
                O2N_INFO("NVN: memory pool %u: depth textures of page kinds 0x%x and 0x%x in one "
                         "block: each kind gets a depth mapping of its own",
                         slot, x->depth_kind[0], kind);
            }
        }
        uint64_t dgpu = x->depth[d];
        /* The whole pages under the texture get its kind in its kind's
           depth mapping only (the pitch, generic and other depth mappings
           keep theirs). A page another depth texture of the same kind
           shares keeps that kind; one of another kind lies in another
           mapping. */
        uint64_t lo = off & ~(uint64_t)(O2N_VMAP_PAGE - 1);
        uint64_t n = (off + size - lo + O2N_VMAP_PAGE - 1) & ~(uint64_t)(O2N_VMAP_PAGE - 1);
        n = n < x->size - lo ? n : x->size - lo;
        if (lo != off) {
            ONCE_INFO("NVN: memory pool %u: a depth texture at 0x%lx does not start on a "
                      "64 KiB page; the whole pages it lies in get its kind in the depth "
                      "mapping",
                      slot, (unsigned long)off);
        }
        Result rc = nvAddressSpaceModify(g_as, dgpu, lo, n, (NvKind)kind);
        if (R_FAILED(rc)) {
            ONCE("NVN: memory pool %u: giving 0x%lx bytes at 0x%lx page kind 0x%x failed: 0x%x; "
                 "the depth texture is not drawn",
                 slot, (unsigned long)n, (unsigned long)lo, kind, rc);
            return false;
        }
        if (!g_ximg_depth++) {
            O2N_INFO("NVN: memory pool %u: a depth texture (+ 0x%lx, page kind 0x%x) lies in image "
                     "mappings of the runtime's own",
                     slot, (unsigned long)off, kind);
        }
        /* Each kind change, for a GPU fault in a depth mapping. */
        kind_note(slot, dgpu, lo, n, off, size, kind);
        static uint32_t kinds_noted;
        if (kinds_noted < 1024) {
            kinds_noted++;
            O2N_INFO("NVN: memory pool %u: depth mapping at 0x%lx (0x%lx bytes): +0x%lx..+0x%lx "
                     "got page kind 0x%x for a depth texture at +0x%lx (0x%lx bytes), submit %lu",
                     slot, (unsigned long)dgpu, (unsigned long)x->size,
                     (unsigned long)lo, (unsigned long)(lo + n), kind, (unsigned long)off,
                     (unsigned long)size, (unsigned long)o2n_nvn_submits_all());
        }
        gpu = dgpu + off;
    }
    return carrier_place(img, gpu, kind);
}
