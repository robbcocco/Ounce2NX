/*
 * NVN layer self-test (launcher thread, before game entry): the path a game
 * frame takes, without the display. Through the runtime's own NVN table
 * (o2n_nvn_lookup, as the game gets it): a device, a memory pool, a queue,
 * a linear render target, a command buffer that clears it, a submit, a sync
 * wait, and the cleared pixel read back by the CPU. Everything is finalized
 * and the deko3d device is closed again, so the game's own window origin and
 * depth modes apply to the device it gets.
 */

#include <switch.h>

#include <malloc.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "nvn_priv.h"
#include "o2n/commit_boot.h"
#include "o2n/gate.h"
#include "o2n/gfx.h"
#include "o2n/giveback.h"
#include "o2n/log.h"
#include "o2n/nvn_vmap.h"

#define POOL_SIZE (1u << 20)
#define CMD_OFF (512u << 10)
#define CMD_SIZE (64u << 10)
#define CTL_SIZE 4096u
#define TEX_W 64
#define TEX_H 64
#define TEXEL_OFF (256u << 10)
#define TEXEL_W 16
/* The finalized-before-submit test: its render target and command memory. */
#define FINI_TEX_OFF (64u << 10)
#define FINI_CMD_OFF (CMD_OFF + CMD_SIZE)
#define FINI_CMD_SIZE (16u << 10)
/* Up to 32 compute tests with their file reads and writes. */
#define CSTEST_RPC_MS 120000u
/* The virtual pool test (vpool_test): two pages of physical memory, a
   readback area and command memory in the self-test's pool. */
#define VP_PAGE 0x10000u
#define VP_SIZE (2 * VP_PAGE)
#define VP_RB_OFF (768u << 10)
#define VP_RB_SIZE 0x2000u
#define VP_CMD_OFF (832u << 10)
#define VP_CMD_SIZE 0x4000u
#define VP_TEX_W 16
/* Reference textures in the self-test's own pool (the texel test's area,
   done by then; depth textures need 64 KiB alignment): colour, depth. */
#define VP_REF_OFF TEXEL_OFF
#define VP_REF_BYTES (VP_TEX_W * VP_TEX_W * 4)

typedef struct {
    _Alignas(16) uint8_t b[256];
} Blob; /* storage for an NVN object (sizes are within these bounds) */

#define FN(name, ret, ...)                                                                         \
    ret (*name)(__VA_ARGS__) = (ret(*)(__VA_ARGS__))o2n_nvn_lookup(#name);                         \
    if (!name) {                                                                                   \
        O2N_ERR("NVN self-test: %s missing", #name);                                               \
        return false;                                                                              \
    }

typedef struct {
    void *queue, *sync, *pool, *cmd;
    uint8_t *mem;
    uint32_t recordings;
    void (*add_cmd)(void *, const void *, int64_t, size_t);
    void (*begin)(void *);
    uint64_t (*end)(void *);
    void (*submit)(void *, int, const uint64_t *);
    void (*fence)(void *, void *, int, int);
    void (*flush)(void *);
    int (*wait)(const void *, uint64_t);
    void (*invalidate)(void *, int64_t, size_t);
} VpRec;

static void vp_begin(VpRec *r)
{
    memset(r->mem + VP_RB_OFF, 0, VP_RB_SIZE);
    armDCacheFlush(r->mem + VP_RB_OFF, VP_RB_SIZE);
    r->add_cmd(r->cmd, r->pool, VP_CMD_OFF + r->recordings * VP_CMD_SIZE, VP_CMD_SIZE);
    r->recordings++;
    r->begin(r->cmd);
}

/* Whether the n bytes at readback offsets a and b match (after vp_run);
   *got: the first word of a that does not. */
static bool vp_same(const VpRec *r, uint32_t a, uint32_t b, uint32_t n, uint32_t *got)
{
    const uint32_t *pa = (const uint32_t *)(r->mem + VP_RB_OFF + a);
    const uint32_t *pb = (const uint32_t *)(r->mem + VP_RB_OFF + b);
    for (uint32_t i = 0; i < n / 4; i++) {
        if (pa[i] != pb[i]) {
            *got = pa[i];
            return false;
        }
    }
    return true;
}

/* Ends the recording, runs it, and checks that word i of the n bytes of the
   readback area from off, masked with mask, is w + i * step. */
static bool vp_run(VpRec *r, uint32_t off, uint32_t n, uint32_t w, uint32_t step, uint32_t mask,
                   uint32_t *got)
{
    uint64_t h = r->end(r->cmd);
    if (!h) {
        return false;
    }
    r->submit(r->queue, 1, &h);
    r->fence(r->queue, r->sync, 0, 1);
    r->flush(r->queue);
    int wr = r->wait(r->sync, 2000000000ull);
    r->invalidate(r->pool, VP_RB_OFF, VP_RB_SIZE);
    const uint32_t *p = (const uint32_t *)(r->mem + VP_RB_OFF + off);
    *got = p[0];
    if (wr != NVN_SYNC_ALREADY_SIGNALED && wr != NVN_SYNC_CONDITION_SATISFIED) {
        return false;
    }
    for (uint32_t i = 0; i < n / 4; i++) {
        if ((p[i] & mask) != w + i * step) {
            *got = p[i];
            return false;
        }
    }
    return true;
}

/* Virtual memory pools (nvn_vpool.c) the way a game uses them: a physical
   pool, a virtual pool, its second page of physical memory mapped at its
   start and read by a GPU copy, then unmapped and the first page mapped at
   its second page, and a block-linear texture made in the virtual pool on
   that page and copied out, with the pools' flags the game's (no CPU access,
   compressible) and every word of a page its own (page tag | word index, so a
   page kind that moves data shows: generic pages move a linear page's words).
   Buffer reads must give the words in order, the texture what the same
   texture over the same words in the self-test's own pool gives. The verdict
   decides whether games' virtual pools get GPU page mappings (g_nvn_vp_mode).
   Then a depth texture on the same page, which gets the pool's depth range
   and the depth kind there, against the same depth texture in the self-test's
   pool: *rk_ok decides whether depth textures get their kind
   (g_nvn_vp_rekind). Last the colour texture is copied out again, which must
   still read the same (*alias_ok: colour pages keep their kind). */
static bool vpool_test(void *dev, void *queue, void *sync, void *pool, uint8_t *mem,
                       const char **step, uint32_t *got, bool *rk_ok, const char **rk_step,
                       uint32_t *rk_got, bool *alias_ok, bool *dsame, uint32_t *dgot)
{
    FN(nvnMemoryPoolBuilderSetDefaults, void, void *);
    FN(nvnMemoryPoolBuilderSetDevice, void, void *, void *);
    FN(nvnMemoryPoolBuilderSetFlags, void, void *, int);
    FN(nvnMemoryPoolBuilderSetStorage, void, void *, void *, size_t);
    FN(nvnMemoryPoolInitialize, bool, void *, const void *);
    FN(nvnMemoryPoolFinalize, void, void *);
    FN(nvnMemoryPoolGetBufferAddress, uint64_t, const void *);
    FN(nvnMemoryPoolMapVirtual, bool, void *, int, const void *);
    FN(nvnMemoryPoolInvalidateMappedRange, void, void *, int64_t, size_t);
    FN(nvnQueueSubmitCommands, void, void *, int, const uint64_t *);
    FN(nvnQueueFenceSync, void, void *, void *, int, int);
    FN(nvnQueueFlush, void, void *);
    FN(nvnSyncWait, int, const void *, uint64_t);
    FN(nvnCommandBufferInitialize, bool, void *, void *);
    FN(nvnCommandBufferFinalize, void, void *);
    FN(nvnCommandBufferAddCommandMemory, void, void *, const void *, int64_t, size_t);
    FN(nvnCommandBufferAddControlMemory, void, void *, void *, size_t);
    FN(nvnCommandBufferBeginRecording, void, void *);
    FN(nvnCommandBufferEndRecording, uint64_t, void *);
    FN(nvnCommandBufferCopyBufferToBuffer, void, void *, uint64_t, uint64_t, size_t, int);
    FN(nvnCommandBufferCopyTextureToBuffer, void, void *, const void *, const void *,
       const NvnCopyRegion *, uint64_t, int);
    FN(nvnTextureBuilderSetDefaults, void, void *);
    FN(nvnTextureBuilderSetDevice, void, void *, void *);
    FN(nvnTextureBuilderSetFormat, void, void *, int);
    FN(nvnTextureBuilderSetSize2D, void, void *, int, int);
    FN(nvnTextureBuilderSetStorage, void, void *, const void *, int64_t);
    FN(nvnTextureBuilderGetStorageSize, size_t, const void *);
    FN(nvnTextureBuilderGetStorageClass, int, const void *);
    FN(nvnTextureInitialize, bool, void *, const void *);
    FN(nvnTextureFinalize, void, void *);

    static Blob ppool, ppoolb, vpool, vpoolb, vcmd, vtex, vtexb, vdep, vref, vrefd;
    bool ok = false, have_p = false, have_v = false, have_c = false, have_t = false,
         have_d = false, have_r = false, have_rd = false;
    *rk_ok = false;
    *rk_step = "not reached";
    *rk_got = 0;
    *alias_ok = false;
    *dsame = false;
    *dgot = 0;
    uint8_t *pm = memalign(VP_PAGE, VP_SIZE);
    void *vctl = malloc(CTL_SIZE);
    *step = "memory";
    if (!pm || !vctl) {
        goto out;
    }
    for (uint32_t i = 0; i < VP_SIZE / 4; i++) {
        ((uint32_t *)pm)[i] = (i < VP_PAGE / 4 ? 0x11000000u : 0x22000000u) | (i % (VP_PAGE / 4));
    }
    armDCacheFlush(pm, VP_SIZE);
    /* The reference textures' storage holds the same words as the page the
       virtual pool's textures lie on. */
    memcpy(mem + VP_REF_OFF, pm, VP_PAGE);
    memcpy(mem + VP_REF_OFF + VP_PAGE, pm, VP_PAGE);
    armDCacheFlush(mem + VP_REF_OFF, 2 * VP_PAGE);

    *step = "physical pool";
    nvnMemoryPoolBuilderSetDefaults(&ppoolb);
    nvnMemoryPoolBuilderSetDevice(&ppoolb, dev);
    nvnMemoryPoolBuilderSetFlags(&ppoolb, NVN_POOL_PHYSICAL | NVN_POOL_CPU_NO_ACCESS |
                                              NVN_POOL_GPU_NO_ACCESS | NVN_POOL_COMPRESSIBLE);
    nvnMemoryPoolBuilderSetStorage(&ppoolb, pm, VP_SIZE);
    if (!(have_p = nvnMemoryPoolInitialize(&ppool, &ppoolb))) {
        goto out;
    }
    *step = "virtual pool";
    nvnMemoryPoolBuilderSetDefaults(&vpoolb);
    nvnMemoryPoolBuilderSetDevice(&vpoolb, dev);
    nvnMemoryPoolBuilderSetFlags(&vpoolb, NVN_POOL_VIRTUAL | NVN_POOL_CPU_NO_ACCESS |
                                              NVN_POOL_GPU_CACHED | NVN_POOL_COMPRESSIBLE);
    nvnMemoryPoolBuilderSetStorage(&vpoolb, NULL, VP_SIZE);
    if (!(have_v = nvnMemoryPoolInitialize(&vpool, &vpoolb))) {
        goto out;
    }
    *step = "GPU range";
    uint64_t va = nvnMemoryPoolGetBufferAddress(&vpool);
    uint64_t rb = nvnMemoryPoolGetBufferAddress(pool);
    if (!va || !rb) {
        goto out;
    }
    rb += VP_RB_OFF;
    *step = "command buffer";
    if (!(have_c = nvnCommandBufferInitialize(&vcmd, dev))) {
        goto out;
    }
    nvnCommandBufferAddControlMemory(&vcmd, vctl, CTL_SIZE);
    VpRec r = {queue,
               sync,
               pool,
               &vcmd,
               mem,
               0,
               nvnCommandBufferAddCommandMemory,
               nvnCommandBufferBeginRecording,
               nvnCommandBufferEndRecording,
               nvnQueueSubmitCommands,
               nvnQueueFenceSync,
               nvnQueueFlush,
               nvnSyncWait,
               nvnMemoryPoolInvalidateMappedRange};

    /* Every request carries the class of what lies there (0x100: buffers and
       colour textures, as the Switch 2 driver answers); its page kind is
       generic memory. */
    const int32_t cls = (int32_t)O2N_NVN_CLASS_DEFAULT;
    *step = "map";
    const NvnMapRequest m1 = {(const NvnPool *)&ppool, VP_PAGE, 0, VP_PAGE, cls, 0};
    if (!nvnMemoryPoolMapVirtual(&vpool, 1, &m1)) {
        goto out;
    }
    *step = "GPU copy from the mapped page";
    vp_begin(&r);
    nvnCommandBufferCopyBufferToBuffer(&vcmd, va, rb, 256, 0);
    if (!vp_run(&r, 0, 256, 0x22000000u, 1, ~0u, got)) {
        goto out;
    }
    *step = "remap";
    const NvnMapRequest m2[2] = {{NULL, 0, 0, VP_PAGE, 0, 0},
                                 {(const NvnPool *)&ppool, 0, VP_PAGE, VP_PAGE, cls, 0}};
    if (!nvnMemoryPoolMapVirtual(&vpool, 2, m2)) {
        goto out;
    }
    *step = "GPU copy from the remapped page";
    vp_begin(&r);
    nvnCommandBufferCopyBufferToBuffer(&vcmd, va + VP_PAGE, rb, 256, 0);
    if (!vp_run(&r, 0, 256, 0x11000000u, 1, ~0u, got)) {
        goto out;
    }
    *step = "texture in the virtual pool";
    nvnTextureBuilderSetDefaults(&vtexb);
    nvnTextureBuilderSetDevice(&vtexb, dev);
    nvnTextureBuilderSetFormat(&vtexb, NVN_FORMAT_RGBA8);
    nvnTextureBuilderSetSize2D(&vtexb, VP_TEX_W, VP_TEX_W);
    nvnTextureBuilderSetStorage(&vtexb, &vpool, VP_PAGE);
    if (nvnTextureBuilderGetStorageSize(&vtexb) > VP_PAGE ||
        nvnTextureBuilderGetStorageClass(&vtexb) != cls ||
        !(have_t = nvnTextureInitialize(&vtex, &vtexb))) {
        goto out;
    }
    *step = "reference texture in the self-test's pool";
    nvnTextureBuilderSetStorage(&vtexb, pool, VP_REF_OFF);
    if (!(have_r = nvnTextureInitialize(&vref, &vtexb))) {
        goto out;
    }
    *step = "GPU copy from the texture";
    vp_begin(&r);
    const NvnCopyRegion rg = {0, 0, 0, VP_TEX_W, VP_TEX_W, 1};
    nvnCommandBufferCopyTextureToBuffer(&vcmd, &vtex, NULL, &rg, rb + 0x1000, 0);
    nvnCommandBufferCopyTextureToBuffer(&vcmd, &vref, NULL, &rg, rb + 0x1800, 0);
    if (!vp_run(&r, 0x1000, VP_REF_BYTES, 0x11000000u, 0, 0xff000000u, got)) {
        goto out;
    }
    *step = "texture reads as the same texture in a normal pool";
    if (!vp_same(&r, 0x1000, 0x1800, VP_REF_BYTES, got)) {
        goto out;
    }
    *step = "done";
    ok = true;

    /* A depth texture on the same page: it gets the pool's depth range with
       its kind there, and is read out next to the same depth texture in the
       self-test's pool (deko3d gives that one its kind the same way). The
       words differ from the colour texture's (the copy engine reads a depth
       page through its kind), so only the comparison says something; it is
       reported (*dsame), and the verdict is that the kind change and the
       copy work: depth on generic pages faults. */
    *rk_step = "depth texture";
    nvnTextureBuilderSetFormat(&vtexb, 0x35); /* DEPTH24_STENCIL8 */
    nvnTextureBuilderSetStorage(&vtexb, &vpool, VP_PAGE);
    if (nvnTextureBuilderGetStorageSize(&vtexb) > VP_PAGE ||
        nvnTextureBuilderGetStorageClass(&vtexb) != 0x105 ||
        !(have_d = nvnTextureInitialize(&vdep, &vtexb))) {
        goto out;
    }
    *rk_step = "reference depth texture in the self-test's pool";
    nvnTextureBuilderSetStorage(&vtexb, pool, VP_REF_OFF + VP_PAGE);
    if (!(have_rd = nvnTextureInitialize(&vrefd, &vtexb))) {
        goto out;
    }
    *rk_step = "GPU copy from the depth texture";
    vp_begin(&r);
    nvnCommandBufferCopyTextureToBuffer(&vcmd, &vdep, NULL, &rg, rb + 0x1000, 0);
    nvnCommandBufferCopyTextureToBuffer(&vcmd, &vrefd, NULL, &rg, rb + 0x1800, 0);
    if (!vp_run(&r, 0x1000, VP_REF_BYTES, 0, 0, 0, rk_got)) {
        goto out;
    }
    *dsame = vp_same(&r, 0x1000, 0x1800, VP_REF_BYTES, dgot);
    *rk_step = "done";
    *rk_ok = true;
    vp_begin(&r);
    nvnCommandBufferCopyTextureToBuffer(&vcmd, &vtex, NULL, &rg, rb + 0x1000, 0);
    nvnCommandBufferCopyTextureToBuffer(&vcmd, &vref, NULL, &rg, rb + 0x1800, 0);
    *alias_ok = vp_run(&r, 0x1000, VP_REF_BYTES, 0x11000000u, 0, 0xff000000u, rk_got) &&
                vp_same(&r, 0x1000, 0x1800, VP_REF_BYTES, rk_got);
out:
    if (have_rd) {
        nvnTextureFinalize(&vrefd);
    }
    if (have_r) {
        nvnTextureFinalize(&vref);
    }
    if (have_d) {
        nvnTextureFinalize(&vdep);
    }
    if (have_t) {
        nvnTextureFinalize(&vtex);
    }
    if (have_c) {
        nvnCommandBufferFinalize(&vcmd);
    }
    if (have_v) {
        nvnMemoryPoolFinalize(&vpool); /* unmaps what is still mapped */
    }
    if (have_p) {
        nvnMemoryPoolFinalize(&ppool);
    }
    free(vctl);
    free(pm);
    return ok;
}

/* Memory given back from GPU-only pools and virtual pool runs mapped at
   their first use (o2n/giveback.h, nvn_vpool.c), the way a game's pools
   meet them: 4 MiB the runtime maps itself in its side range (memory a game
   maps itself is covered the same way), all zero but two pages, as a
   physical pool the CPU may not touch: the zero pages are given back. A
   virtual pool maps all of it before anything points into it: the run
   waits. A texture at 3 MiB (on one of the two pages, which holds the words
   of the reference texture in the self-test's pool) maps its 2 MiB window
   only, and must read as that reference texture. A CPU read of a page still
   given back is mapped again by the exception entry. The pool's address
   maps the rest, and a GPU copy of the first page must give the words the
   CPU wrote there. The verdict (g_nvn_gb_test) decides whether games' pools
   give memory back. */
#define GBT_SIZE (4u << 20)
#define GBT_TEX (3u << 20)
#define GBT_WIN (2u << 20)
static bool gb_test(void *dev, void *queue, void *sync, void *pool, uint8_t *mem,
                    const char **step, uint32_t *got)
{
    FN(nvnMemoryPoolBuilderSetDefaults, void, void *);
    FN(nvnMemoryPoolBuilderSetDevice, void, void *, void *);
    FN(nvnMemoryPoolBuilderSetFlags, void, void *, int);
    FN(nvnMemoryPoolBuilderSetStorage, void, void *, void *, size_t);
    FN(nvnMemoryPoolInitialize, bool, void *, const void *);
    FN(nvnMemoryPoolFinalize, void, void *);
    FN(nvnMemoryPoolGetBufferAddress, uint64_t, const void *);
    FN(nvnMemoryPoolMapVirtual, bool, void *, int, const void *);
    FN(nvnMemoryPoolInvalidateMappedRange, void, void *, int64_t, size_t);
    FN(nvnQueueSubmitCommands, void, void *, int, const uint64_t *);
    FN(nvnQueueFenceSync, void, void *, void *, int, int);
    FN(nvnQueueFlush, void, void *);
    FN(nvnSyncWait, int, const void *, uint64_t);
    FN(nvnCommandBufferInitialize, bool, void *, void *);
    FN(nvnCommandBufferFinalize, void, void *);
    FN(nvnCommandBufferAddCommandMemory, void, void *, const void *, int64_t, size_t);
    FN(nvnCommandBufferAddControlMemory, void, void *, void *, size_t);
    FN(nvnCommandBufferBeginRecording, void, void *);
    FN(nvnCommandBufferEndRecording, uint64_t, void *);
    FN(nvnCommandBufferCopyBufferToBuffer, void, void *, uint64_t, uint64_t, size_t, int);
    FN(nvnCommandBufferCopyTextureToBuffer, void, void *, const void *, const void *,
       const NvnCopyRegion *, uint64_t, int);
    FN(nvnTextureBuilderSetDefaults, void, void *);
    FN(nvnTextureBuilderSetDevice, void, void *, void *);
    FN(nvnTextureBuilderSetFormat, void, void *, int);
    FN(nvnTextureBuilderSetSize2D, void, void *, int, int);
    FN(nvnTextureBuilderSetStorage, void, void *, const void *, int64_t);
    FN(nvnTextureInitialize, bool, void *, const void *);
    FN(nvnTextureFinalize, void, void *);

    static Blob ppool, ppoolb, vpool, vpoolb, cmd, tex, texb, ref;
    bool ok = false, have_p = false, have_v = false, have_c = false, have_t = false,
         have_r = false, mapped = false;
    uint64_t a = g_o2n_gate.lazy_side ? g_o2n_gate.lazy_side + O2N_SIDE_SIZE - GBT_SIZE : 0;
    void *ctl = malloc(CTL_SIZE);
    *got = 0;
    *step = "the runtime's side range (none without lazy memory: not tested, so off)";
    if (!ctl || !a || o2n_commit_svc_map(a, GBT_SIZE) != 0) {
        goto out;
    }
    mapped = true;
    uint32_t *w0 = (uint32_t *)(uintptr_t)a, *wt = (uint32_t *)(uintptr_t)(a + GBT_TEX);
    for (uint32_t i = 0; i < VP_PAGE / 4; i++) {
        w0[i] = 0x33000000u | i;
        wt[i] = 0x11000000u | i; /* the reference texture's words */
    }
    armDCacheFlush(w0, VP_PAGE);
    armDCacheFlush(wt, VP_PAGE);

    *step = "physical pool";
    nvnMemoryPoolBuilderSetDefaults(&ppoolb);
    nvnMemoryPoolBuilderSetDevice(&ppoolb, dev);
    nvnMemoryPoolBuilderSetFlags(&ppoolb, NVN_POOL_PHYSICAL | NVN_POOL_CPU_NO_ACCESS |
                                              NVN_POOL_GPU_NO_ACCESS | NVN_POOL_COMPRESSIBLE);
    nvnMemoryPoolBuilderSetStorage(&ppoolb, (void *)(uintptr_t)a, GBT_SIZE);
    if (!(have_p = nvnMemoryPoolInitialize(&ppool, &ppoolb))) {
        goto out;
    }
    NvnPoolHost *ph = &g_nvn.pools[((const NvnPool *)&ppool)->slot - 1];
    const uint64_t given = GBT_SIZE - 2 * VP_PAGE;
    *step = "zero pages given back";
    *got = (uint32_t)(__atomic_load_n(&ph->gb_bytes, __ATOMIC_ACQUIRE) >> 10);
    if (__atomic_load_n(&ph->gb_bytes, __ATOMIC_ACQUIRE) != given ||
        !o2n_gb_is_out(&g_o2n_gb, a + VP_PAGE) || o2n_gb_is_out(&g_o2n_gb, a) ||
        o2n_gb_is_out(&g_o2n_gb, a + GBT_TEX)) {
        goto out;
    }
    *step = "virtual pool";
    nvnMemoryPoolBuilderSetDefaults(&vpoolb);
    nvnMemoryPoolBuilderSetDevice(&vpoolb, dev);
    nvnMemoryPoolBuilderSetFlags(&vpoolb, NVN_POOL_VIRTUAL | NVN_POOL_CPU_NO_ACCESS |
                                              NVN_POOL_GPU_CACHED | NVN_POOL_COMPRESSIBLE);
    nvnMemoryPoolBuilderSetStorage(&vpoolb, NULL, GBT_SIZE);
    if (!(have_v = nvnMemoryPoolInitialize(&vpool, &vpoolb))) {
        goto out;
    }
    NvnPoolHost *vh = &g_nvn.pools[((const NvnPool *)&vpool)->slot - 1];
    *step = "a map before first use waits";
    const NvnMapRequest m = {(const NvnPool *)&ppool, 0, 0, GBT_SIZE,
                             (int32_t)O2N_NVN_CLASS_DEFAULT, 0};
    if (!nvnMemoryPoolMapVirtual(&vpool, 1, &m)) {
        goto out;
    }
    *got = __atomic_load_n(&vh->vpend, __ATOMIC_ACQUIRE);
    if (*got != 1 || o2n_gb_out(&g_o2n_gb, a, GBT_SIZE) != given) {
        goto out;
    }
    *step = "a texture maps its window";
    nvnTextureBuilderSetDefaults(&texb);
    nvnTextureBuilderSetDevice(&texb, dev);
    nvnTextureBuilderSetFormat(&texb, NVN_FORMAT_RGBA8);
    nvnTextureBuilderSetSize2D(&texb, VP_TEX_W, VP_TEX_W);
    nvnTextureBuilderSetStorage(&texb, &vpool, GBT_TEX);
    if (!(have_t = nvnTextureInitialize(&tex, &texb))) {
        goto out;
    }
    *got = __atomic_load_n(&vh->vpend, __ATOMIC_ACQUIRE);
    if (*got != 1 || o2n_gb_out(&g_o2n_gb, a + GBT_WIN, GBT_WIN) != 0 ||
        o2n_gb_out(&g_o2n_gb, a, GBT_WIN) != GBT_WIN - VP_PAGE) {
        goto out;
    }
    *step = "reference texture in the self-test's pool";
    nvnTextureBuilderSetStorage(&texb, pool, VP_REF_OFF);
    if (!(have_r = nvnTextureInitialize(&ref, &texb))) {
        goto out;
    }
    *step = "command buffer";
    uint64_t rb = nvnMemoryPoolGetBufferAddress(pool);
    if (!rb || !(have_c = nvnCommandBufferInitialize(&cmd, dev))) {
        goto out;
    }
    rb += VP_RB_OFF;
    nvnCommandBufferAddControlMemory(&cmd, ctl, CTL_SIZE);
    VpRec r = {queue,
               sync,
               pool,
               &cmd,
               mem,
               0,
               nvnCommandBufferAddCommandMemory,
               nvnCommandBufferBeginRecording,
               nvnCommandBufferEndRecording,
               nvnQueueSubmitCommands,
               nvnQueueFenceSync,
               nvnQueueFlush,
               nvnSyncWait,
               nvnMemoryPoolInvalidateMappedRange};
    const NvnCopyRegion rg = {0, 0, 0, VP_TEX_W, VP_TEX_W, 1};
    *step = "GPU copy from the texture";
    vp_begin(&r);
    nvnCommandBufferCopyTextureToBuffer(&cmd, &tex, NULL, &rg, rb + 0x1000, 0);
    nvnCommandBufferCopyTextureToBuffer(&cmd, &ref, NULL, &rg, rb + 0x1800, 0);
    if (!vp_run(&r, 0x1000, VP_REF_BYTES, 0x11000000u, 0, 0xff000000u, got)) {
        goto out;
    }
    *step = "the texture reads as the same texture in a normal pool";
    if (!vp_same(&r, 0x1000, 0x1800, VP_REF_BYTES, got)) {
        goto out;
    }
    *step = "a CPU read of a page given back";
    uint64_t f0 = __atomic_load_n(&g_o2n_gb.faults, __ATOMIC_RELAXED);
    *got = *(volatile uint32_t *)(uintptr_t)(a + VP_PAGE + 0x40);
    if (*got != 0 || __atomic_load_n(&g_o2n_gb.faults, __ATOMIC_RELAXED) != f0 + 1 ||
        o2n_gb_is_out(&g_o2n_gb, a + VP_PAGE)) {
        goto out;
    }
    *step = "the pool's address maps the rest";
    uint64_t va = nvnMemoryPoolGetBufferAddress(&vpool);
    *got = __atomic_load_n(&vh->vpend, __ATOMIC_ACQUIRE);
    if (!va || *got != 0 || o2n_gb_out(&g_o2n_gb, a, GBT_SIZE) != 0) {
        goto out;
    }
    *step = "GPU copy from the first page";
    vp_begin(&r);
    nvnCommandBufferCopyBufferToBuffer(&cmd, va, rb, 256, 0);
    if (!vp_run(&r, 0, 256, 0x33000000u, 1, ~0u, got)) {
        goto out;
    }
    *step = "done";
    ok = true;
out:
    if (have_r) {
        nvnTextureFinalize(&ref);
    }
    if (have_t) {
        nvnTextureFinalize(&tex);
    }
    if (have_c) {
        nvnCommandBufferFinalize(&cmd);
    }
    if (have_v) {
        nvnMemoryPoolFinalize(&vpool);
    }
    if (have_p) {
        nvnMemoryPoolFinalize(&ppool); /* maps what is still given back */
    }
    if (mapped) {
        if (o2n_commit_svc_unmap(a, GBT_SIZE) != 0) {
            O2N_ERR("NVN self-test: giving the side range's 4 MiB back failed");
        }
        (void)o2n_gb_forget(&g_o2n_gb, a, GBT_SIZE);
    }
    free(ctl);
    return ok;
}

/* Image mappings of the runtime's own (nvn_vpool.c): a pool whose memory
   block is made without deko3d's image mappings, a colour and a depth
   texture in it over the same words as reference textures in the
   self-test's pool, all read back by GPU copies. The colour textures must
   read the same, the depth copy must work (its words are reported, as in
   the virtual pool test). The verdict (g_nvn_ximg_test) decides whether
   blocks without deko3d's image mappings get them. */
/* The GPU driver's memory at the steps of the test below (o2n_nv_status):
   what a plain block, a generic mapping and a depth mapping take from it. */
typedef struct {
    uint32_t n;
    char text[200];
} NvSteps;

static void nv_step(NvSteps *s, const char *name)
{
    uint32_t sz[4], err;
    size_t len = strlen(s->text);
    if (len >= sizeof(s->text) - 1) {
        return;
    }
    if (o2n_nv_status(sz, &err) != 0) {
        snprintf(s->text + len, sizeof(s->text) - len, "%s%s ?", s->n++ ? ", " : "", name);
        return;
    }
    snprintf(s->text + len, sizeof(s->text) - len, "%s%s %u/%u/%u/%u", s->n++ ? ", " : "", name,
             sz[0] >> 10, sz[1] >> 10, sz[2] >> 10, sz[3] >> 10);
}

static bool ximg_test(void *dev, void *queue, void *sync, void *pool, uint8_t *mem,
                      const char **step, uint32_t *got, bool *dsame, uint32_t *dgot)
{
    NvSteps nvs = {0, ""};
    nv_step(&nvs, "before");
    FN(nvnMemoryPoolBuilderSetDefaults, void, void *);
    FN(nvnMemoryPoolBuilderSetDevice, void, void *, void *);
    FN(nvnMemoryPoolBuilderSetFlags, void, void *, int);
    FN(nvnMemoryPoolBuilderSetStorage, void, void *, void *, size_t);
    FN(nvnMemoryPoolInitialize, bool, void *, const void *);
    FN(nvnMemoryPoolFinalize, void, void *);
    FN(nvnMemoryPoolGetBufferAddress, uint64_t, const void *);
    FN(nvnMemoryPoolMapVirtual, bool, void *, int, const void *);
    FN(nvnMemoryPoolInvalidateMappedRange, void, void *, int64_t, size_t);
    FN(nvnQueueSubmitCommands, void, void *, int, const uint64_t *);
    FN(nvnQueueFenceSync, void, void *, void *, int, int);
    FN(nvnQueueFlush, void, void *);
    FN(nvnSyncWait, int, const void *, uint64_t);
    FN(nvnCommandBufferInitialize, bool, void *, void *);
    FN(nvnCommandBufferFinalize, void, void *);
    FN(nvnCommandBufferAddCommandMemory, void, void *, const void *, int64_t, size_t);
    FN(nvnCommandBufferAddControlMemory, void, void *, void *, size_t);
    FN(nvnCommandBufferBeginRecording, void, void *);
    FN(nvnCommandBufferEndRecording, uint64_t, void *);
    FN(nvnCommandBufferCopyBufferToBuffer, void, void *, uint64_t, uint64_t, size_t, int);
    FN(nvnCommandBufferCopyTextureToBuffer, void, void *, const void *, const void *,
       const NvnCopyRegion *, uint64_t, int);
    FN(nvnTextureBuilderSetDefaults, void, void *);
    FN(nvnTextureBuilderSetDevice, void, void *, void *);
    FN(nvnTextureBuilderSetFormat, void, void *, int);
    FN(nvnTextureBuilderSetSize2D, void, void *, int, int);
    FN(nvnTextureBuilderSetStorage, void, void *, const void *, int64_t);
    FN(nvnTextureInitialize, bool, void *, const void *);
    FN(nvnTextureFinalize, void, void *);

    static Blob xpool, xpoolb, cmd, tex, texb, dep, ref, refd;
    bool ok = false, have_p = false, have_c = false, have_t = false, have_d = false,
         have_r = false, have_rd = false;
    uint8_t *xm = memalign(VP_PAGE, 2 * VP_PAGE);
    void *ctl = malloc(CTL_SIZE);
    *got = 0;
    *dsame = false;
    *dgot = 0;
    *step = "memory";
    if (!xm || !ctl) {
        goto out;
    }
    memcpy(xm, mem + VP_REF_OFF, 2 * VP_PAGE); /* the reference textures' words */
    armDCacheFlush(xm, 2 * VP_PAGE);
    *step = "pool";
    nvnMemoryPoolBuilderSetDefaults(&xpoolb);
    nvnMemoryPoolBuilderSetDevice(&xpoolb, dev);
    nvnMemoryPoolBuilderSetFlags(&xpoolb, NVN_POOL_CPU_CACHED | NVN_POOL_GPU_CACHED);
    nvnMemoryPoolBuilderSetStorage(&xpoolb, xm, 2 * VP_PAGE);
    if (!(have_p = nvnMemoryPoolInitialize(&xpool, &xpoolb))) {
        goto out;
    }
    NvnPoolHost *xh = &g_nvn.pools[((const NvnPool *)&xpool)->slot - 1];
    *step = "colour texture on a block without deko3d's image mappings";
    nvnTextureBuilderSetDefaults(&texb);
    nvnTextureBuilderSetDevice(&texb, dev);
    nvnTextureBuilderSetFormat(&texb, NVN_FORMAT_RGBA8);
    nvnTextureBuilderSetSize2D(&texb, VP_TEX_W, VP_TEX_W);
    nvnTextureBuilderSetStorage(&texb, &xpool, 0);
    __atomic_store_n(&g_nvn_force_noimage, 1, __ATOMIC_RELEASE);
    have_t = nvnTextureInitialize(&tex, &texb);
    __atomic_store_n(&g_nvn_force_noimage, 0, __ATOMIC_RELEASE);
    if (!have_t || !(xh->ximg || (xh->ranges && xh->ranges->ximg))) {
        goto out;
    }
    nv_step(&nvs, "plain block + generic mapping");
    *step = "reference texture in the self-test's pool";
    nvnTextureBuilderSetStorage(&texb, pool, VP_REF_OFF);
    if (!(have_r = nvnTextureInitialize(&ref, &texb))) {
        goto out;
    }
    *step = "command buffer";
    uint64_t rb = nvnMemoryPoolGetBufferAddress(pool);
    if (!rb || !(have_c = nvnCommandBufferInitialize(&cmd, dev))) {
        goto out;
    }
    rb += VP_RB_OFF;
    nvnCommandBufferAddControlMemory(&cmd, ctl, CTL_SIZE);
    VpRec r = {queue,
               sync,
               pool,
               &cmd,
               mem,
               0,
               nvnCommandBufferAddCommandMemory,
               nvnCommandBufferBeginRecording,
               nvnCommandBufferEndRecording,
               nvnQueueSubmitCommands,
               nvnQueueFenceSync,
               nvnQueueFlush,
               nvnSyncWait,
               nvnMemoryPoolInvalidateMappedRange};
    const NvnCopyRegion rg = {0, 0, 0, VP_TEX_W, VP_TEX_W, 1};
    *step = "GPU copy from the colour texture";
    vp_begin(&r);
    nvnCommandBufferCopyTextureToBuffer(&cmd, &tex, NULL, &rg, rb + 0x1000, 0);
    nvnCommandBufferCopyTextureToBuffer(&cmd, &ref, NULL, &rg, rb + 0x1800, 0);
    if (!vp_run(&r, 0x1000, VP_REF_BYTES, 0x11000000u, 0, 0xff000000u, got)) {
        goto out;
    }
    *step = "the colour texture reads as the same texture in a normal pool";
    if (!vp_same(&r, 0x1000, 0x1800, VP_REF_BYTES, got)) {
        goto out;
    }
    if (g_nvn_vp_rekind != 1) {
        *step = "done (no depth texture: depth kinds failed the virtual pool test)";
        ok = true;
        goto out;
    }
    *step = "depth texture";
    nvnTextureBuilderSetFormat(&texb, 0x35); /* DEPTH24_STENCIL8 */
    nvnTextureBuilderSetStorage(&texb, &xpool, VP_PAGE);
    if (!(have_d = nvnTextureInitialize(&dep, &texb))) {
        goto out;
    }
    nv_step(&nvs, "+ depth mapping");
    *step = "reference depth texture in the self-test's pool";
    nvnTextureBuilderSetStorage(&texb, pool, VP_REF_OFF + VP_PAGE);
    if (!(have_rd = nvnTextureInitialize(&refd, &texb))) {
        goto out;
    }
    *step = "GPU copy from the depth texture";
    vp_begin(&r);
    nvnCommandBufferCopyTextureToBuffer(&cmd, &dep, NULL, &rg, rb + 0x1000, 0);
    nvnCommandBufferCopyTextureToBuffer(&cmd, &refd, NULL, &rg, rb + 0x1800, 0);
    if (!vp_run(&r, 0x1000, VP_REF_BYTES, 0, 0, 0, got)) {
        goto out;
    }
    *dsame = vp_same(&r, 0x1000, 0x1800, VP_REF_BYTES, dgot);
    *step = "done";
    ok = true;
out:
    __atomic_store_n(&g_nvn_force_noimage, 0, __ATOMIC_RELEASE);
    if (have_rd) {
        nvnTextureFinalize(&refd);
    }
    if (have_d) {
        nvnTextureFinalize(&dep);
    }
    if (have_r) {
        nvnTextureFinalize(&ref);
    }
    if (have_t) {
        nvnTextureFinalize(&tex);
    }
    if (have_c) {
        nvnCommandBufferFinalize(&cmd);
    }
    if (have_p) {
        nvnMemoryPoolFinalize(&xpool);
    }
    free(ctl);
    free(xm);
    nv_step(&nvs, "after");
    O2N_INFO_LONG("NVN self-test: GPU driver memory (GetStatus, KiB) for image mappings of the "
             "runtime's own over 128 KiB: %s",
             nvs.text);
    return ok;
}

/* A depth texture that does not start on a 64 KiB page, in image mappings
   of the runtime's own (nvn_dk.c tex_init, g_nvn_ximg_offpage): in a pool
   of two pages, a colour texture at the start of the first page and one in
   the second, a Z24S8 texture from the middle of the first page on (its
   kind goes to both pages), and the same depth texture at the start of the
   second page as the reference. Both depth textures cleared by the GPU
   must read the same, and not zero; both colour textures must still read
   their words, as the same texture in the self-test's pool does. The
   verdict decides whether games' depth textures may lie so. */
#define OP_DEP_OFF 0x8000u
#define OP_LAST_OFF 0x1C000u
static bool ximg_offpage_test(void *dev, void *queue, void *sync, void *pool, uint8_t *mem,
                              const char **step, uint32_t *got)
{
    FN(nvnMemoryPoolBuilderSetDefaults, void, void *);
    FN(nvnMemoryPoolBuilderSetDevice, void, void *, void *);
    FN(nvnMemoryPoolBuilderSetFlags, void, void *, int);
    FN(nvnMemoryPoolBuilderSetStorage, void, void *, void *, size_t);
    FN(nvnMemoryPoolInitialize, bool, void *, const void *);
    FN(nvnMemoryPoolFinalize, void, void *);
    FN(nvnMemoryPoolGetBufferAddress, uint64_t, const void *);
    FN(nvnMemoryPoolInvalidateMappedRange, void, void *, int64_t, size_t);
    FN(nvnQueueSubmitCommands, void, void *, int, const uint64_t *);
    FN(nvnQueueFenceSync, void, void *, void *, int, int);
    FN(nvnQueueFlush, void, void *);
    FN(nvnSyncWait, int, const void *, uint64_t);
    FN(nvnCommandBufferInitialize, bool, void *, void *);
    FN(nvnCommandBufferFinalize, void, void *);
    FN(nvnCommandBufferAddCommandMemory, void, void *, const void *, int64_t, size_t);
    FN(nvnCommandBufferAddControlMemory, void, void *, void *, size_t);
    FN(nvnCommandBufferBeginRecording, void, void *);
    FN(nvnCommandBufferEndRecording, uint64_t, void *);
    FN(nvnCommandBufferSetRenderTargets, void, void *, int, const void *const *,
       const void *const *, const void *, const void *);
    FN(nvnCommandBufferClearDepthStencil, void, void *, float, int, int, int);
    FN(nvnCommandBufferCopyTextureToBuffer, void, void *, const void *, const void *,
       const NvnCopyRegion *, uint64_t, int);
    FN(nvnTextureBuilderSetDefaults, void, void *);
    FN(nvnTextureBuilderSetDevice, void, void *, void *);
    FN(nvnTextureBuilderSetFormat, void, void *, int);
    FN(nvnTextureBuilderSetSize2D, void, void *, int, int);
    FN(nvnTextureBuilderSetStorage, void, void *, const void *, int64_t);
    FN(nvnTextureInitialize, bool, void *, const void *);
    FN(nvnTextureFinalize, void, void *);

    static Blob opool, opoolb, cmd, texb, col0, col1, ref, dep, refd;
    bool ok = false, have_p = false, have_c = false, have_0 = false, have_1 = false,
         have_r = false, have_d = false, have_rd = false;
    uint8_t *om = memalign(VP_PAGE, VP_SIZE);
    void *ctl = malloc(CTL_SIZE);
    *got = 0;
    *step = "memory";
    if (!om || !ctl) {
        goto out;
    }
    memset(om, 0, VP_SIZE);
    memcpy(om, mem + VP_REF_OFF, VP_REF_BYTES); /* the colour reference's words, twice */
    memcpy(om + OP_LAST_OFF, mem + VP_REF_OFF, VP_REF_BYTES);
    armDCacheFlush(om, VP_SIZE);
    *step = "pool";
    nvnMemoryPoolBuilderSetDefaults(&opoolb);
    nvnMemoryPoolBuilderSetDevice(&opoolb, dev);
    nvnMemoryPoolBuilderSetFlags(&opoolb, NVN_POOL_CPU_CACHED | NVN_POOL_GPU_CACHED);
    nvnMemoryPoolBuilderSetStorage(&opoolb, om, VP_SIZE);
    if (!(have_p = nvnMemoryPoolInitialize(&opool, &opoolb))) {
        goto out;
    }
    *step = "colour textures";
    nvnTextureBuilderSetDefaults(&texb);
    nvnTextureBuilderSetDevice(&texb, dev);
    nvnTextureBuilderSetFormat(&texb, NVN_FORMAT_RGBA8);
    nvnTextureBuilderSetSize2D(&texb, VP_TEX_W, VP_TEX_W);
    nvnTextureBuilderSetStorage(&texb, &opool, 0);
    __atomic_store_n(&g_nvn_force_noimage, 1, __ATOMIC_RELEASE);
    have_0 = nvnTextureInitialize(&col0, &texb);
    nvnTextureBuilderSetStorage(&texb, &opool, OP_LAST_OFF);
    have_1 = have_0 && nvnTextureInitialize(&col1, &texb);
    __atomic_store_n(&g_nvn_force_noimage, 0, __ATOMIC_RELEASE);
    nvnTextureBuilderSetStorage(&texb, pool, VP_REF_OFF);
    if (!have_1 || !(have_r = nvnTextureInitialize(&ref, &texb))) {
        goto out;
    }
    *step = "depth textures";
    nvnTextureBuilderSetFormat(&texb, 0x35); /* DEPTH24_STENCIL8 */
    nvnTextureBuilderSetStorage(&texb, &opool, OP_DEP_OFF);
    if (!(have_d = nvnTextureInitialize(&dep, &texb))) {
        goto out;
    }
    nvnTextureBuilderSetStorage(&texb, &opool, VP_PAGE);
    if (!(have_rd = nvnTextureInitialize(&refd, &texb))) {
        goto out;
    }
    *step = "command buffer";
    uint64_t rb = nvnMemoryPoolGetBufferAddress(pool);
    if (!rb || !(have_c = nvnCommandBufferInitialize(&cmd, dev))) {
        goto out;
    }
    rb += VP_RB_OFF;
    nvnCommandBufferAddControlMemory(&cmd, ctl, CTL_SIZE);
    VpRec r = {queue,
               sync,
               pool,
               &cmd,
               mem,
               0,
               nvnCommandBufferAddCommandMemory,
               nvnCommandBufferBeginRecording,
               nvnCommandBufferEndRecording,
               nvnQueueSubmitCommands,
               nvnQueueFenceSync,
               nvnQueueFlush,
               nvnSyncWait,
               nvnMemoryPoolInvalidateMappedRange};
    /* The clears run to the end before the copies read the textures. */
    *step = "GPU clear of the depth textures";
    vp_begin(&r);
    nvnCommandBufferSetRenderTargets(&cmd, 0, NULL, NULL, &dep, NULL);
    nvnCommandBufferClearDepthStencil(&cmd, 1.0f, 1, 0x5A, 0xFF);
    nvnCommandBufferSetRenderTargets(&cmd, 0, NULL, NULL, &refd, NULL);
    nvnCommandBufferClearDepthStencil(&cmd, 1.0f, 1, 0x5A, 0xFF);
    if (!vp_run(&r, 0, 0, 0, 0, 0, got)) {
        goto out;
    }
    const NvnCopyRegion rg = {0, 0, 0, VP_TEX_W, VP_TEX_W, 1};
    *step = "GPU copies";
    vp_begin(&r);
    nvnCommandBufferCopyTextureToBuffer(&cmd, &ref, NULL, &rg, rb, 0);
    nvnCommandBufferCopyTextureToBuffer(&cmd, &dep, NULL, &rg, rb + 0x1000, 0);
    nvnCommandBufferCopyTextureToBuffer(&cmd, &refd, NULL, &rg, rb + 0x1400, 0);
    nvnCommandBufferCopyTextureToBuffer(&cmd, &col0, NULL, &rg, rb + 0x1800, 0);
    nvnCommandBufferCopyTextureToBuffer(&cmd, &col1, NULL, &rg, rb + 0x1C00, 0);
    if (!vp_run(&r, 0, 0, 0, 0, 0, got)) {
        goto out;
    }
    *step = "the depth texture off its page reads as the one on its page";
    if (!vp_same(&r, 0x1000, 0x1400, VP_REF_BYTES, got)) {
        goto out;
    }
    *step = "the cleared depth texture reads not zero";
    *got = *(const uint32_t *)(mem + VP_RB_OFF + 0x1000);
    if (!*got) {
        goto out;
    }
    *step = "the colour texture in its first page keeps its words";
    if (!vp_same(&r, 0x1800, 0, VP_REF_BYTES, got)) {
        goto out;
    }
    *step = "the colour texture in its last page keeps its words";
    if (!vp_same(&r, 0x1C00, 0, VP_REF_BYTES, got)) {
        goto out;
    }
    *step = "done";
    ok = true;
out:
    __atomic_store_n(&g_nvn_force_noimage, 0, __ATOMIC_RELEASE);
    if (have_rd) {
        nvnTextureFinalize(&refd);
    }
    if (have_d) {
        nvnTextureFinalize(&dep);
    }
    if (have_r) {
        nvnTextureFinalize(&ref);
    }
    if (have_1) {
        nvnTextureFinalize(&col1);
    }
    if (have_0) {
        nvnTextureFinalize(&col0);
    }
    if (have_c) {
        nvnCommandBufferFinalize(&cmd);
    }
    if (have_p) {
        nvnMemoryPoolFinalize(&opool);
    }
    free(ctl);
    free(om);
    return ok;
}

/* Data in a shader code pool (nvn_priv.h NVN_SHADER_POOL_GPU): a pool of a
   Switch 2 title's flags (shader code, CPU and GPU cached) has a made-up
   address; a GPU copy from that address + 0x2000 must read the words the
   CPU wrote there (the copy's address is moved to the pool's partial
   block). Logged only: the same lookup serves descriptor pools and events. */
#define SP_SIZE 0x10000u
#define SP_OFF 0x2000u
#define SP_BYTES 0x400u
static bool shader_pool_test(void *dev, void *queue, void *sync, void *pool, uint8_t *mem,
                             const char **step, uint32_t *got)
{
    FN(nvnMemoryPoolBuilderSetDefaults, void, void *);
    FN(nvnMemoryPoolBuilderSetDevice, void, void *, void *);
    FN(nvnMemoryPoolBuilderSetFlags, void, void *, int);
    FN(nvnMemoryPoolBuilderSetStorage, void, void *, void *, size_t);
    FN(nvnMemoryPoolInitialize, bool, void *, const void *);
    FN(nvnMemoryPoolFinalize, void, void *);
    FN(nvnMemoryPoolGetBufferAddress, uint64_t, const void *);
    FN(nvnMemoryPoolInvalidateMappedRange, void, void *, int64_t, size_t);
    FN(nvnQueueSubmitCommands, void, void *, int, const uint64_t *);
    FN(nvnQueueFenceSync, void, void *, void *, int, int);
    FN(nvnQueueFlush, void, void *);
    FN(nvnSyncWait, int, const void *, uint64_t);
    FN(nvnCommandBufferInitialize, bool, void *, void *);
    FN(nvnCommandBufferFinalize, void, void *);
    FN(nvnCommandBufferAddCommandMemory, void, void *, const void *, int64_t, size_t);
    FN(nvnCommandBufferAddControlMemory, void, void *, void *, size_t);
    FN(nvnCommandBufferBeginRecording, void, void *);
    FN(nvnCommandBufferEndRecording, uint64_t, void *);
    FN(nvnCommandBufferCopyBufferToBuffer, void, void *, uint64_t, uint64_t, size_t, int);

    static Blob spool, spoolb, cmd;
    bool ok = false, have_p = false, have_c = false;
    uint8_t *sm = memalign(0x1000, SP_SIZE);
    void *ctl = malloc(CTL_SIZE);
    *got = 0;
    *step = "memory";
    if (!sm || !ctl) {
        goto out;
    }
    memset(sm, 0, SP_SIZE);
    for (uint32_t i = 0; i < SP_BYTES / 4; i++) {
        ((uint32_t *)(sm + SP_OFF))[i] = 0x5c000000u + i;
    }
    armDCacheFlush(sm, SP_SIZE);
    *step = "pool";
    nvnMemoryPoolBuilderSetDefaults(&spoolb);
    nvnMemoryPoolBuilderSetDevice(&spoolb, dev);
    nvnMemoryPoolBuilderSetFlags(&spoolb,
                                 NVN_POOL_SHADER_CODE | NVN_POOL_CPU_CACHED | NVN_POOL_GPU_CACHED);
    nvnMemoryPoolBuilderSetStorage(&spoolb, sm, SP_SIZE);
    if (!(have_p = nvnMemoryPoolInitialize(&spool, &spoolb))) {
        goto out;
    }
    *step = "the pool's address is made up";
    uint64_t sa = nvnMemoryPoolGetBufferAddress(&spool);
    *got = (uint32_t)(sa >> 32);
    if (sa < NVN_SHADER_POOL_LO || sa >= NVN_SHADER_POOL_HI) {
        goto out;
    }
    *step = "command buffer";
    uint64_t rb = nvnMemoryPoolGetBufferAddress(pool);
    if (!rb || !(have_c = nvnCommandBufferInitialize(&cmd, dev))) {
        goto out;
    }
    rb += VP_RB_OFF;
    nvnCommandBufferAddControlMemory(&cmd, ctl, CTL_SIZE);
    VpRec r = {queue,
               sync,
               pool,
               &cmd,
               mem,
               0,
               nvnCommandBufferAddCommandMemory,
               nvnCommandBufferBeginRecording,
               nvnCommandBufferEndRecording,
               nvnQueueSubmitCommands,
               nvnQueueFenceSync,
               nvnQueueFlush,
               nvnSyncWait,
               nvnMemoryPoolInvalidateMappedRange};
    *step = "GPU copy from the pool's data";
    vp_begin(&r);
    nvnCommandBufferCopyBufferToBuffer(&cmd, sa + SP_OFF, rb + 0x1000, SP_BYTES, 0);
    if (!vp_run(&r, 0x1000, SP_BYTES, 0x5c000000u, 1, 0xffffffffu, got)) {
        goto out;
    }
    *step = "done";
    ok = true;
out:
    if (have_c) {
        nvnCommandBufferFinalize(&cmd);
    }
    if (have_p) {
        nvnMemoryPoolFinalize(&spool);
    }
    free(ctl);
    free(sm);
    return ok;
}

/* Texture size (nvn.c tex_cut): the same packaged-like texture (BC1,
   128x128, two levels) in two CPU-inaccessible pools over the same bytes,
   one whole and one made with its first level left out (the setting at 64
   for it, the give-back check passed by for the self-test's own memory,
   which is never given back). Level 1 copied out of each must read the
   same: the cut image lies where that level lies in the chain, with its
   tile height. The verdict decides whether games' textures get cut
   (g_nvn_cut_test). cpu: the same in two pools the CPU may touch, with a
   title's flags (CPU and GPU cached, shader code): the bytes are Switch 2
   tiled data there at init, which the runtime converts in each, whole in
   the one and from the cut on in the other (nvn.c raw_init), so level 1
   reads the same only if the cut texture's part was converted
   (g_nvn_cut_cpu_test). */
#define CUT_W 128
#define CUT_POOL 0x10000u
#define CUT_L1_BYTES ((CUT_W / 2 / 4) * (CUT_W / 2 / 4) * 8)
static bool cut_test(void *dev, void *queue, void *sync, void *pool, uint8_t *mem, bool cpu,
                     const char **step, uint32_t *got)
{
    FN(nvnMemoryPoolBuilderSetDefaults, void, void *);
    FN(nvnMemoryPoolBuilderSetDevice, void, void *, void *);
    FN(nvnMemoryPoolBuilderSetFlags, void, void *, int);
    FN(nvnMemoryPoolBuilderSetStorage, void, void *, void *, size_t);
    FN(nvnMemoryPoolInitialize, bool, void *, const void *);
    FN(nvnMemoryPoolFinalize, void, void *);
    FN(nvnMemoryPoolGetBufferAddress, uint64_t, const void *);
    FN(nvnMemoryPoolInvalidateMappedRange, void, void *, int64_t, size_t);
    FN(nvnQueueSubmitCommands, void, void *, int, const uint64_t *);
    FN(nvnQueueFenceSync, void, void *, void *, int, int);
    FN(nvnQueueFlush, void, void *);
    FN(nvnSyncWait, int, const void *, uint64_t);
    FN(nvnCommandBufferInitialize, bool, void *, void *);
    FN(nvnCommandBufferFinalize, void, void *);
    FN(nvnCommandBufferAddCommandMemory, void, void *, const void *, int64_t, size_t);
    FN(nvnCommandBufferAddControlMemory, void, void *, void *, size_t);
    FN(nvnCommandBufferBeginRecording, void, void *);
    FN(nvnCommandBufferEndRecording, uint64_t, void *);
    FN(nvnCommandBufferCopyTextureToBuffer, void, void *, const void *, const void *,
       const NvnCopyRegion *, uint64_t, int);
    FN(nvnTextureBuilderSetDefaults, void, void *);
    FN(nvnTextureBuilderSetDevice, void, void *, void *);
    FN(nvnTextureBuilderSetFormat, void, void *, int);
    FN(nvnTextureBuilderSetSize2D, void, void *, int, int);
    FN(nvnTextureBuilderSetLevels, void, void *, int);
    FN(nvnTextureBuilderSetStorage, void, void *, const void *, int64_t);
    FN(nvnTextureInitialize, bool, void *, const void *);
    FN(nvnTextureFinalize, void, void *);
    FN(nvnTextureViewSetDefaults, void, void *);
    FN(nvnTextureViewSetLevels, void, void *, int, int);

    static Blob pf, pc, pb, cmd, tf, tc, tb, view;
    bool ok = false, have_f = false, have_c = false, have_tf = false, have_tc = false,
         have_cmd = false;
    uint8_t *m = memalign(CUT_POOL, 2 * CUT_POOL);
    void *ctl = malloc(CTL_SIZE);
    uint32_t keep = o2n_nvn_texture_size();
    *got = 0;
    *step = "memory";
    if (!m || !ctl) {
        goto out;
    }
    /* The same bytes in both pools, none zero (data that is there). */
    uint32_t x = 0x9E3779B9u;
    for (uint32_t i = 0; i < CUT_POOL; i += 4) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        uint32_t w = x | 0x01010101u;
        memcpy(m + i, &w, 4);
        memcpy(m + CUT_POOL + i, &w, 4);
    }
    armDCacheFlush(m, 2 * CUT_POOL);
    *step = "pools";
    nvnMemoryPoolBuilderSetDefaults(&pb);
    nvnMemoryPoolBuilderSetDevice(&pb, dev);
    nvnMemoryPoolBuilderSetFlags(&pb, cpu ? NVN_POOL_CPU_CACHED | NVN_POOL_GPU_CACHED |
                                                NVN_POOL_SHADER_CODE
                                          : NVN_POOL_CPU_NO_ACCESS | NVN_POOL_GPU_CACHED);
    nvnMemoryPoolBuilderSetStorage(&pb, m, CUT_POOL);
    if (!(have_f = nvnMemoryPoolInitialize(&pf, &pb))) {
        goto out;
    }
    nvnMemoryPoolBuilderSetStorage(&pb, m + CUT_POOL, CUT_POOL);
    if (!(have_c = nvnMemoryPoolInitialize(&pc, &pb))) {
        goto out;
    }
    *step = "whole texture";
    nvnTextureBuilderSetDefaults(&tb);
    nvnTextureBuilderSetDevice(&tb, dev);
    nvnTextureBuilderSetFormat(&tb, 0x42); /* RGBA_DXT1 */
    nvnTextureBuilderSetSize2D(&tb, CUT_W, CUT_W);
    nvnTextureBuilderSetLevels(&tb, 2);
    nvnTextureBuilderSetStorage(&tb, &pf, 0);
    o2n_nvn_set_texture_size(0);
    if (!(have_tf = nvnTextureInitialize(&tf, &tb))) {
        goto out;
    }
    *step = "texture with its first level left out";
    nvnTextureBuilderSetStorage(&tb, &pc, 0);
    o2n_nvn_set_texture_size(CUT_W / 2);
    __atomic_store_n(&g_nvn_cut_test, 3, __ATOMIC_RELEASE);
    have_tc = nvnTextureInitialize(&tc, &tb);
    __atomic_store_n(&g_nvn_cut_test, 0, __ATOMIC_RELEASE);
    o2n_nvn_set_texture_size(keep);
    if (!have_tc || ((const NvnTex *)&tc)->cut != 1) {
        goto out;
    }
    *step = "command buffer";
    uint64_t rb = nvnMemoryPoolGetBufferAddress(pool);
    if (!rb || !(have_cmd = nvnCommandBufferInitialize(&cmd, dev))) {
        goto out;
    }
    rb += VP_RB_OFF;
    nvnCommandBufferAddControlMemory(&cmd, ctl, CTL_SIZE);
    VpRec r = {queue,
               sync,
               pool,
               &cmd,
               mem,
               0,
               nvnCommandBufferAddCommandMemory,
               nvnCommandBufferBeginRecording,
               nvnCommandBufferEndRecording,
               nvnQueueSubmitCommands,
               nvnQueueFenceSync,
               nvnQueueFlush,
               nvnSyncWait,
               nvnMemoryPoolInvalidateMappedRange};
    nvnTextureViewSetDefaults(&view);
    nvnTextureViewSetLevels(&view, 1, 1);
    const NvnCopyRegion rg = {0, 0, 0, CUT_W / 2, CUT_W / 2, 1};
    *step = "GPU copies of level 1";
    vp_begin(&r);
    nvnCommandBufferCopyTextureToBuffer(&cmd, &tf, &view, &rg, rb, 0);
    nvnCommandBufferCopyTextureToBuffer(&cmd, &tc, &view, &rg, rb + 0x1000, 0);
    if (!vp_run(&r, 0, CUT_L1_BYTES, 0, 0, 0, got)) {
        goto out;
    }
    *step = "level 1 reads the same in both";
    const uint32_t *w0 = (const uint32_t *)(mem + VP_RB_OFF);
    bool any = false;
    for (uint32_t i = 0; i < CUT_L1_BYTES / 4 && !any; i++) {
        any = w0[i] != 0;
    }
    if (!any || !vp_same(&r, 0, 0x1000, CUT_L1_BYTES, got)) {
        goto out;
    }
    *step = "done";
    ok = true;
out:
    __atomic_store_n(&g_nvn_cut_test, 0, __ATOMIC_RELEASE);
    o2n_nvn_set_texture_size(keep);
    if (have_tc) {
        nvnTextureFinalize(&tc);
    }
    if (have_tf) {
        nvnTextureFinalize(&tf);
    }
    if (have_cmd) {
        nvnCommandBufferFinalize(&cmd);
    }
    if (have_c) {
        nvnMemoryPoolFinalize(&pc);
    }
    if (have_f) {
        nvnMemoryPoolFinalize(&pf);
    }
    free(ctl);
    free(m);
    return ok;
}

/* A pool made again over the memory of a finalized one (nvn.c
   o2n_nvn_nocpu_pool_gone): a packaged-like texture (BC1, 64x64, one level)
   in a CPU-inaccessible pool is converted at nvnTextureInitialize; when the
   pool is finalized its bytes must read as the game left them (the Switch 2
   order), and a texture in a pool made again over them must read as the
   same texture in a pool over a fresh copy. A game may make its texture
   pools again over what it left. */
#define REMAKE_W 64
#define REMAKE_BYTES ((REMAKE_W / 4) * (REMAKE_W / 4) * 8)
static uint32_t remake_word(uint32_t *x)
{
    *x ^= *x << 13;
    *x ^= *x >> 17;
    *x ^= *x << 5;
    return *x | 0x01010101u;
}

static bool remake_test(void *dev, void *queue, void *sync, void *pool, uint8_t *mem,
                        const char **step, uint32_t *got)
{
    FN(nvnMemoryPoolBuilderSetDefaults, void, void *);
    FN(nvnMemoryPoolBuilderSetDevice, void, void *, void *);
    FN(nvnMemoryPoolBuilderSetFlags, void, void *, int);
    FN(nvnMemoryPoolBuilderSetStorage, void, void *, void *, size_t);
    FN(nvnMemoryPoolInitialize, bool, void *, const void *);
    FN(nvnMemoryPoolFinalize, void, void *);
    FN(nvnMemoryPoolGetBufferAddress, uint64_t, const void *);
    FN(nvnMemoryPoolInvalidateMappedRange, void, void *, int64_t, size_t);
    FN(nvnQueueSubmitCommands, void, void *, int, const uint64_t *);
    FN(nvnQueueFenceSync, void, void *, void *, int, int);
    FN(nvnQueueFlush, void, void *);
    FN(nvnSyncWait, int, const void *, uint64_t);
    FN(nvnCommandBufferInitialize, bool, void *, void *);
    FN(nvnCommandBufferFinalize, void, void *);
    FN(nvnCommandBufferAddCommandMemory, void, void *, const void *, int64_t, size_t);
    FN(nvnCommandBufferAddControlMemory, void, void *, void *, size_t);
    FN(nvnCommandBufferBeginRecording, void, void *);
    FN(nvnCommandBufferEndRecording, uint64_t, void *);
    FN(nvnCommandBufferCopyTextureToBuffer, void, void *, const void *, const void *,
       const NvnCopyRegion *, uint64_t, int);
    FN(nvnTextureBuilderSetDefaults, void, void *);
    FN(nvnTextureBuilderSetDevice, void, void *, void *);
    FN(nvnTextureBuilderSetFormat, void, void *, int);
    FN(nvnTextureBuilderSetSize2D, void, void *, int, int);
    FN(nvnTextureBuilderSetLevels, void, void *, int);
    FN(nvnTextureBuilderSetStorage, void, void *, const void *, int64_t);
    FN(nvnTextureInitialize, bool, void *, const void *);
    FN(nvnTextureFinalize, void, void *);

    static Blob pa, pr, pb, cmd, ta, tr, tb;
    bool ok = false, have_a = false, have_r = false, have_ta = false, have_tr = false,
         have_cmd = false;
    uint8_t *m = memalign(CUT_POOL, 2 * CUT_POOL);
    void *ctl = malloc(CTL_SIZE);
    uint32_t keep = o2n_nvn_texture_size();
    *got = 0;
    *step = "memory";
    if (!m || !ctl) {
        goto out;
    }
    uint32_t x = 0x7F4A7C15u;
    for (uint32_t i = 0; i < CUT_POOL; i += 4) {
        uint32_t w = remake_word(&x);
        memcpy(m + i, &w, 4);
        memcpy(m + CUT_POOL + i, &w, 4);
    }
    armDCacheFlush(m, 2 * CUT_POOL);
    o2n_nvn_set_texture_size(0);
    nvnMemoryPoolBuilderSetDefaults(&pb);
    nvnMemoryPoolBuilderSetDevice(&pb, dev);
    nvnMemoryPoolBuilderSetFlags(&pb, NVN_POOL_CPU_NO_ACCESS | NVN_POOL_GPU_CACHED);
    nvnTextureBuilderSetDefaults(&tb);
    nvnTextureBuilderSetDevice(&tb, dev);
    nvnTextureBuilderSetFormat(&tb, 0x42); /* RGBA_DXT1 */
    nvnTextureBuilderSetSize2D(&tb, REMAKE_W, REMAKE_W);
    nvnTextureBuilderSetLevels(&tb, 1);
    *step = "first pool and texture";
    nvnMemoryPoolBuilderSetStorage(&pb, m, CUT_POOL);
    if (!(have_a = nvnMemoryPoolInitialize(&pa, &pb))) {
        goto out;
    }
    nvnTextureBuilderSetStorage(&tb, &pa, 0);
    if (!(have_ta = nvnTextureInitialize(&ta, &tb))) {
        goto out;
    }
    *step = "converted at nvnTextureInitialize";
    x = 0x7F4A7C15u;
    bool moved = false;
    for (uint32_t i = 0; i < REMAKE_BYTES && !moved; i += 4) {
        uint32_t w = remake_word(&x), v;
        memcpy(&v, m + i, 4);
        moved = v != w;
    }
    if (!moved) {
        goto out; /* not converted: nothing to put back, the test says nothing */
    }
    *step = "bytes after the pool is finalized";
    nvnTextureFinalize(&ta);
    have_ta = false;
    nvnMemoryPoolFinalize(&pa);
    have_a = false;
    x = 0x7F4A7C15u;
    for (uint32_t i = 0; i < CUT_POOL; i += 4) {
        uint32_t w = remake_word(&x), v;
        memcpy(&v, m + i, 4);
        if (v != w) {
            *got = v;
            goto out;
        }
    }
    *step = "pools made again and over a fresh copy";
    if (!(have_a = nvnMemoryPoolInitialize(&pa, &pb))) {
        goto out;
    }
    nvnMemoryPoolBuilderSetStorage(&pb, m + CUT_POOL, CUT_POOL);
    if (!(have_r = nvnMemoryPoolInitialize(&pr, &pb))) {
        goto out;
    }
    nvnTextureBuilderSetStorage(&tb, &pa, 0);
    if (!(have_ta = nvnTextureInitialize(&ta, &tb))) {
        goto out;
    }
    nvnTextureBuilderSetStorage(&tb, &pr, 0);
    if (!(have_tr = nvnTextureInitialize(&tr, &tb))) {
        goto out;
    }
    *step = "command buffer";
    uint64_t rb = nvnMemoryPoolGetBufferAddress(pool);
    if (!rb || !(have_cmd = nvnCommandBufferInitialize(&cmd, dev))) {
        goto out;
    }
    rb += VP_RB_OFF;
    nvnCommandBufferAddControlMemory(&cmd, ctl, CTL_SIZE);
    VpRec r = {queue,
               sync,
               pool,
               &cmd,
               mem,
               0,
               nvnCommandBufferAddCommandMemory,
               nvnCommandBufferBeginRecording,
               nvnCommandBufferEndRecording,
               nvnQueueSubmitCommands,
               nvnQueueFenceSync,
               nvnQueueFlush,
               nvnSyncWait,
               nvnMemoryPoolInvalidateMappedRange};
    const NvnCopyRegion rg = {0, 0, 0, REMAKE_W, REMAKE_W, 1};
    *step = "GPU copies";
    vp_begin(&r);
    nvnCommandBufferCopyTextureToBuffer(&cmd, &ta, NULL, &rg, rb, 0);
    nvnCommandBufferCopyTextureToBuffer(&cmd, &tr, NULL, &rg, rb + 0x1000, 0);
    if (!vp_run(&r, 0, REMAKE_BYTES, 0, 0, 0, got)) {
        goto out;
    }
    *step = "the texture reads the same in both";
    const uint32_t *w0 = (const uint32_t *)(mem + VP_RB_OFF);
    bool any = false;
    for (uint32_t i = 0; i < REMAKE_BYTES / 4 && !any; i++) {
        any = w0[i] != 0;
    }
    if (!any || !vp_same(&r, 0, 0x1000, REMAKE_BYTES, got)) {
        goto out;
    }
    *step = "done";
    ok = true;
out:
    o2n_nvn_set_texture_size(keep);
    if (have_tr) {
        nvnTextureFinalize(&tr);
    }
    if (have_ta) {
        nvnTextureFinalize(&ta);
    }
    if (have_cmd) {
        nvnCommandBufferFinalize(&cmd);
    }
    if (have_r) {
        nvnMemoryPoolFinalize(&pr);
    }
    if (have_a) {
        nvnMemoryPoolFinalize(&pa);
    }
    free(ctl);
    free(m);
    return ok;
}

/* rawinit_test's flat texture data, as the game would write it: fill
   everywhere but the chunks at +32 (wa) and +64 (wb) of the 128-byte unit at
   byte unit. */
static void flat_fill(uint8_t *f, uint32_t n, uint32_t unit, uint32_t fill, uint32_t wa,
                      uint32_t wb)
{
    for (uint32_t i = 0; i < n; i += 4) {
        uint32_t w = i < unit + 32 || i >= unit + 96 ? fill : i < unit + 64 ? wa : wb;
        memcpy(f + i, &w, 4);
    }
    armDCacheFlush(f, n);
}

/* Switch 2 tiled data in a CPU-visible pool (nvn.c raw_init, raw_flush): a
   texture (BC1, 64x64, one level) whose storage holds the data at
   nvnTextureInitialize is converted there; the same data written after init
   and flushed is converted at the flush; both must read the same on the GPU.
   A texture made again over the data converted at the flush must leave it
   as it is (raw_flush notes it by address).
   A texture made again over the first one's storage (after it is finalized)
   must find the data converted and leave it as it is. A texture with two
   levels over that storage (the first still live) must leave the first
   level as it is and convert only the bytes past it. A mostly flat texture
   whose data is written again (in the Switch 2's order) over storage where
   it was converted must be converted again (the probes in nvn.c RawMark),
   whether written before the texture is made or after it and flushed (the
   way a game may reload a texture from its file). */
static bool rawinit_test(void *dev, void *queue, void *sync, void *pool, uint8_t *mem,
                         const char **step, uint32_t *got)
{
    FN(nvnMemoryPoolBuilderSetDefaults, void, void *);
    FN(nvnMemoryPoolBuilderSetDevice, void, void *, void *);
    FN(nvnMemoryPoolBuilderSetFlags, void, void *, int);
    FN(nvnMemoryPoolBuilderSetStorage, void, void *, void *, size_t);
    FN(nvnMemoryPoolInitialize, bool, void *, const void *);
    FN(nvnMemoryPoolFinalize, void, void *);
    FN(nvnMemoryPoolGetBufferAddress, uint64_t, const void *);
    FN(nvnMemoryPoolFlushMappedRange, void, void *, int64_t, size_t);
    FN(nvnMemoryPoolInvalidateMappedRange, void, void *, int64_t, size_t);
    FN(nvnQueueSubmitCommands, void, void *, int, const uint64_t *);
    FN(nvnQueueFenceSync, void, void *, void *, int, int);
    FN(nvnQueueFlush, void, void *);
    FN(nvnSyncWait, int, const void *, uint64_t);
    FN(nvnCommandBufferInitialize, bool, void *, void *);
    FN(nvnCommandBufferFinalize, void, void *);
    FN(nvnCommandBufferAddCommandMemory, void, void *, const void *, int64_t, size_t);
    FN(nvnCommandBufferAddControlMemory, void, void *, void *, size_t);
    FN(nvnCommandBufferBeginRecording, void, void *);
    FN(nvnCommandBufferEndRecording, uint64_t, void *);
    FN(nvnCommandBufferCopyTextureToBuffer, void, void *, const void *, const void *,
       const NvnCopyRegion *, uint64_t, int);
    FN(nvnTextureBuilderSetDefaults, void, void *);
    FN(nvnTextureBuilderSetDevice, void, void *, void *);
    FN(nvnTextureBuilderSetFormat, void, void *, int);
    FN(nvnTextureBuilderSetSize2D, void, void *, int, int);
    FN(nvnTextureBuilderSetLevels, void, void *, int);
    FN(nvnTextureBuilderSetStorage, void, void *, const void *, int64_t);
    FN(nvnTextureBuilderGetStorageSize, size_t, const void *);
    FN(nvnTextureInitialize, bool, void *, const void *);
    FN(nvnTextureFinalize, void, void *);

    static Blob pa, pf, pb, cmd, ta, tf, t2, tb;
    bool ok = false, have_a = false, have_f = false, have_ta = false, have_tf = false,
         have_t2 = false, have_cmd = false;
    uint8_t *m = memalign(CUT_POOL, 2 * CUT_POOL);
    void *ctl = malloc(CTL_SIZE);
    uint32_t keep = o2n_nvn_texture_size();
    *got = 0;
    *step = "memory";
    if (!m || !ctl) {
        goto out;
    }
    memset(m, 0, 2 * CUT_POOL);
    uint32_t x = 0x2545F491u;
    for (uint32_t i = 0; i < REMAKE_BYTES; i += 4) {
        uint32_t w = remake_word(&x);
        memcpy(m + i, &w, 4);
    }
    armDCacheFlush(m, 2 * CUT_POOL);
    o2n_nvn_set_texture_size(0);
    nvnMemoryPoolBuilderSetDefaults(&pb);
    nvnMemoryPoolBuilderSetDevice(&pb, dev);
    nvnMemoryPoolBuilderSetFlags(&pb, NVN_POOL_CPU_CACHED | NVN_POOL_GPU_CACHED);
    nvnTextureBuilderSetDefaults(&tb);
    nvnTextureBuilderSetDevice(&tb, dev);
    nvnTextureBuilderSetFormat(&tb, 0x42); /* RGBA_DXT1 */
    nvnTextureBuilderSetSize2D(&tb, REMAKE_W, REMAKE_W);
    nvnTextureBuilderSetLevels(&tb, 1);
    *step = "pools";
    nvnMemoryPoolBuilderSetStorage(&pb, m, CUT_POOL);
    if (!(have_a = nvnMemoryPoolInitialize(&pa, &pb))) {
        goto out;
    }
    nvnMemoryPoolBuilderSetStorage(&pb, m + CUT_POOL, CUT_POOL);
    if (!(have_f = nvnMemoryPoolInitialize(&pf, &pb))) {
        goto out;
    }
    *step = "converted at nvnTextureInitialize";
    nvnTextureBuilderSetStorage(&tb, &pa, 0);
    if (!(have_ta = nvnTextureInitialize(&ta, &tb))) {
        goto out;
    }
    x = 0x2545F491u;
    bool moved = false;
    for (uint32_t i = 0; i < REMAKE_BYTES && !moved; i += 4) {
        uint32_t w = remake_word(&x), v;
        memcpy(&v, m + i, 4);
        moved = v != w;
    }
    if (!moved) {
        goto out;
    }
    *step = "converted at the flush after init";
    nvnTextureBuilderSetStorage(&tb, &pf, 0);
    if (!(have_tf = nvnTextureInitialize(&tf, &tb))) {
        goto out;
    }
    x = 0x2545F491u;
    for (uint32_t i = 0; i < REMAKE_BYTES; i += 4) {
        uint32_t w = remake_word(&x);
        memcpy(m + CUT_POOL + i, &w, 4);
    }
    nvnMemoryPoolFlushMappedRange(&pf, 0, REMAKE_BYTES);
    if (memcmp(m, m + CUT_POOL, REMAKE_BYTES)) {
        memcpy(got, m + CUT_POOL + 32, 4);
        goto out;
    }
    *step = "a texture made again over data converted at a flush";
    nvnTextureFinalize(&tf);
    have_tf = false;
    if (!(have_tf = nvnTextureInitialize(&tf, &tb))) {
        goto out;
    }
    if (memcmp(m, m + CUT_POOL, REMAKE_BYTES)) {
        memcpy(got, m + CUT_POOL + 32, 4);
        goto out;
    }
    *step = "a texture made again over converted data";
    nvnTextureFinalize(&ta);
    have_ta = false;
    nvnTextureBuilderSetStorage(&tb, &pa, 0);
    if (!(have_ta = nvnTextureInitialize(&ta, &tb))) {
        goto out;
    }
    if (memcmp(m, m + CUT_POOL, REMAKE_BYTES)) {
        memcpy(got, m + 32, 4);
        goto out;
    }
    *step = "a texture with more levels over the same data";
    nvnTextureBuilderSetLevels(&tb, 2);
    size_t two = nvnTextureBuilderGetStorageSize(&tb);
    if (two <= REMAKE_BYTES || two > CUT_POOL / 2 || (two & 127)) {
        *got = (uint32_t)two;
        goto out;
    }
    {
        /* Past the first level: new data, and what it must become. */
        uint8_t *want = m + CUT_POOL + CUT_POOL / 2;
        for (uint32_t i = REMAKE_BYTES; i < two; i += 4) {
            uint32_t w = remake_word(&x);
            memcpy(m + i, &w, 4);
        }
        memcpy(want, m, two);
        for (uint32_t i = REMAKE_BYTES; i < two; i += 128) {
            uint8_t c[32];
            memcpy(c, want + i + 32, 32);
            memcpy(want + i + 32, want + i + 64, 32);
            memcpy(want + i + 64, c, 32);
        }
        armDCacheFlush(m, two);
        nvnTextureBuilderSetStorage(&tb, &pa, 0);
        if (!(have_t2 = nvnTextureInitialize(&t2, &tb))) {
            goto out;
        }
        nvnTextureBuilderSetLevels(&tb, 1);
        if (memcmp(m, want, two)) {
            uint32_t i = 0;
            while (i < two && m[i] == want[i]) {
                i++;
            }
            *got = i;
            goto out;
        }
        nvnTextureFinalize(&t2);
        have_t2 = false;
    }
    {
        /* A 256x256 texture over the pool's second half, one colour (both
           chunks of each 128-byte unit equal: the exchange leaves them) but
           for one unit that no signature sample reads. Made (converted),
           finalized, its data written again in the Switch 2's order and made
           again: converted again. Then made a third time without a write:
           left as it is. */
        const uint32_t flat_w = 256, base = CUT_POOL / 2, unit = 1024;
        const uint32_t fill = 0x6DB6DB6Du, wa = 0x11111111u, wb = 0x22222222u;
        static const char *const steps[5] = {
            "a large flat texture converted at nvnTextureInitialize",
            "its data written again and the texture made again",
            "the texture made again without a write",
            "the texture made again before its data is written again",
            "its data written again after init and flushed"};
        nvnTextureBuilderSetSize2D(&tb, (int)flat_w, (int)flat_w);
        size_t fn = nvnTextureBuilderGetStorageSize(&tb);
        *step = steps[0];
        if (fn < 16 * 1024 || base + fn > CUT_POOL || (fn & 127)) {
            *got = (uint32_t)fn;
            goto out;
        }
        uint8_t *f = m + base;
        for (uint32_t pass = 0; pass < 4; pass++) {
            *step = steps[pass];
            if (pass < 2) {
                flat_fill(f, (uint32_t)fn, unit, fill, wa, wb);
            }
            nvnTextureBuilderSetStorage(&tb, &pa, base);
            if (!(have_t2 = nvnTextureInitialize(&t2, &tb))) {
                goto out;
            }
            uint32_t v;
            memcpy(&v, f + unit + 32, 4);
            if (v != wb) {
                *got = v;
                goto out;
            }
            if (pass == 3) {
                /* The game's loader: the texture made over the old
                   (converted) copy, the file's bytes written, a flush. */
                *step = steps[4];
                flat_fill(f, (uint32_t)fn, unit, fill, wa, wb);
                nvnMemoryPoolFlushMappedRange(&pa, base, fn);
                memcpy(&v, f + unit + 32, 4);
                if (v != wb) {
                    *got = v;
                    goto out;
                }
            }
            nvnTextureFinalize(&t2);
            have_t2 = false;
        }
        nvnTextureBuilderSetSize2D(&tb, REMAKE_W, REMAKE_W);
    }
    *step = "command buffer";
    uint64_t rb = nvnMemoryPoolGetBufferAddress(pool);
    if (!rb || !(have_cmd = nvnCommandBufferInitialize(&cmd, dev))) {
        goto out;
    }
    rb += VP_RB_OFF;
    nvnCommandBufferAddControlMemory(&cmd, ctl, CTL_SIZE);
    VpRec r = {queue,
               sync,
               pool,
               &cmd,
               mem,
               0,
               nvnCommandBufferAddCommandMemory,
               nvnCommandBufferBeginRecording,
               nvnCommandBufferEndRecording,
               nvnQueueSubmitCommands,
               nvnQueueFenceSync,
               nvnQueueFlush,
               nvnSyncWait,
               nvnMemoryPoolInvalidateMappedRange};
    const NvnCopyRegion rg = {0, 0, 0, REMAKE_W, REMAKE_W, 1};
    *step = "GPU copies";
    vp_begin(&r);
    nvnCommandBufferCopyTextureToBuffer(&cmd, &ta, NULL, &rg, rb, 0);
    nvnCommandBufferCopyTextureToBuffer(&cmd, &tf, NULL, &rg, rb + 0x1000, 0);
    if (!vp_run(&r, 0, REMAKE_BYTES, 0, 0, 0, got)) {
        goto out;
    }
    *step = "the texture reads the same in both";
    const uint32_t *w0 = (const uint32_t *)(mem + VP_RB_OFF);
    bool any = false;
    for (uint32_t i = 0; i < REMAKE_BYTES / 4 && !any; i++) {
        any = w0[i] != 0;
    }
    if (!any || !vp_same(&r, 0, 0x1000, REMAKE_BYTES, got)) {
        goto out;
    }
    *step = "done";
    ok = true;
out:
    o2n_nvn_set_texture_size(keep);
    if (have_t2) {
        nvnTextureFinalize(&t2);
    }
    if (have_tf) {
        nvnTextureFinalize(&tf);
    }
    if (have_ta) {
        nvnTextureFinalize(&ta);
    }
    if (have_cmd) {
        nvnCommandBufferFinalize(&cmd);
    }
    if (have_f) {
        nvnMemoryPoolFinalize(&pf);
    }
    if (have_a) {
        nvnMemoryPoolFinalize(&pa);
    }
    free(ctl);
    free(m);
    return ok;
}

/* Clears, copies and blits of single slices of a 3D texture (nvn_dk.c
   clear_slices, copy_image, blit_image), in a 1 MiB pool of the test's own:
   an 8x8 2D texture at its start, an 8x8x4 RGBA8 volume at its middle and
   every other byte SLICE_MARK. First the 2D texture's left half is
   cleared red and its right half blue in one list (whether a second clear
   of a list lands on a plain texture). Every slice of the volume is green
   with its own blue (slice z: z * 0x40). Then slice 3 is cleared alone
   (named by the region's z), then slice 1's red channel and slice 2 (named
   by a view's first layer, as games clear volumes) in one list: slice 0
   must stay as it was, 1 get red and keep its own green and blue, 2 and 3
   turn red. A read that is off is read again after the queue finished and
   100 ms more (late or never). Then slice 1 is copied into the 2D texture,
   slice 3 is blitted into its lower right 4x4, and the 2D texture's upper
   left 4x4 is blitted into the upper left 2x2 of slice 2, each checked
   against the slices as read, so they are tested even when a clear went
   wrong; every failed step is logged, the first is the verdict. Last,
   slice 1 is bound as the render target by a view and cleared green
   through it (nvn_dk.c rt_bind): only slice 1 may change. After the
   write, the clears and the copies the log says whether any byte outside
   the two textures changed and where each colour is in the pool's memory. */
#define SLICE_POOL (1u << 20)
#define SLICE_TEX (SLICE_POOL / 2)
#define SLICE_W 8
#define SLICE_D 4
#define SLICE_MARK 0xA5
/* Whether every texel of the d slices of w x h texels in px reads as
   want_in[z] inside x0..x1 - 1, y0..y1 - 1 of slice in_z and as
   want_out[z] elsewhere; *at: the first that does not. */
static bool slice_check(const uint32_t *px, uint32_t w, uint32_t h, uint32_t d,
                        const uint32_t *want_in, const uint32_t *want_out, uint32_t x0,
                        uint32_t y0, uint32_t x1, uint32_t y1, uint32_t in_z, uint32_t *at)
{
    for (uint32_t z = 0; z < d; z++) {
        for (uint32_t y = 0; y < h; y++) {
            for (uint32_t x = 0; x < w; x++) {
                bool in = z == in_z && x >= x0 && x < x1 && y >= y0 && y < y1;
                uint32_t want = in ? want_in[z] : want_out[z];
                if (px[(z * h + y) * w + x] != want) {
                    *at = (z * h + y) * w + x;
                    return false;
                }
            }
        }
    }
    return true;
}

/* Logs the bytes outside the two textures (the 2D one: 0..flat_end) that
   are not SLICE_MARK any more, then where each of the n colours is among
   the pool's aligned words (count, first and last offset from the volume's
   start), one line a colour. Returns that byte count; *first: the first
   one's offset from the volume's start. */
static uint32_t slice_where(const char *when, const uint8_t *m, uint32_t flat_end,
                            uint32_t vol_size, const uint32_t *col, uint32_t n, int32_t *first)
{
    uint32_t bad = 0, blo = 0, bhi = 0;
    for (uint32_t o = flat_end; o < SLICE_POOL; o++) {
        if (o >= SLICE_TEX && o < SLICE_TEX + vol_size) {
            continue;
        }
        if (m[o] != SLICE_MARK) {
            blo = bad ? blo : o;
            bhi = o;
            bad++;
        }
    }
    *first = (int32_t)(blo - SLICE_TEX);
    if (bad) {
        O2N_INFO("NVN self-test: 3D texture's memory after %s: %u byte(s) outside the textures "
                 "changed, from %+d to %+d of the volume's start",
                 when, bad, (int)(blo - SLICE_TEX), (int)(bhi - SLICE_TEX));
    } else {
        O2N_INFO("NVN self-test: 3D texture's memory after %s: no byte outside the textures "
                 "changed",
                 when);
    }
    for (uint32_t c = 0; c < n; c++) {
        uint32_t cnt = 0, lo = 0, hi = 0;
        for (uint32_t o = 0; o < SLICE_POOL; o += 4) {
            uint32_t w;
            memcpy(&w, m + o, 4);
            if (w == col[c]) {
                lo = cnt ? lo : o;
                hi = o;
                cnt++;
            }
        }
        if (cnt) {
            O2N_INFO("NVN self-test:   0x%08x: %u word(s), %+d to %+d of the volume's start "
                     "(%u bytes)",
                     col[c], cnt, (int)(lo - SLICE_TEX), (int)(hi - SLICE_TEX), vol_size);
        } else {
            O2N_INFO("NVN self-test:   0x%08x: nowhere in the pool", col[c]);
        }
    }
    return bad;
}

typedef void (*SliceReadFn)(const void *, const void *, const NvnCopyRegion *, void *);
typedef void (*SliceFinishFn)(void *);

/* Reads the volume back into px and checks every texel of every slice
   against want[z]; logs the first texel of each slice. When a texel is off
   it waits for the queue to finish and 100 ms more and reads again, so a
   write that lands late shows as late. Returns whether the first read was
   right; *late: whether only the second was; *at: the first texel off in
   the last read. */
static bool slice_read(SliceReadFn rd, SliceFinishFn fin, void *queue, const void *tex,
                       uint32_t *px, const char *when, const uint32_t *want, bool *late,
                       uint32_t *at)
{
    const NvnCopyRegion all = {0, 0, 0, SLICE_W, SLICE_W, SLICE_D};
    const uint32_t ss = SLICE_W * SLICE_W;
    *late = false;
    memset(px, 0, ss * SLICE_D * sizeof(*px));
    rd(tex, NULL, &all, px);
    bool ok = slice_check(px, SLICE_W, SLICE_W, SLICE_D, want, want, 0, 0, 0, 0, 0, at);
    O2N_INFO("NVN self-test: 3D slices after %s: 0x%08x 0x%08x 0x%08x 0x%08x%s", when, px[0],
             px[ss], px[2 * ss], px[3 * ss], ok ? " (right)" : "");
    if (ok) {
        return true;
    }
    O2N_INFO("NVN self-test:   wanted 0x%08x 0x%08x 0x%08x 0x%08x; texel %u (slice %u) is off",
             want[0], want[1], want[2], want[3], *at, *at / ss);
    fin(queue);
    svcSleepThread(100000000ull);
    memset(px, 0, ss * SLICE_D * sizeof(*px));
    rd(tex, NULL, &all, px);
    *late = slice_check(px, SLICE_W, SLICE_W, SLICE_D, want, want, 0, 0, 0, 0, 0, at);
    O2N_INFO("NVN self-test:   read again after the queue finished and 100 ms: 0x%08x 0x%08x "
             "0x%08x 0x%08x (%s)",
             px[0], px[ss], px[2 * ss], px[3 * ss],
             *late ? "right now: the write landed late" : "still off");
    return false;
}

static bool slice_test(void *dev, void *queue, void *sync, void *pool, uint8_t *mem,
                       const char **step, uint32_t *got)
{
    FN(nvnMemoryPoolBuilderSetDefaults, void, void *);
    FN(nvnMemoryPoolBuilderSetDevice, void, void *, void *);
    FN(nvnMemoryPoolBuilderSetFlags, void, void *, int);
    FN(nvnMemoryPoolBuilderSetStorage, void, void *, void *, size_t);
    FN(nvnMemoryPoolInitialize, bool, void *, const void *);
    FN(nvnMemoryPoolFinalize, void, void *);
    FN(nvnMemoryPoolInvalidateMappedRange, void, void *, int64_t, size_t);
    FN(nvnQueueSubmitCommands, void, void *, int, const uint64_t *);
    FN(nvnQueueFenceSync, void, void *, void *, int, int);
    FN(nvnQueueFinish, void, void *);
    FN(nvnQueueFlush, void, void *);
    FN(nvnSyncWait, int, const void *, uint64_t);
    FN(nvnCommandBufferInitialize, bool, void *, void *);
    FN(nvnCommandBufferFinalize, void, void *);
    FN(nvnCommandBufferAddCommandMemory, void, void *, const void *, int64_t, size_t);
    FN(nvnCommandBufferAddControlMemory, void, void *, void *, size_t);
    FN(nvnCommandBufferBeginRecording, void, void *);
    FN(nvnCommandBufferEndRecording, uint64_t, void *);
    FN(nvnCommandBufferClearTexture, void, void *, const void *, const void *,
       const NvnCopyRegion *, const float *, int);
    FN(nvnTextureBuilderSetDefaults, void, void *);
    FN(nvnTextureBuilderSetDevice, void, void *, void *);
    FN(nvnTextureBuilderSetTarget, void, void *, int);
    FN(nvnTextureBuilderSetFormat, void, void *, int);
    FN(nvnTextureBuilderSetSize2D, void, void *, int, int);
    FN(nvnTextureBuilderSetSize3D, void, void *, int, int, int);
    FN(nvnTextureBuilderSetStorage, void, void *, const void *, int64_t);
    FN(nvnTextureBuilderGetStorageSize, size_t, const void *);
    FN(nvnCommandBufferCopyTextureToTexture, void, void *, const void *, const void *,
       const NvnCopyRegion *, const void *, const void *, const NvnCopyRegion *, int);
    FN(nvnTextureInitialize, bool, void *, const void *);
    FN(nvnTextureFinalize, void, void *);
    FN(nvnTextureViewSetDefaults, void, void *);
    FN(nvnTextureViewSetLayers, void, void *, int, int);
    FN(nvnTextureWriteTexels, void, const void *, const void *, const NvnCopyRegion *,
       const void *);
    FN(nvnTextureReadTexels, void, const void *, const void *, const NvnCopyRegion *, void *);
    FN(nvnCommandBufferSetRenderTargets, void, void *, int, const void *const *,
       const void *const *, const void *, const void *);
    FN(nvnCommandBufferClearColor, void, void *, int, const float *, int);

    static Blob poolb, spool, tb, fb, tex, flat, cmd, view;
    static uint32_t px[SLICE_W * SLICE_W * SLICE_D], before[SLICE_W * SLICE_W * SLICE_D];
    /* RGBA8 words: red in the low byte. s1: slice 1's start with red. */
    const uint32_t red = 0xFF0000FFu, s1 = 0xFF40FFFFu;
    uint32_t start[SLICE_D], want[SLICE_D];
    for (uint32_t z = 0; z < SLICE_D; z++) {
        start[z] = 0xFF00FF00u | (z * 0x40u) << 16;
    }
    want[0] = start[0];
    want[1] = s1;
    want[2] = want[3] = red;
    const float rgba[4] = {1.0f, 0.0f, 0.0f, 1.0f};
    bool ok = false, have_pool = false, have_tex = false, have_flat = false, have_cmd = false;
    uint32_t at = 0;
    int32_t moved = 0;
    uint8_t *sm = memalign(0x10000, SLICE_POOL);
    void *ctl = malloc(CTL_SIZE);
    *got = 0;
    *step = "memory";
    if (!sm || !ctl) {
        goto out;
    }
    *step = "texture sizes";
    nvnTextureBuilderSetDefaults(&tb);
    nvnTextureBuilderSetDevice(&tb, dev);
    nvnTextureBuilderSetTarget(&tb, NVN_TARGET_3D);
    nvnTextureBuilderSetFormat(&tb, NVN_FORMAT_RGBA8);
    nvnTextureBuilderSetSize3D(&tb, SLICE_W, SLICE_W, SLICE_D);
    nvnTextureBuilderSetDefaults(&fb);
    nvnTextureBuilderSetDevice(&fb, dev);
    nvnTextureBuilderSetFormat(&fb, NVN_FORMAT_RGBA8);
    nvnTextureBuilderSetSize2D(&fb, SLICE_W, SLICE_W);
    size_t size = nvnTextureBuilderGetStorageSize(&tb), fsize = nvnTextureBuilderGetStorageSize(&fb);
    const uint32_t flat_end = ((uint32_t)fsize + 0xFFFFu) & ~0xFFFFu;
    if (!size || !fsize || flat_end > SLICE_TEX || SLICE_TEX + size > SLICE_POOL) {
        goto out;
    }
    /* The marker everywhere but the textures, written before the pool
       exists. */
    memset(sm, SLICE_MARK, SLICE_POOL);
    memset(sm, 0, flat_end);
    memset(sm + SLICE_TEX, 0, size);
    armDCacheFlush(sm, SLICE_POOL);
    *step = "pool";
    nvnMemoryPoolBuilderSetDefaults(&poolb);
    nvnMemoryPoolBuilderSetDevice(&poolb, dev);
    nvnMemoryPoolBuilderSetFlags(&poolb, NVN_POOL_CPU_CACHED | NVN_POOL_GPU_CACHED);
    nvnMemoryPoolBuilderSetStorage(&poolb, sm, SLICE_POOL);
    if (!(have_pool = nvnMemoryPoolInitialize(&spool, &poolb))) {
        goto out;
    }
    *step = "textures";
    nvnTextureBuilderSetStorage(&tb, &spool, SLICE_TEX);
    nvnTextureBuilderSetStorage(&fb, &spool, 0);
    if (!(have_tex = nvnTextureInitialize(&tex, &tb)) ||
        !(have_flat = nvnTextureInitialize(&flat, &fb))) {
        goto out;
    }
    for (uint32_t i = 0; i < SLICE_W * SLICE_W * SLICE_D; i++) {
        px[i] = start[i / (SLICE_W * SLICE_W)];
    }
    const NvnCopyRegion all = {0, 0, 0, SLICE_W, SLICE_W, SLICE_D};
    nvnTextureWriteTexels(&tex, NULL, &all, px);
    nvnMemoryPoolInvalidateMappedRange(&spool, 0, SLICE_POOL);
    slice_where("the texel write", sm, flat_end, (uint32_t)size, start, SLICE_D, &moved);
    *step = "command buffer";
    if (!(have_cmd = nvnCommandBufferInitialize(&cmd, dev))) {
        goto out;
    }
    nvnCommandBufferAddControlMemory(&cmd, ctl, CTL_SIZE);
    VpRec r = {queue,
               sync,
               pool,
               &cmd,
               mem,
               0,
               nvnCommandBufferAddCommandMemory,
               nvnCommandBufferBeginRecording,
               nvnCommandBufferEndRecording,
               nvnQueueSubmitCommands,
               nvnQueueFenceSync,
               nvnQueueFlush,
               nvnSyncWait,
               nvnMemoryPoolInvalidateMappedRange};
    nvnTextureViewSetDefaults(&view);
    nvnTextureViewSetLayers(&view, 2, 1);
    const NvnCopyRegion one = {0, 0, 0, SLICE_W, SLICE_W, 1};
    const NvnCopyRegion at1 = {0, 0, 1, SLICE_W, SLICE_W, 1};
    const NvnCopyRegion at3 = {0, 0, 3, SLICE_W, SLICE_W, 1};
    const uint32_t ss = SLICE_W * SLICE_W;
    const char *fail = NULL;
    uint32_t fail_got = 0;
    bool late = false;
#define SLICE_FAIL(what, val)                                                                      \
    do {                                                                                           \
        O2N_INFO("NVN self-test: 3D slices: \"%s\" failed (texel %u reads 0x%08x)", (what), at,    \
                 (val));                                                                           \
        if (!fail) {                                                                               \
            fail = (what);                                                                         \
            fail_got = (val);                                                                      \
        }                                                                                          \
    } while (0)
    /* Two clears of the 2D texture in one list (left half red, right half
       blue): whether the second ClearTexture of a list lands on a plain
       texture too. */
    *step = "two clears of a 2D texture";
    {
        const float blue[4] = {0.0f, 0.0f, 1.0f, 1.0f};
        const uint32_t fr[1] = {red}, fbl[1] = {0xFFFF0000u};
        const NvnCopyRegion lh = {0, 0, 0, SLICE_W / 2, SLICE_W, 1};
        const NvnCopyRegion rh = {SLICE_W / 2, 0, 0, SLICE_W / 2, SLICE_W, 1};
        const NvnCopyRegion fl8 = {0, 0, 0, SLICE_W, SLICE_W, 1};
        vp_begin(&r);
        nvnCommandBufferClearTexture(&cmd, &flat, NULL, &lh, rgba, 0xF);
        nvnCommandBufferClearTexture(&cmd, &flat, NULL, &rh, blue, 0xF);
        if (!vp_run(&r, 0, 0, 0, 0, 0, got)) {
            goto out;
        }
        memset(px, 0, sizeof(px));
        nvnTextureReadTexels(&flat, NULL, &fl8, px);
        bool two = slice_check(px, SLICE_W, SLICE_W, 1, fbl, fr, SLICE_W / 2, 0, SLICE_W, SLICE_W,
                               0, &at);
        O2N_INFO("NVN self-test: two clears of a 2D texture in one list: left 0x%08x, right "
                 "0x%08x (%s)",
                 px[0], px[SLICE_W - 1], two ? "both landed" : "want 0xff0000ff, 0xffff0000");
        if (!two) {
            SLICE_FAIL("the second of two clears of a 2D texture in one list", px[at]);
        }
    }
    /* Slice 3 alone: the first and only clear of its list. */
    *step = "clear of slice 3";
    vp_begin(&r);
    nvnCommandBufferClearTexture(&cmd, &tex, NULL, &at3, rgba, 0xF);
    if (!vp_run(&r, 0, 0, 0, 0, 0, got)) {
        goto out;
    }
    const uint32_t want3[SLICE_D] = {start[0], start[1], start[2], red};
    if (!slice_read(nvnTextureReadTexels, nvnQueueFinish, queue, &tex, px,
                    "the clear of slice 3 alone (the region's z)", want3, &late, &at)) {
        SLICE_FAIL(late ? "slice 3 cleared alone (read right only after a wait)"
                        : "slice 3 cleared alone (the region's z)",
                   px[at]);
    }
    /* Slice 1's red channel, then slice 2 by the view, in one list. */
    *step = "clears of slices 1 and 2";
    vp_begin(&r);
    nvnCommandBufferClearTexture(&cmd, &tex, NULL, &at1, rgba, 0x1);
    nvnCommandBufferClearTexture(&cmd, &tex, &view, &one, rgba, 0xF);
    if (!vp_run(&r, 0, 0, 0, 0, 0, got)) {
        goto out;
    }
    if (!slice_read(nvnTextureReadTexels, nvnQueueFinish, queue, &tex, px,
                    "slice 1's red channel then slice 2 by the view, in one list", want, &late,
                    &at)) {
        static const char *const k_step[2][SLICE_D] = {
            {"slice 0 left as it was", "slice 1's red channel cleared (first in its list)",
             "slice 2 cleared by the view (second in its list)", "slice 3 kept its clear"},
            {"slice 0 left as it was (after a wait)",
             "slice 1's red channel cleared (read right only after a wait)",
             "slice 2 cleared by the view (read right only after a wait)",
             "slice 3 kept its clear (after a wait)"}};
        SLICE_FAIL(k_step[late][at / ss], px[at]);
    }
    /* The copies and blits take the slices as read: they are checked even
       when a clear went wrong. */
    uint32_t cur[SLICE_D];
    for (uint32_t z = 0; z < SLICE_D; z++) {
        cur[z] = px[z * ss];
    }
    {
        const uint32_t after[SLICE_D + 1] = {start[0], s1, red, start[2], start[3]};
        nvnMemoryPoolInvalidateMappedRange(&spool, 0, SLICE_POOL);
        if (slice_where("the clears", sm, flat_end, (uint32_t)size, after, SLICE_D + 1,
                        &moved)) {
            at = 0;
            SLICE_FAIL("memory around the texture left as it was (after the clears)",
                       (uint32_t)moved);
        }
    }
    /* Slice 1 copied into the 2D texture. */
    *step = "copy of slice 1 into a 2D texture";
    const NvnCopyRegion f8 = {0, 0, 0, SLICE_W, SLICE_W, 1};
    const uint32_t c1[1] = {cur[1]}, c3[1] = {cur[3]};
    vp_begin(&r);
    nvnCommandBufferCopyTextureToTexture(&cmd, &tex, NULL, &at1, &flat, NULL, &f8, 0);
    if (!vp_run(&r, 0, 0, 0, 0, 0, got)) {
        goto out;
    }
    memset(px, 0, sizeof(px));
    nvnTextureReadTexels(&flat, NULL, &f8, px);
    if (!slice_check(px, SLICE_W, SLICE_W, 1, c1, c1, 0, 0, 0, 0, 0, &at)) {
        SLICE_FAIL("copy of slice 1 into a 2D texture", px[at]);
    }
    /* Slice 3 blitted into the 2D texture's lower right 4x4. */
    *step = "blit of slice 3 into a 2D texture";
    const uint32_t ul[1] = {px[0]};
    const NvnCopyRegion f4 = {SLICE_W / 2, SLICE_W / 2, 0, SLICE_W / 2, SLICE_W / 2, 1};
    vp_begin(&r);
    nvnCommandBufferCopyTextureToTexture(&cmd, &tex, NULL, &at3, &flat, NULL, &f4, 0);
    if (!vp_run(&r, 0, 0, 0, 0, 0, got)) {
        goto out;
    }
    memset(px, 0, sizeof(px));
    nvnTextureReadTexels(&flat, NULL, &f8, px);
    if (!slice_check(px, SLICE_W, SLICE_W, 1, c3, ul, SLICE_W / 2, SLICE_W / 2, SLICE_W, SLICE_W,
                     0, &at)) {
        SLICE_FAIL("blit of slice 3 into a 2D texture", px[at]);
    }
    /* The 2D texture's upper left 4x4 blitted into the upper left 2x2 of
       slice 2. */
    *step = "blit into slice 2";
    const NvnCopyRegion ul4 = {0, 0, 0, SLICE_W / 2, SLICE_W / 2, 1};
    const NvnCopyRegion s2q = {0, 0, 2, SLICE_W / 4, SLICE_W / 4, 1};
    const uint32_t in2[SLICE_D] = {0, 0, px[0], 0};
    vp_begin(&r);
    nvnCommandBufferCopyTextureToTexture(&cmd, &flat, NULL, &ul4, &tex, NULL, &s2q, 0);
    if (!vp_run(&r, 0, 0, 0, 0, 0, got)) {
        goto out;
    }
    memset(px, 0, sizeof(px));
    nvnTextureReadTexels(&tex, NULL, &all, px);
    if (!slice_check(px, SLICE_W, SLICE_W, SLICE_D, in2, cur, 0, 0, SLICE_W / 4, SLICE_W / 4, 2,
                     &at)) {
        SLICE_FAIL("blit into slice 2", px[at]);
    }
    {
        const uint32_t after[2] = {cur[1], cur[3]};
        nvnMemoryPoolInvalidateMappedRange(&spool, 0, SLICE_POOL);
        if (slice_where("the copies and blits", sm, flat_end, (uint32_t)size, after, 2, &moved)) {
            at = 0;
            SLICE_FAIL("memory around the texture left as it was (after the copies and blits)",
                       (uint32_t)moved);
        }
    }
    /* Slice 1 bound as the render target by a view (first layer 1, one
       layer) and cleared green through it (nvn_dk.c rt_bind: the target's
       base layer and layer count): slice 1 turns green, the others stay. */
    *step = "clear of slice 1 bound as a render target";
    memcpy(before, px, sizeof(before));
    nvnTextureViewSetLayers(&view, 1, 1);
    {
        const void *ct[1] = {&tex}, *cv[1] = {&view};
        const float green[4] = {0.0f, 1.0f, 0.0f, 1.0f};
        vp_begin(&r);
        nvnCommandBufferSetRenderTargets(&cmd, 1, ct, cv, NULL, NULL);
        nvnCommandBufferClearColor(&cmd, 0, green, 0xF);
        if (!vp_run(&r, 0, 0, 0, 0, 0, got)) {
            goto out;
        }
    }
    memset(px, 0, sizeof(px));
    nvnTextureReadTexels(&tex, NULL, &all, px);
    for (at = 0; at < SLICE_W * SLICE_W * SLICE_D; at++) {
        if (px[at] != (at / ss == 1 ? 0xFF00FF00u : before[at])) {
            SLICE_FAIL(at / ss == 1 ? "slice 1 cleared as a render target"
                                    : "the other slices left by a render target clear of slice 1",
                       px[at]);
            break;
        }
    }
#undef SLICE_FAIL
    if (fail) {
        *step = fail;
        *got = fail_got;
        goto out;
    }
    *step = "done";
    ok = true;
out:
    if (have_cmd) {
        nvnCommandBufferFinalize(&cmd);
    }
    if (have_flat) {
        nvnTextureFinalize(&flat);
    }
    if (have_tex) {
        nvnTextureFinalize(&tex);
    }
    if (have_pool) {
        nvnMemoryPoolFinalize(&spool);
    }
    free(sm);
    free(ctl);
    return ok;
}

/* The DLSS stand-in (nvn.c nvnCommandBufferEvaluateDlss) through the NVN2
   DLSS calls a title makes: an 8x8 picture, its top half red on the left
   and blue on the right, its bottom half the other way round, evaluated by
   a 2x network (method 0) onto a 16x16 output that held green, in RGBA8
   and in RG11B10F. GetOptimalSettings must answer 8x8; every output texel
   must be written (no green left), the outer columns must keep their
   colours away from the middle rows (so a flipped picture fails), and a
   column at the seam must hold some of both (the copy is filtered). With
   Bilinear + sharpening or FSR 1 for the scene (scene_upscale) the
   runtime's upscaler runs in place of the copy (nvn_dk.c dlss_upscale),
   with FXAA first under scene_fxaa (it blends the outer columns' texels
   beside the middle rows by about 5%, a quarter of which reaches the rows
   checked), and this checks it. In the self-test's pool, where nothing
   else is by then. */
#define DLSS_IN_OFF (128u << 10)
#define DLSS_OUT_OFF (192u << 10)
#define DLSS_IN_W 8
#define DLSS_OUT_W 16
typedef struct {
    uint32_t fmt, red, blue, green;
    uint8_t rs, rb, gs, gb, bs, bb; /* each channel's shift and bits */
    bool fl;                        /* small floats (5-bit exponent), not unorm */
} DlssFmt;
static const DlssFmt k_dlss_fmt[2] = {
    {NVN_FORMAT_RGBA8, 0xFF0000FFu, 0xFFFF0000u, 0xFF00FF00u, 0, 8, 8, 8, 16, 8, false},
    /* 1.0 is 0x3C0 in an 11-bit float, 0x1E0 in a 10-bit one */
    {0x3F, 0x3C0u, 0x1E0u << 22, 0x3C0u << 11, 0, 11, 11, 11, 22, 10, true},
};
static uint32_t dlss_ch(uint32_t c, uint32_t shift, uint32_t bits)
{
    return c >> shift & ((1u << bits) - 1);
}
/* A channel's value: an 8-bit unorm, or an unsigned small float (5-bit
   exponent, the rest mantissa). */
static float dlss_val(uint32_t c, uint32_t shift, uint32_t bits, bool fl)
{
    uint32_t v = dlss_ch(c, shift, bits);
    if (!fl) {
        return (float)v / (float)((1u << bits) - 1u);
    }
    uint32_t mb = bits - 5u, e = v >> mb, m = v & ((1u << mb) - 1u);
    float f = (float)m / (float)(1u << mb);
    return e ? ldexpf(1.0f + f, (int)e - 15) : ldexpf(f, -14);
}
static bool dlss_test(void *dev, void *queue, void *sync, void *pool, uint8_t *mem,
                      const DlssFmt *df, const char **step, uint32_t *got)
{
    FN(nvnMemoryPoolInvalidateMappedRange, void, void *, int64_t, size_t);
    FN(nvnQueueSubmitCommands, void, void *, int, const uint64_t *);
    FN(nvnQueueFenceSync, void, void *, void *, int, int);
    FN(nvnQueueFlush, void, void *);
    FN(nvnSyncWait, int, const void *, uint64_t);
    FN(nvnCommandBufferInitialize, bool, void *, void *);
    FN(nvnCommandBufferFinalize, void, void *);
    FN(nvnCommandBufferAddCommandMemory, void, void *, const void *, int64_t, size_t);
    FN(nvnCommandBufferAddControlMemory, void, void *, void *, size_t);
    FN(nvnCommandBufferBeginRecording, void, void *);
    FN(nvnCommandBufferEndRecording, uint64_t, void *);
    FN(nvnTextureBuilderSetDefaults, void, void *);
    FN(nvnTextureBuilderSetDevice, void, void *, void *);
    FN(nvnTextureBuilderSetFormat, void, void *, int);
    FN(nvnTextureBuilderSetSize2D, void, void *, int, int);
    FN(nvnTextureBuilderSetStorage, void, void *, const void *, int64_t);
    FN(nvnTextureInitialize, bool, void *, const void *);
    FN(nvnTextureFinalize, void, void *);
    FN(nvnTextureWriteTexels, void, const void *, const void *, const NvnCopyRegion *,
       const void *);
    FN(nvnTextureReadTexels, void, const void *, const void *, const NvnCopyRegion *, void *);
    FN(nvnDlssNetworkBuilderSetDefaults, void, void *);
    FN(nvnDlssNetworkBuilderSetDevice, void, void *, void *);
    FN(nvnDlssNetworkBuilderSetOutputResolution, void, void *, int, int);
    FN(nvnDlssNetworkBuilderSetMethod, void, void *, int);
    FN(nvnDlssNetworkBuilderGetOptimalSettings, bool, const void *, int *, int *, int *, int *,
       int *, int *, float *);
    FN(nvnDlssNetworkBuilderGetStorageSize, size_t, const void *);
    FN(nvnDlssNetworkBuilderSetStorage, void, void *, void *, size_t);
    FN(nvnDlssNetworkInitialize, bool, void *, const void *);
    FN(nvnDlssNetworkFinalize, void, void *);
    FN(nvnDlssParametersSetDefaults, void, void *);
    FN(nvnDlssParametersSetInputColor, void, void *, const void *, const void *);
    FN(nvnDlssParametersSetOutputColor, void, void *, const void *, const void *);
    FN(nvnDlssParametersSetInputSubrectangleSize, void, void *, int, int);
    FN(nvnCommandBufferEvaluateDlss, void, void *, const void *, const void *);

    static Blob tb, tin, tout, cmd;
    /* The sizes the game gives (nxnative): builder 0x108, network 0x800,
       parameters 128 bytes. */
    static _Alignas(16) uint8_t bld[0x108], net[0x800], par[128];
    static uint32_t pic[DLSS_IN_W * DLSS_IN_W], out[DLSS_OUT_W * DLSS_OUT_W];
    bool ok = false, have_in = false, have_out = false, have_net = false, have_cmd = false;
    void *ctl = malloc(CTL_SIZE), *store = NULL;
    *got = 0;
    *step = "memory";
    if (!ctl) {
        goto out;
    }
    *step = "textures";
    nvnTextureBuilderSetDefaults(&tb);
    nvnTextureBuilderSetDevice(&tb, dev);
    nvnTextureBuilderSetFormat(&tb, (int)df->fmt);
    nvnTextureBuilderSetSize2D(&tb, DLSS_IN_W, DLSS_IN_W);
    nvnTextureBuilderSetStorage(&tb, pool, DLSS_IN_OFF);
    if (!(have_in = nvnTextureInitialize(&tin, &tb))) {
        goto out;
    }
    nvnTextureBuilderSetSize2D(&tb, DLSS_OUT_W, DLSS_OUT_W);
    nvnTextureBuilderSetStorage(&tb, pool, DLSS_OUT_OFF);
    if (!(have_out = nvnTextureInitialize(&tout, &tb))) {
        goto out;
    }
    for (uint32_t i = 0; i < DLSS_IN_W * DLSS_IN_W; i++) {
        bool left = (i % DLSS_IN_W) < DLSS_IN_W / 2, top = i / DLSS_IN_W < DLSS_IN_W / 2;
        pic[i] = left == top ? df->red : df->blue;
    }
    for (uint32_t i = 0; i < DLSS_OUT_W * DLSS_OUT_W; i++) {
        out[i] = df->green;
    }
    const NvnCopyRegion rin = {0, 0, 0, DLSS_IN_W, DLSS_IN_W, 1};
    const NvnCopyRegion rout = {0, 0, 0, DLSS_OUT_W, DLSS_OUT_W, 1};
    nvnTextureWriteTexels(&tin, NULL, &rin, pic);
    nvnTextureWriteTexels(&tout, NULL, &rout, out);
    *step = "network";
    nvnDlssNetworkBuilderSetDefaults(bld);
    nvnDlssNetworkBuilderSetDevice(bld, dev);
    nvnDlssNetworkBuilderSetOutputResolution(bld, DLSS_OUT_W, DLSS_OUT_W);
    nvnDlssNetworkBuilderSetMethod(bld, 0);
    int ow = 0, oh = 0, minw = 0, minh = 0, maxw = 0, maxh = 0;
    float sharp = -1.0f;
    if (!nvnDlssNetworkBuilderGetOptimalSettings(bld, &ow, &oh, &minw, &minh, &maxw, &maxh,
                                                 &sharp) ||
        ow != DLSS_IN_W || oh != DLSS_IN_W || minw > ow || maxw < ow || minh > oh || maxh < oh) {
        *got = (uint32_t)ow << 16 | (uint32_t)oh;
        goto out;
    }
    size_t need = nvnDlssNetworkBuilderGetStorageSize(bld);
    store = need ? memalign(0x1000, need) : NULL;
    nvnDlssNetworkBuilderSetStorage(bld, store, need);
    if (!(have_net = nvnDlssNetworkInitialize(net, bld))) {
        goto out;
    }
    nvnDlssParametersSetDefaults(par);
    nvnDlssParametersSetInputColor(par, &tin, NULL);
    nvnDlssParametersSetOutputColor(par, &tout, NULL);
    nvnDlssParametersSetInputSubrectangleSize(par, DLSS_IN_W, DLSS_IN_W);
    *step = "command buffer";
    if (!(have_cmd = nvnCommandBufferInitialize(&cmd, dev))) {
        goto out;
    }
    nvnCommandBufferAddControlMemory(&cmd, ctl, CTL_SIZE);
    VpRec r = {queue,
               sync,
               pool,
               &cmd,
               mem,
               0,
               nvnCommandBufferAddCommandMemory,
               nvnCommandBufferBeginRecording,
               nvnCommandBufferEndRecording,
               nvnQueueSubmitCommands,
               nvnQueueFenceSync,
               nvnQueueFlush,
               nvnSyncWait,
               nvnMemoryPoolInvalidateMappedRange};
    *step = "evaluation";
    vp_begin(&r);
    nvnCommandBufferEvaluateDlss(&cmd, net, par);
    if (!vp_run(&r, 0, 0, 0, 0, 0, got)) {
        goto out;
    }
    memset(out, 0, sizeof(out));
    nvnTextureReadTexels(&tout, NULL, &rout, out);
    /* Channel values as stored (an 8-bit unorm, or a positive float's bits,
       which order as the values do). */
    const uint32_t rmax = dlss_ch(df->red, df->rs, df->rb);
    const uint32_t bmax = dlss_ch(df->blue, df->bs, df->bb);
    *step = "every output texel written";
    for (uint32_t i = 0; i < DLSS_OUT_W * DLSS_OUT_W; i++) {
        uint32_t c = out[i];
        if (dlss_ch(c, df->gs, df->gb) || !(dlss_ch(c, df->rs, df->rb) | dlss_ch(c, df->bs, df->bb))) {
            *got = c;
            goto out;
        }
    }
    *step = "red and blue at the edges, top and bottom the other way round";
    for (uint32_t y = 0; y < DLSS_OUT_W; y++) {
        if (y >= DLSS_OUT_W / 2 - 2 && y < DLSS_OUT_W / 2 + 2) {
            continue; /* the rows the filter mixes */
        }
        uint32_t a = out[y * DLSS_OUT_W], b = out[y * DLSS_OUT_W + DLSS_OUT_W - 1];
        if (y >= DLSS_OUT_W / 2) {
            uint32_t t = a; /* the bottom half: blue on the left */
            a = b;
            b = t;
        }
        /* By value, within 1/16 of the colour (a float's bits would allow
           next to nothing of the other colour, and the filter and FXAA
           leave a little of it a few texels from the seam). */
        if (dlss_val(a, df->rs, df->rb, df->fl) < 15.0f / 16.0f ||
            dlss_val(a, df->bs, df->bb, df->fl) > 1.0f / 16.0f) {
            *got = a;
            goto out;
        }
        if (dlss_val(b, df->bs, df->bb, df->fl) < 15.0f / 16.0f ||
            dlss_val(b, df->rs, df->rb, df->fl) > 1.0f / 16.0f) {
            *got = b;
            goto out;
        }
    }
    *step = "red and blue mixed at the seam (filtered)";
    bool blend = false;
    for (uint32_t x = DLSS_OUT_W / 2 - 2; x <= DLSS_OUT_W / 2 + 1 && !blend; x++) {
        uint32_t c = out[(DLSS_OUT_W / 4) * DLSS_OUT_W + x];
        uint32_t cr = dlss_ch(c, df->rs, df->rb), cb = dlss_ch(c, df->bs, df->bb);
        blend = cr > 0 && cr < rmax && cb > 0 && cb < bmax;
    }
    if (!blend) {
        *got = out[(DLSS_OUT_W / 4) * DLSS_OUT_W + DLSS_OUT_W / 2 - 1];
        goto out;
    }
    *step = "done";
    ok = true;
out:
    if (have_net) {
        nvnDlssNetworkFinalize(net);
    }
    if (have_cmd) {
        nvnCommandBufferFinalize(&cmd);
    }
    if (have_out) {
        nvnTextureFinalize(&tout);
    }
    if (have_in) {
        nvnTextureFinalize(&tin);
    }
    free(store);
    free(ctl);
    return ok;
}

static bool run(uint32_t *pixel)
{
    FN(nvnDeviceBuilderSetDefaults, void, void *);
    FN(nvnDeviceInitialize, bool, void *, const void *);
    FN(nvnDeviceFinalize, void, void *);
    FN(nvnMemoryPoolBuilderSetDefaults, void, void *);
    FN(nvnMemoryPoolBuilderSetDevice, void, void *, void *);
    FN(nvnMemoryPoolBuilderSetFlags, void, void *, int);
    FN(nvnMemoryPoolBuilderSetStorage, void, void *, void *, size_t);
    FN(nvnMemoryPoolInitialize, bool, void *, const void *);
    FN(nvnMemoryPoolFinalize, void, void *);
    FN(nvnMemoryPoolInvalidateMappedRange, void, void *, int64_t, size_t);
    FN(nvnQueueBuilderSetDefaults, void, void *);
    FN(nvnQueueBuilderSetDevice, void, void *, void *);
    FN(nvnQueueInitialize, bool, void *, const void *);
    FN(nvnQueueFinalize, void, void *);
    FN(nvnQueueSubmitCommands, void, void *, int, const uint64_t *);
    FN(nvnQueueFenceSync, void, void *, void *, int, int);
    FN(nvnQueueFlush, void, void *);
    FN(nvnSyncInitialize, bool, void *, void *);
    FN(nvnSyncFinalize, void, void *);
    FN(nvnSyncWait, int, const void *, uint64_t);
    FN(nvnTextureBuilderSetDefaults, void, void *);
    FN(nvnTextureBuilderSetDevice, void, void *, void *);
    FN(nvnTextureBuilderSetFlags, void, void *, int);
    FN(nvnTextureBuilderSetFormat, void, void *, int);
    FN(nvnTextureBuilderSetSize2D, void, void *, int, int);
    FN(nvnTextureBuilderSetStride, void, void *, int64_t);
    FN(nvnTextureBuilderSetStorage, void, void *, const void *, int64_t);
    FN(nvnTextureBuilderGetStorageSize, size_t, const void *);
    FN(nvnTextureInitialize, bool, void *, const void *);
    FN(nvnTextureFinalize, void, void *);
    FN(nvnCommandBufferInitialize, bool, void *, void *);
    FN(nvnCommandBufferFinalize, void, void *);
    FN(nvnCommandBufferAddCommandMemory, void, void *, const void *, int64_t, size_t);
    FN(nvnCommandBufferAddControlMemory, void, void *, void *, size_t);
    FN(nvnCommandBufferBeginRecording, void, void *);
    FN(nvnCommandBufferEndRecording, uint64_t, void *);
    FN(nvnCommandBufferSetRenderTargets, void, void *, int, const void *const *,
       const void *const *, const void *, const void *);
    FN(nvnCommandBufferClearColor, void, void *, int, const float *, int);
    FN(nvnTextureWriteTexels, void, const void *, const void *, const NvnCopyRegion *,
       const void *);
    FN(nvnTextureReadTexels, void, const void *, const void *, const NvnCopyRegion *, void *);

    static Blob dev, devb, pool, poolb, queue, queueb, sync, tex, texb, cmd, tex2;
    bool ok = false, have_dev = false, have_pool = false, have_queue = false, have_sync = false,
         have_tex = false, have_cmd = false;
    uint8_t *mem = memalign(0x1000, POOL_SIZE);
    void *ctl = malloc(CTL_SIZE);
    if (!mem || !ctl) {
        O2N_ERR("NVN self-test: no memory");
        goto out;
    }
    memset(mem, 0, POOL_SIZE);
    armDCacheFlush(mem, POOL_SIZE);

    nvnDeviceBuilderSetDefaults(&devb);
    if (!(have_dev = nvnDeviceInitialize(&dev, &devb))) {
        goto out;
    }
    nvnMemoryPoolBuilderSetDefaults(&poolb);
    nvnMemoryPoolBuilderSetDevice(&poolb, &dev);
    nvnMemoryPoolBuilderSetFlags(&poolb, NVN_POOL_CPU_CACHED | NVN_POOL_GPU_CACHED);
    nvnMemoryPoolBuilderSetStorage(&poolb, mem, POOL_SIZE);
    if (!(have_pool = nvnMemoryPoolInitialize(&pool, &poolb))) {
        goto out;
    }
    nvnQueueBuilderSetDefaults(&queueb);
    nvnQueueBuilderSetDevice(&queueb, &dev);
    if (!(have_queue = nvnQueueInitialize(&queue, &queueb))) {
        goto out;
    }
    if (!(have_sync = nvnSyncInitialize(&sync, &dev))) {
        goto out;
    }

    nvnTextureBuilderSetDefaults(&texb);
    nvnTextureBuilderSetDevice(&texb, &dev);
    nvnTextureBuilderSetFlags(&texb, NVN_TEX_LINEAR_RENDER_TARGET);
    nvnTextureBuilderSetFormat(&texb, NVN_FORMAT_RGBA8);
    nvnTextureBuilderSetSize2D(&texb, TEX_W, TEX_H);
    nvnTextureBuilderSetStride(&texb, TEX_W * 4);
    nvnTextureBuilderSetStorage(&texb, &pool, 0);
    size_t need = nvnTextureBuilderGetStorageSize(&texb);
    O2N_INFO("NVN self-test: 64x64 linear RGBA8 render target needs 0x%lx bytes",
             (unsigned long)need);
    if (need > CMD_OFF) {
        goto out;
    }
    if (!(have_tex = nvnTextureInitialize(&tex, &texb))) {
        goto out;
    }
    if (!(have_cmd = nvnCommandBufferInitialize(&cmd, &dev))) {
        goto out;
    }
    nvnCommandBufferAddCommandMemory(&cmd, &pool, CMD_OFF, CMD_SIZE);
    nvnCommandBufferAddControlMemory(&cmd, ctl, CTL_SIZE);
    nvnCommandBufferBeginRecording(&cmd);
    const void *targets[1] = {&tex};
    nvnCommandBufferSetRenderTargets(&cmd, 1, targets, NULL, NULL, NULL);
    const float colour[4] = {1.0f, 0.5f, 0.25f, 1.0f};
    nvnCommandBufferClearColor(&cmd, 0, colour, 0xF);
    uint64_t h = nvnCommandBufferEndRecording(&cmd);
    if (!h) {
        O2N_ERR("NVN self-test: the recording has no handle");
        goto out;
    }
    nvnQueueSubmitCommands(&queue, 1, &h);
    nvnQueueFenceSync(&queue, &sync, 0, 1);
    nvnQueueFlush(&queue);
    int wr = nvnSyncWait(&sync, 2000000000ull);
    nvnMemoryPoolInvalidateMappedRange(&pool, 0, TEX_W * 4);
    memcpy(pixel, mem, 4);
    O2N_INFO("NVN self-test: sync wait %d, pixel 0x%08x (expected about 0xff4080ff)", wr,
             *pixel);
    uint32_t r = *pixel & 0xFF, g = *pixel >> 8 & 0xFF, b = *pixel >> 16 & 0xFF, a = *pixel >> 24;
    ok = (wr == NVN_SYNC_ALREADY_SIGNALED || wr == NVN_SYNC_CONDITION_SATISFIED) && r == 0xFF &&
         a == 0xFF && (g == 0x7F || g == 0x80) && (b == 0x3F || b == 0x40);
    {
        /* Texel write and read on a block-linear texture (tiled by a GPU copy,
           nvn_dk.c texels): a 16x16 RGBA8 pattern must come back unchanged,
           and the storage must not hold it in linear order. */
        nvnTextureBuilderSetFlags(&texb, 0);
        nvnTextureBuilderSetSize2D(&texb, TEXEL_W, TEXEL_W);
        nvnTextureBuilderSetStride(&texb, 0);
        nvnTextureBuilderSetStorage(&texb, &pool, TEXEL_OFF);
        static uint32_t pat[TEXEL_W * TEXEL_W], back[TEXEL_W * TEXEL_W];
        for (uint32_t i = 0; i < TEXEL_W * TEXEL_W; i++) {
            pat[i] = 0xFF000000u | i * 0x00010203u;
        }
        bool tok = false;
        const char *storage = "not checked";
        if (nvnTextureBuilderGetStorageSize(&texb) <= CMD_OFF - TEXEL_OFF &&
            nvnTextureInitialize(&tex2, &texb)) {
            const NvnCopyRegion rg = {0, 0, 0, TEXEL_W, TEXEL_W, 1};
            nvnTextureWriteTexels(&tex2, NULL, &rg, pat);
            nvnTextureReadTexels(&tex2, NULL, &rg, back);
            tok = memcmp(pat, back, sizeof(pat)) == 0;
            nvnMemoryPoolInvalidateMappedRange(&pool, TEXEL_OFF, sizeof(pat));
            bool zero = true;
            for (uint32_t i = 0; i < sizeof(pat) && zero; i++) {
                zero = mem[TEXEL_OFF + i] == 0;
            }
            storage = zero ? "not in memory yet (GPU cache)"
                      : memcmp(mem + TEXEL_OFF, pat, sizeof(pat)) ? "tiled"
                                                                  : "in linear order";
            nvnTextureFinalize(&tex2);
        }
        O2N_INFO("NVN self-test: block-linear texel write/read %s (texel 17 0x%08x, expected "
                 "0x%08x; storage %s)",
                 tok ? "ok" : "WRONG", back[17], pat[17], storage);
        ok = ok && tok;
    }
    /* The checks below whose verdict decides nothing run only with the
       Diagnostics setting; the ones that pick how games' memory and
       textures are served (virtual pools, memory given back, image
       mappings, depth textures off a page, levels left out) always run. */
    if (!g_o2n_gfx.diagnostics) {
        O2N_INFO("NVN self-test: the checks that decide nothing run only with Diagnostics on");
    }
    if (g_o2n_gfx.diagnostics) {
        /* A render target finalized after a command buffer that clears it was
           recorded and before that command buffer is submitted: allowed on
           the console, where the command holds the texture's address. The
           clear must land (nvn_dk.c tex_fini). Its verdict is a log line; it
           does not fail the self-test. */
        static Blob tex3, cmd3;
        uint32_t px = 0;
        int w3 = -1;
        const char *why = "not run";
        void *ctl3 = malloc(CTL_SIZE);
        nvnTextureBuilderSetFlags(&texb, NVN_TEX_LINEAR_RENDER_TARGET);
        nvnTextureBuilderSetSize2D(&texb, TEX_W, TEX_H);
        nvnTextureBuilderSetStride(&texb, TEX_W * 4);
        nvnTextureBuilderSetStorage(&texb, &pool, FINI_TEX_OFF);
        if (!ctl3) {
            why = "no memory";
        } else if (nvnTextureBuilderGetStorageSize(&texb) > TEXEL_OFF - FINI_TEX_OFF ||
                   !nvnTextureInitialize(&tex3, &texb)) {
            why = "no texture";
        } else if (!nvnCommandBufferInitialize(&cmd3, &dev)) {
            nvnTextureFinalize(&tex3);
            why = "no command buffer";
        } else {
            nvnCommandBufferAddCommandMemory(&cmd3, &pool, FINI_CMD_OFF, FINI_CMD_SIZE);
            nvnCommandBufferAddControlMemory(&cmd3, ctl3, CTL_SIZE);
            nvnCommandBufferBeginRecording(&cmd3);
            const void *t3[1] = {&tex3};
            nvnCommandBufferSetRenderTargets(&cmd3, 1, t3, NULL, NULL, NULL);
            const float c3[4] = {0.25f, 1.0f, 0.5f, 1.0f};
            nvnCommandBufferClearColor(&cmd3, 0, c3, 0xF);
            uint64_t h3 = nvnCommandBufferEndRecording(&cmd3);
            nvnTextureFinalize(&tex3);
            if (h3) {
                nvnQueueSubmitCommands(&queue, 1, &h3);
                nvnQueueFenceSync(&queue, &sync, 0, 1);
                nvnQueueFlush(&queue);
                w3 = nvnSyncWait(&sync, 2000000000ull);
                nvnMemoryPoolInvalidateMappedRange(&pool, FINI_TEX_OFF, TEX_W * 4);
                memcpy(&px, mem + FINI_TEX_OFF, 4);
                uint32_t r3 = px & 0xFF, g3 = px >> 8 & 0xFF, b3 = px >> 16 & 0xFF,
                         a3 = px >> 24;
                bool sok = w3 == NVN_SYNC_ALREADY_SIGNALED || w3 == NVN_SYNC_CONDITION_SATISFIED;
                why = !sok ? "the sync did not pass"
                      : (r3 == 0x3F || r3 == 0x40) && g3 == 0xFF && (b3 == 0x7F || b3 == 0x80) &&
                              a3 == 0xFF
                          ? NULL
                          : "the clear did not land";
            } else {
                why = "the recording has no handle";
            }
            nvnCommandBufferFinalize(&cmd3);
        }
        free(ctl3);
        if (!why) {
            O2N_INFO("NVN self-test: a render target finalized between recording and submit is "
                     "still drawn (pixel 0x%08x)",
                     px);
        } else {
            O2N_ERR("NVN self-test: a render target finalized between recording and submit "
                    "FAILED: %s (sync wait %d, pixel 0x%08x, expected about 0xff80ff40)",
                    why, w3, px);
        }
    }
    if (g_o2n_gfx.diagnostics) {
        /* After the readback, so a guard failure cannot hide its result. The
           device is still up (the queue holds it). */
        O2N_INFO("NVN self-test: readback %s; now provoking one deko3d error to test the error "
                 "guard",
                 ok ? "ok" : "wrong");
        NvnCall gc = {.op = NC_GUARD_TEST};
        uint32_t grc = o2n_gfx_run(o2n_nvn_service, &gc, NVN_RPC_MS);
        bool gok = !grc && !gc.result;
        O2N_INFO("NVN self-test: deko3d error guard %s (0x%x / 0x%x)", gok ? "works" : "FAILED",
                 grc, gc.result);
        ok = ok && gok;
    }
    {
        /* Its verdict decides how games' virtual pools are served; it does
           not fail the self-test. */
        const char *step = "start", *rk_step = "not reached";
        uint32_t got = 0, rk_got = 0;
        bool rk_ok = false, alias_ok = false, dsame = false;
        uint32_t dgot = 0;
        g_nvn_vp_rekind = 3;
        bool vok = vpool_test(&dev, &queue, &sync, &pool, mem, &step, &got, &rk_ok, &rk_step,
                              &rk_got, &alias_ok, &dsame, &dgot);
        g_nvn_vp_mode = vok ? 1 : 2;
        g_nvn_vp_rekind = vok && rk_ok ? 1 : 2;
        if (vok) {
            O2N_INFO("NVN self-test: virtual memory pools work (GPU range, page map, remap, "
                     "texture in the pool, all read back by the GPU)");
            if (rk_ok) {
                O2N_INFO_LONG("NVN self-test: a depth texture in a virtual memory pool gets its page "
                         "kind in the pool's depth range and is read back by the GPU, %s the same "
                         "depth texture in a normal pool (first differing word 0x%08x); a colour "
                         "texture on the same page then reads %s",
                         dsame ? "exactly as" : "NOT as", dsame ? 0u : dgot,
                         alias_ok ? "the same" : "WRONG");
            } else {
                O2N_ERR("NVN self-test: a depth texture in a virtual memory pool FAILED at "
                        "\"%s\" (word 0x%08x); such pages keep the kind the game maps them with",
                        rk_step, rk_got);
            }
        } else {
            O2N_ERR("NVN self-test: virtual memory pools FAILED at \"%s\" (word 0x%08x); games' "
                    "virtual pools get memory only by aliasing a physical pool",
                    step, got);
        }
        g_nvn_gb_test = 2; /* not tested without virtual pools: off */
        if (vok) {
            g_nvn_gb_test = 3;
            const char *gstep = "start";
            uint32_t ggot = 0;
            bool gok = gb_test(&dev, &queue, &sync, &pool, mem, &gstep, &ggot);
            g_nvn_gb_test = gok ? 1 : 2;
            if (gok) {
                O2N_INFO("NVN self-test: memory given back from GPU-only pools works (zero pages "
                         "given back, a virtual pool's map waiting for its first use, a "
                         "texture's window mapped, a CPU touch mapped again, all read back by "
                         "the GPU)");
            } else {
                O2N_ERR("NVN self-test: memory given back from GPU-only pools FAILED at \"%s\" "
                        "(0x%x); games' pools keep all their memory mapped",
                        gstep, ggot);
            }
        }
        g_nvn_ximg_test = 3;
        const char *xstep = "start";
        uint32_t xgot = 0, xdgot = 0;
        bool xdsame = false;
        bool xok = ximg_test(&dev, &queue, &sync, &pool, mem, &xstep, &xgot, &xdsame, &xdgot);
        g_nvn_ximg_test = xok ? 1 : 2;
        if (xok) {
            O2N_INFO("NVN self-test: image mappings of the runtime's own work (\"%s\"; a colour "
                     "texture reads as in a normal pool, a depth texture %s, first differing "
                     "word 0x%08x)",
                     xstep, xdsame ? "too" : "differently", xdsame ? 0u : xdgot);
        } else {
            O2N_ERR("NVN self-test: image mappings of the runtime's own FAILED at \"%s\" "
                    "(0x%08x); textures on blocks without deko3d's image mappings are not drawn",
                    xstep, xgot);
        }
        /* Not tested (no image mappings of the runtime's own, or no depth
           kinds): 0, such textures stay off. */
        g_nvn_ximg_offpage = 0;
        if (xok && g_nvn_vp_rekind == 1) {
            g_nvn_ximg_offpage = 3;
            const char *ostep = "start";
            uint32_t ogot = 0;
            bool ook = ximg_offpage_test(&dev, &queue, &sync, &pool, mem, &ostep, &ogot);
            g_nvn_ximg_offpage = ook ? 1 : 2;
            if (ook) {
                O2N_INFO("NVN self-test: a depth texture that does not start on a 64 KiB page "
                         "works in image mappings of the runtime's own (cleared by the GPU it "
                         "reads as one on its page; colour textures in its first and last page "
                         "keep their words)");
            } else {
                O2N_ERR("NVN self-test: a depth texture that does not start on a 64 KiB page "
                        "FAILED at \"%s\" (0x%08x); games' depth textures that lie so are not "
                        "drawn",
                        ostep, ogot);
            }
        }
    }
    if (g_o2n_gfx.diagnostics) {
        const char *sstep = "start";
        uint32_t sgot = 0;
        if (shader_pool_test(&dev, &queue, &sync, &pool, mem, &sstep, &sgot)) {
            O2N_INFO("NVN self-test: data in a shader code pool works (a GPU copy from the "
                     "pool's made-up address reads the words the CPU wrote)");
        } else {
            O2N_ERR("NVN self-test: data in a shader code pool FAILED at \"%s\" (0x%08x); "
                    "buffers, descriptors and textures in such pools read wrong",
                    sstep, sgot);
        }
    }
    {
        const char *cstep = "start";
        uint32_t cgot = 0;
        bool cok = cut_test(&dev, &queue, &sync, &pool, mem, false, &cstep, &cgot);
        if (cok) {
            O2N_INFO("NVN self-test: textures with levels left out work (texture_size: a "
                     "level copied out of the cut texture reads as in the whole one)");
        } else {
            O2N_ERR("NVN self-test: textures with levels left out FAILED at \"%s\" (0x%08x); "
                    "textures keep their full size whatever texture_size says",
                    cstep, cgot);
        }
        bool ccpu = false;
        if (cok) {
            cstep = "start";
            cgot = 0;
            ccpu = cut_test(&dev, &queue, &sync, &pool, mem, true, &cstep, &cgot);
            if (ccpu) {
                O2N_INFO("NVN self-test: textures with levels left out work in a pool the CPU "
                         "may touch (its data converted at init from the cut on)");
            } else {
                O2N_ERR("NVN self-test: textures with levels left out in a pool the CPU may "
                        "touch FAILED at \"%s\" (0x%08x); such textures keep their full size",
                        cstep, cgot);
            }
        }
        /* After both runs: each sets the verdict to 0 when it ends. */
        __atomic_store_n(&g_nvn_cut_cpu_test, ccpu ? 1 : 2, __ATOMIC_RELEASE);
        __atomic_store_n(&g_nvn_cut_test, cok ? 1 : 2, __ATOMIC_RELEASE);
    }
    if (g_o2n_gfx.diagnostics) {
        const char *rstep = "start";
        uint32_t rgot = 0;
        if (remake_test(&dev, &queue, &sync, &pool, mem, &rstep, &rgot)) {
            O2N_INFO("NVN self-test: a pool made again over a finalized pool's texture data "
                     "reads it as before (converted textures go back to the Switch 2's order "
                     "at finalize)");
        } else {
            O2N_ERR("NVN self-test: a pool made again over a finalized pool's texture data "
                    "FAILED at \"%s\" (0x%08x); textures in such pools may show swapped "
                    "32-byte chunks",
                    rstep, rgot);
        }
    }
    if (g_o2n_gfx.diagnostics) {
        const char *istep = "start";
        uint32_t igot = 0;
        if (rawinit_test(&dev, &queue, &sync, &pool, mem, &istep, &igot)) {
            O2N_INFO("NVN self-test: Switch 2 tiled data already in a CPU-visible texture at "
                     "init is converted there (it reads as the same data flushed after init; "
                     "a texture made again over either leaves it as it is, one with more levels "
                     "converts only its added levels, and mostly flat data written again "
                     "is converted again)");
        } else {
            O2N_ERR("NVN self-test: Switch 2 tiled data already in a CPU-visible texture at "
                    "init FAILED at \"%s\" (0x%08x); such textures may show swapped 32-byte "
                    "chunks",
                    istep, igot);
        }
    }
    for (uint32_t i = 0; g_o2n_gfx.diagnostics && i < 2; i++) {
        const char *dstep = "start";
        uint32_t dgot = 0;
        if (dlss_test(&dev, &queue, &sync, &pool, mem, &k_dlss_fmt[i], &dstep, &dgot)) {
            O2N_INFO("NVN self-test: the DLSS stand-in works in format 0x%x (an 8x8 picture "
                     "evaluated onto a 16x16 output covers it, filtered, the right way up)",
                     k_dlss_fmt[i].fmt);
        } else {
            O2N_ERR("NVN self-test: the DLSS stand-in FAILED in format 0x%x at \"%s\" "
                    "(0x%08x); a title's DLSS output may show old frames or nothing",
                    k_dlss_fmt[i].fmt, dstep, dgot);
        }
    }
    if (g_o2n_gfx.diagnostics) {
        const char *lstep = "start";
        uint32_t lgot = 0;
        if (slice_test(&dev, &queue, &sync, &pool, mem, &lstep, &lgot)) {
            O2N_INFO("NVN self-test: clears, copies and blits of single slices of a 3D "
                     "texture work (slices 1 to 3 of 4 cleared by the region, a view and a "
                     "channel mask; slice 1 copied out, slice 3 blitted out, a blit into "
                     "slice 2; slice 0 and the memory around the texture kept; slice 1 "
                     "cleared as a render target)");
        } else {
            O2N_ERR("NVN self-test: clears, copies and blits of single slices of a 3D texture "
                    "FAILED at \"%s\" (0x%08x); a title's volume effects may show wrong slices",
                    lstep, lgot);
        }
    }
    if (g_o2n_gfx.diagnostics) {
        /* Compute shader tests on the card, if there are any (nvn_cstest.c).
           Their result is their own log lines: it does not fail the self-test. */
        NvnCall tc = {.op = NC_CS_TEST};
        uint32_t trc = o2n_gfx_run(o2n_nvn_service, &tc, CSTEST_RPC_MS);
        if (trc || tc.result) {
            O2N_ERR("NVN self-test: compute shader tests: 0x%x, %u failed", trc, tc.result);
        }
    }
    if (g_o2n_gfx.diagnostics || o2n_nvn_passthrough_test()) {
        /* The GPU cost of draw commands (nvn_bench.c): log lines only. With
           gpu_passthrough_test also without diagnostics. */
        NvnCall bc = {.op = NC_GPU_BENCH};
        uint32_t brc = o2n_gfx_run(o2n_nvn_service, &bc, CSTEST_RPC_MS);
        if (brc || bc.result) {
            O2N_ERR("NVN self-test: GPU bench: 0x%x / 0x%x", brc, bc.result);
        }
    } else if (o2n_nvn_gs_fold_wanted()) {
        /* The geometry shader fold waits for the bench's layer probes: run
           those alone, or the fold stays off in every boot without
           Diagnostics. */
        NvnCall bc = {.op = NC_GPU_BENCH, .a = {1}};
        uint32_t brc = o2n_gfx_run(o2n_nvn_service, &bc, CSTEST_RPC_MS);
        if (brc || bc.result) {
            O2N_ERR("NVN self-test: layer probes: 0x%x / 0x%x", brc, bc.result);
        }
    }
out:
    if (have_cmd) {
        nvnCommandBufferFinalize(&cmd);
    }
    if (have_tex) {
        nvnTextureFinalize(&tex);
    }
    if (have_sync) {
        nvnSyncFinalize(&sync);
    }
    if (have_queue) {
        nvnQueueFinalize(&queue);
    }
    if (have_pool) {
        nvnMemoryPoolFinalize(&pool);
    }
    if (have_dev) {
        nvnDeviceFinalize(&dev);
    }
    /* The device closes only if nothing else holds deko3d objects. */
    NvnCall c = {.op = NC_DEVICE_RESET};
    uint32_t rc = o2n_gfx_run(o2n_nvn_service, &c, NVN_RPC_MS);
    if (rc || c.result) {
        O2N_ERR("NVN self-test: closing the deko3d device: 0x%x / 0x%x", rc, c.result);
    }
    free(ctl);
    free(mem);
    return ok;
}

void o2n_nvn_selftest(void)
{
    uint32_t pixel = 0;
    u64 t0 = armGetSystemTick();
    bool ok = run(&pixel);
    O2N_INFO("NVN self-test: %s (%lu ms)",
             ok ? "PASSED: record -> deko3d replay -> GPU clear -> sync -> CPU read back"
                : "FAILED (see above)",
             (unsigned long)(armTicksToNs(armGetSystemTick() - t0) / 1000000ULL));
}
