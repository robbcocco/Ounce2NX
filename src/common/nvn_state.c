/*
 * NVN state objects and the getters of builders and objects (o2n/nvn_state.h).
 *
 * The state objects hold deko3d's own state words where the sizes allow
 * (o2n/nvn_abi.h), so a bind copies them as they are; the getters read the
 * NVN values back out of them. Every getter returns what the matching setter
 * stored. Where NVN asks for something this backend does not keep, the
 * function says so once in the log and answers with NVN's "none" value.
 *
 * NVNboolean is one byte: a caller may leave the upper bits of the register
 * undefined, so boolean arguments are tested on their low byte, and boolean
 * results go out through uint8_t pointers.
 *
 * Portable; runs on game threads (no libc).
 */

#include "o2n/nvn_state.h"

#include <stdbool.h>
#include <stdint.h>

#include <deko3d.h>

#include "o2n/log.h"
#include "o2n/nvn_abi.h"
#include "o2n/nvn_fmt.h"
#include "o2n/nvn_vmap.h"
#include "o2n/util.h"

#define NB(x) (((uint32_t)(x) & 0xFFu) != 0)

#define ONCE(...)                                                                                  \
    do {                                                                                           \
        static bool once_;                                                                         \
        if (!__atomic_exchange_n(&once_, true, __ATOMIC_RELAXED)) {                                \
            O2N_ERR(__VA_ARGS__);                                                                  \
        }                                                                                          \
    } while (0)
#define NOTE_ONCE(...)                                                                             \
    do {                                                                                           \
        static bool once_;                                                                         \
        if (!__atomic_exchange_n(&once_, true, __ATOMIC_RELAXED)) {                                \
            O2N_INFO(__VA_ARGS__);                                                                 \
        }                                                                                          \
    } while (0)

/* NVNface */
#define FACE_FRONT 1
#define FACE_BACK 2

/* NVNtextureSwizzle R, G, B, A (the identity). */
static const uint8_t k_identity[4] = {2, 3, 4, 5};

static void put_b(uint8_t *p, bool v)
{
    if (p) {
        *p = v ? 1 : 0;
    }
}

static void put_i(int *p, int v)
{
    if (p) {
        *p = v;
    }
}

/* --- blend state --------------------------------------------------------------------------- */

/* NVN's constant factors are 0x61..0x64, deko3d's 0x21..0x24; the others are
   the same numbers. */
static uint32_t dk_blend_factor(int f)
{
    return f >= 0x61 && f <= 0x64 ? (uint32_t)(f - 0x40) : (uint32_t)f;
}

static int nvn_blend_factor(uint32_t f)
{
    return f >= 0x21 && f <= 0x24 ? (int)(f + 0x40) : (int)f;
}

static DkBlendState blend_get(const NvnBlendState *s)
{
    DkBlendState b;
    o2n_memcpy(&b, &s->state, 4);
    return b;
}

static void blend_put(NvnBlendState *s, const DkBlendState *b)
{
    o2n_memcpy(&s->state, b, 4);
}

static void nvnBlendStateSetDefaults(NvnBlendState *s)
{
    /* Advanced blending: mode none, uncorrelated overlap, premultiplied
       source and normalized destination on, as NV_blend_equation_advanced
       starts. One title's SDK driver sets the same (its default word: mode
       0, overlap 0, both bits on, ADD equations, ONE/ZERO factors). */
    s->target = NVN_BLEND_PREMUL_BIT | NVN_BLEND_NORMDST_BIT;
    DkBlendState b;
    dkBlendStateDefaults(&b);
    blend_put(s, &b);
}

static void nvnBlendStateSetBlendTarget(NvnBlendState *s, int t)
{
    s->target = (s->target & ~NVN_BLEND_TARGET_MASK) | ((uint32_t)t & NVN_BLEND_TARGET_MASK);
}

static int nvnBlendStateGetBlendTarget(const NvnBlendState *s)
{
    return (int)(s->target & NVN_BLEND_TARGET_MASK);
}

static void nvnBlendStateSetBlendFunc(NvnBlendState *s, int sr, int dr, int sa, int da)
{
    DkBlendState b = blend_get(s);
    b.srcColorBlendFactor = (DkBlendFactor)dk_blend_factor(sr);
    b.dstColorBlendFactor = (DkBlendFactor)dk_blend_factor(dr);
    b.srcAlphaBlendFactor = (DkBlendFactor)dk_blend_factor(sa);
    b.dstAlphaBlendFactor = (DkBlendFactor)dk_blend_factor(da);
    blend_put(s, &b);
}

static void nvnBlendStateGetBlendFunc(const NvnBlendState *s, int *sr, int *dr, int *sa, int *da)
{
    DkBlendState b = blend_get(s);
    put_i(sr, nvn_blend_factor(b.srcColorBlendFactor));
    put_i(dr, nvn_blend_factor(b.dstColorBlendFactor));
    put_i(sa, nvn_blend_factor(b.srcAlphaBlendFactor));
    put_i(da, nvn_blend_factor(b.dstAlphaBlendFactor));
}

static void nvnBlendStateSetBlendEquation(NvnBlendState *s, int er, int ea)
{
    DkBlendState b = blend_get(s);
    b.colorBlendOp = (DkBlendOp)er;
    b.alphaBlendOp = (DkBlendOp)ea;
    blend_put(s, &b);
}

static void nvnBlendStateGetBlendEquation(const NvnBlendState *s, int *er, int *ea)
{
    DkBlendState b = blend_get(s);
    put_i(er, (int)b.colorBlendOp);
    put_i(ea, (int)b.alphaBlendOp);
}

static void nvnBlendStateSetAdvancedMode(NvnBlendState *s, int m)
{
    if (m) {
        ONCE("NVN: advanced blend mode %d: the Switch 1 backend has no advanced blending; the "
             "state's regular blend function is used",
             m);
    }
    s->target = (s->target & ~(0xFFu << NVN_BLEND_ADV_SHIFT)) |
                ((uint32_t)m & 0xFFu) << NVN_BLEND_ADV_SHIFT;
}

static int nvnBlendStateGetAdvancedMode(const NvnBlendState *s)
{
    return (int)(s->target >> NVN_BLEND_ADV_SHIFT & 0xFFu);
}

static void nvnBlendStateSetAdvancedOverlap(NvnBlendState *s, int o)
{
    s->target = (s->target & ~(3u << NVN_BLEND_OVERLAP_SHIFT)) |
                ((uint32_t)o & 3u) << NVN_BLEND_OVERLAP_SHIFT;
}

static int nvnBlendStateGetAdvancedOverlap(const NvnBlendState *s)
{
    return (int)(s->target >> NVN_BLEND_OVERLAP_SHIFT & 3u);
}

static void nvnBlendStateSetAdvancedPremultipliedSrc(NvnBlendState *s, uint32_t e)
{
    s->target = NB(e) ? s->target | NVN_BLEND_PREMUL_BIT : s->target & ~NVN_BLEND_PREMUL_BIT;
}

static bool nvnBlendStateGetAdvancedPremultipliedSrc(const NvnBlendState *s)
{
    return (s->target & NVN_BLEND_PREMUL_BIT) != 0;
}

static void nvnBlendStateSetAdvancedNormalizedDst(NvnBlendState *s, uint32_t e)
{
    s->target = NB(e) ? s->target | NVN_BLEND_NORMDST_BIT : s->target & ~NVN_BLEND_NORMDST_BIT;
}

static bool nvnBlendStateGetAdvancedNormalizedDst(const NvnBlendState *s)
{
    return (s->target & NVN_BLEND_NORMDST_BIT) != 0;
}

/* --- colour and channel mask state ----------------------------------------------------------- */

static DkColorState color_get(const NvnColorState *s)
{
    DkColorState c;
    o2n_memcpy(&c, s, 4);
    return c;
}

static void nvnColorStateSetDefaults(NvnColorState *s)
{
    DkColorState c;
    dkColorStateDefaults(&c);
    o2n_memcpy(s, &c, 4);
}

static void nvnColorStateSetBlendEnable(NvnColorState *s, int i, uint32_t en)
{
    DkColorState c = color_get(s);
    dkColorStateSetBlendEnable(&c, (uint32_t)i, NB(en));
    o2n_memcpy(s, &c, 4);
}

static bool nvnColorStateGetBlendEnable(const NvnColorState *s, int i)
{
    DkColorState c = color_get(s);
    return i >= 0 && i < 8 && (c.blendEnableMask >> i & 1u);
}

static void nvnColorStateSetLogicOp(NvnColorState *s, int op)
{
    DkColorState c = color_get(s);
    c.logicOp = (DkLogicOp)op;
    o2n_memcpy(s, &c, 4);
}

static int nvnColorStateGetLogicOp(const NvnColorState *s)
{
    return (int)color_get(s).logicOp;
}

static void nvnColorStateSetAlphaTest(NvnColorState *s, int f)
{
    DkColorState c = color_get(s);
    c.alphaCompareOp = (DkCompareOp)f;
    o2n_memcpy(s, &c, 4);
}

static int nvnColorStateGetAlphaTest(const NvnColorState *s)
{
    return (int)color_get(s).alphaCompareOp;
}

static void nvnChannelMaskStateSetDefaults(NvnChannelMaskState *s)
{
    DkColorWriteState w;
    dkColorWriteStateDefaults(&w);
    s->masks = w.masks;
}

static void nvnChannelMaskStateSetChannelMask(NvnChannelMaskState *s, int i, uint32_t r,
                                              uint32_t g, uint32_t b, uint32_t a)
{
    if (i < 0 || i >= 8) {
        return;
    }
    uint32_t m = (NB(r) ? 1u : 0) | (NB(g) ? 2u : 0) | (NB(b) ? 4u : 0) | (NB(a) ? 8u : 0);
    s->masks = (s->masks & ~(0xFu << (4 * i))) | m << (4 * i);
}

static void nvnChannelMaskStateGetChannelMask(const NvnChannelMaskState *s, int i, uint8_t *r,
                                              uint8_t *g, uint8_t *b, uint8_t *a)
{
    uint32_t m = i >= 0 && i < 8 ? s->masks >> (4 * i) & 0xFu : 0;
    put_b(r, m & 1u);
    put_b(g, m & 2u);
    put_b(b, m & 4u);
    put_b(a, m & 8u);
}

/* --- depth-stencil state ------------------------------------------------------------------- */

#define DS_EDIT(stmt)                                                                              \
    do {                                                                                           \
        DkDepthStencilState d;                                                                     \
        o2n_memcpy(&d, s, 8);                                                                      \
        stmt;                                                                                      \
        o2n_memcpy(s, &d, 8);                                                                      \
    } while (0)

static DkDepthStencilState ds_get(const NvnDepthStencilState *s)
{
    DkDepthStencilState d;
    o2n_memcpy(&d, s, 8);
    return d;
}

static void nvnDepthStencilStateSetDefaults(NvnDepthStencilState *s)
{
    DkDepthStencilState d;
    dkDepthStencilStateDefaults(&d);
    d.depthTestEnable = 0;
    d.depthWriteEnable = 1;
    d.depthCompareOp = DkCompareOp_Less;
    o2n_memcpy(s, &d, 8);
}

static void nvnDepthStencilStateSetDepthTestEnable(NvnDepthStencilState *s, uint32_t e)
{
    DS_EDIT(d.depthTestEnable = NB(e));
}

static bool nvnDepthStencilStateGetDepthTestEnable(const NvnDepthStencilState *s)
{
    return ds_get(s).depthTestEnable;
}

static void nvnDepthStencilStateSetDepthWriteEnable(NvnDepthStencilState *s, uint32_t e)
{
    DS_EDIT(d.depthWriteEnable = NB(e));
}

static bool nvnDepthStencilStateGetDepthWriteEnable(const NvnDepthStencilState *s)
{
    return ds_get(s).depthWriteEnable;
}

static void nvnDepthStencilStateSetDepthFunc(NvnDepthStencilState *s, int f)
{
    DS_EDIT(d.depthCompareOp = (DkCompareOp)f);
}

static int nvnDepthStencilStateGetDepthFunc(const NvnDepthStencilState *s)
{
    return (int)ds_get(s).depthCompareOp;
}

static void nvnDepthStencilStateSetStencilTestEnable(NvnDepthStencilState *s, uint32_t e)
{
    DS_EDIT(d.stencilTestEnable = NB(e));
}

static bool nvnDepthStencilStateGetStencilTestEnable(const NvnDepthStencilState *s)
{
    return ds_get(s).stencilTestEnable;
}

static void nvnDepthStencilStateSetStencilFunc(NvnDepthStencilState *s, int face, int f)
{
    DS_EDIT({
        if (face & FACE_FRONT) {
            d.stencilFrontCompareOp = (DkCompareOp)f;
        }
        if (face & FACE_BACK) {
            d.stencilBackCompareOp = (DkCompareOp)f;
        }
    });
}

/* FRONT_AND_BACK reads the front face's. */
static int nvnDepthStencilStateGetStencilFunc(const NvnDepthStencilState *s, int face)
{
    DkDepthStencilState d = ds_get(s);
    return (int)(face == FACE_BACK ? d.stencilBackCompareOp : d.stencilFrontCompareOp);
}

static void nvnDepthStencilStateSetStencilOp(NvnDepthStencilState *s, int face, int fail,
                                             int zfail, int zpass)
{
    DS_EDIT({
        if (face & FACE_FRONT) {
            d.stencilFrontFailOp = (DkStencilOp)fail;
            d.stencilFrontDepthFailOp = (DkStencilOp)zfail;
            d.stencilFrontPassOp = (DkStencilOp)zpass;
        }
        if (face & FACE_BACK) {
            d.stencilBackFailOp = (DkStencilOp)fail;
            d.stencilBackDepthFailOp = (DkStencilOp)zfail;
            d.stencilBackPassOp = (DkStencilOp)zpass;
        }
    });
}

static void nvnDepthStencilStateGetStencilOp(const NvnDepthStencilState *s, int face, int *fail,
                                             int *zfail, int *zpass)
{
    DkDepthStencilState d = ds_get(s);
    bool back = face == FACE_BACK;
    put_i(fail, (int)(back ? d.stencilBackFailOp : d.stencilFrontFailOp));
    put_i(zfail, (int)(back ? d.stencilBackDepthFailOp : d.stencilFrontDepthFailOp));
    put_i(zpass, (int)(back ? d.stencilBackPassOp : d.stencilFrontPassOp));
}

/* --- multisample state --------------------------------------------------------------------- */

/* The driver's defaults (Switch 1 and Switch 2 drivers alike): multisampling
   and the alpha-to-coverage dither on, everything else off. */
static void nvnMultisampleStateSetDefaults(NvnMultisampleState *s)
{
    o2n_memset(s, 0, sizeof(*s));
    s->enable = 1;
    s->a2c_dither = 1;
}

static void nvnMultisampleStateSetMultisampleEnable(NvnMultisampleState *s, uint32_t e)
{
    s->enable = NB(e);
}

static bool nvnMultisampleStateGetMultisampleEnable(const NvnMultisampleState *s)
{
    return s->enable;
}

static void nvnMultisampleStateSetSamples(NvnMultisampleState *s, int n)
{
    s->samples = (uint8_t)n;
}

static int nvnMultisampleStateGetSamples(const NvnMultisampleState *s)
{
    return s->samples;
}

static void nvnMultisampleStateSetAlphaToCoverageEnable(NvnMultisampleState *s, uint32_t e)
{
    s->alpha_to_coverage = NB(e);
}

static bool nvnMultisampleStateGetAlphaToCoverageEnable(const NvnMultisampleState *s)
{
    return s->alpha_to_coverage;
}

static void nvnMultisampleStateSetAlphaToCoverageDither(NvnMultisampleState *s, uint32_t e)
{
    s->a2c_dither = NB(e);
}

static bool nvnMultisampleStateGetAlphaToCoverageDither(const NvnMultisampleState *s)
{
    return s->a2c_dither;
}

/* Rasterizer samples for target-independent rasterization; 0: the target's
   samples. The replay passes it as deko3d's rasterizer mode. */
static void nvnMultisampleStateSetRasterSamples(NvnMultisampleState *s, int n)
{
    s->raster_samples = (uint8_t)n;
}

static int nvnMultisampleStateGetRasterSamples(const NvnMultisampleState *s)
{
    return s->raster_samples;
}

static void nvnMultisampleStateSetCoverageModulationMode(NvnMultisampleState *s, int m)
{
    s->coverage_modulation = (uint8_t)(m & 3);
}

static int nvnMultisampleStateGetCoverageModulationMode(const NvnMultisampleState *s)
{
    return s->coverage_modulation;
}

static void nvnMultisampleStateSetCoverageToColorEnable(NvnMultisampleState *s, uint32_t e)
{
    s->coverage_to_color = (uint8_t)(NB(e) ? s->coverage_to_color | NVN_MS_COV2COLOR_ON
                                           : s->coverage_to_color & ~NVN_MS_COV2COLOR_ON);
}

static bool nvnMultisampleStateGetCoverageToColorEnable(const NvnMultisampleState *s)
{
    return (s->coverage_to_color & NVN_MS_COV2COLOR_ON) != 0;
}

static void nvnMultisampleStateSetCoverageToColorOutput(NvnMultisampleState *s, int o)
{
    s->coverage_to_color = (uint8_t)((s->coverage_to_color & NVN_MS_COV2COLOR_ON) | (o & 7));
}

static int nvnMultisampleStateGetCoverageToColorOutput(const NvnMultisampleState *s)
{
    return s->coverage_to_color & 7;
}

static void ms_flag(NvnMultisampleState *s, uint32_t bit, uint32_t e)
{
    s->flags = (uint8_t)(NB(e) ? s->flags | bit : s->flags & ~bit);
}

static void nvnMultisampleStateSetSampleLocationsEnable(NvnMultisampleState *s, uint32_t e)
{
    ms_flag(s, NVN_MS_LOCATIONS, e);
}

static bool nvnMultisampleStateGetSampleLocationsEnable(const NvnMultisampleState *s)
{
    return (s->flags & NVN_MS_LOCATIONS) != 0;
}

static void nvnMultisampleStateSetSampleLocationsGridEnable(NvnMultisampleState *s, uint32_t e)
{
    ms_flag(s, NVN_MS_LOCATIONS_GRID, e);
}

static bool nvnMultisampleStateGetSampleLocationsGridEnable(const NvnMultisampleState *s)
{
    return (s->flags & NVN_MS_LOCATIONS_GRID) != 0;
}

/* NVN2 (no prototype known; a state setter like the others). */
static void nvnMultisampleStateSetCoverageTruncationEnable(NvnMultisampleState *s, uint32_t e)
{
    ms_flag(s, NVN_MS_TRUNCATION, e);
}

static bool nvnMultisampleStateGetCoverageTruncationEnable(const NvnMultisampleState *s)
{
    return (s->flags & NVN_MS_TRUNCATION) != 0;
}

/* The locations themselves do not fit the game's state object (8 bytes are
   known to be safe): the GPU keeps its standard locations. */
static void nvnMultisampleStateSetSampleLocations(NvnMultisampleState *s, int first, int n,
                                                  const float *xy)
{
    (void)s;
    (void)xy;
    ONCE("NVN: programmable sample locations (%d from %d) are not kept; the standard "
         "locations are used",
         n, first);
}

/* The grid the GPU's 16 programmable locations cover: 16 / samples pixels
   (width first, also assumed for 2 and 8 samples), one pixel with the grid
   off. */
static void nvnMultisampleStateGetSampleLocationsGrid(const NvnMultisampleState *s, int *w, int *h)
{
    int gw = 1, gh = 1;
    if (s->flags & NVN_MS_LOCATIONS_GRID) {
        int n = s->samples > 1 ? s->samples : 1;
        int px = n >= 16 ? 1 : 16 / n;
        gw = px >= 4 ? 4 : px;
        gh = px / gw;
    }
    put_i(w, gw);
    put_i(h, gh);
}

/* --- polygon state ------------------------------------------------------------------------- */

/* The Switch 2 driver's layout: bits 0-1 the cull face, 2 the front face,
   3-4 the polygon mode, 15-18 the polygon offset enables; SetDefaults
   writes 0x14 (cull none, CCW, fill). A setter changes its field alone, so
   a game that never calls SetDefaults (Donkey Kong Bananza) leaves the
   other bits as its memory had them: the replay reads these four fields
   alone (nvn_dk.c OP_POLYGON). */
static void ps_set(NvnPolygonState *s, unsigned shift, unsigned bits, int v)
{
    uint32_t m = ((1u << bits) - 1u) << shift;
    s->words[0] = (s->words[0] & ~m) | ((uint32_t)v << shift & m);
}

static int ps_get(const NvnPolygonState *s, unsigned shift, unsigned bits)
{
    return (int)(s->words[0] >> shift & ((1u << bits) - 1u));
}

static void nvnPolygonStateSetDefaults(NvnPolygonState *s)
{
    s->words[0] = 0x14;
}

static void nvnPolygonStateSetCullFace(NvnPolygonState *s, int f)
{
    ps_set(s, 0, 2, f);
}

static int nvnPolygonStateGetCullFace(const NvnPolygonState *s)
{
    return ps_get(s, 0, 2);
}

static void nvnPolygonStateSetFrontFace(NvnPolygonState *s, int f)
{
    ps_set(s, 2, 1, f);
}

static int nvnPolygonStateGetFrontFace(const NvnPolygonState *s)
{
    return ps_get(s, 2, 1);
}

static void nvnPolygonStateSetPolygonMode(NvnPolygonState *s, int m)
{
    ps_set(s, 3, 2, m);
}

static int nvnPolygonStateGetPolygonMode(const NvnPolygonState *s)
{
    return ps_get(s, 3, 2);
}

static void nvnPolygonStateSetPolygonOffsetEnables(NvnPolygonState *s, int e)
{
    ps_set(s, 15, 4, e);
}

static int nvnPolygonStateGetPolygonOffsetEnables(const NvnPolygonState *s)
{
    return ps_get(s, 15, 4);
}

/* --- vertex attribute and stream state ----------------------------------------------------- */

static DkVtxAttribState va_get(const NvnVertexAttribState *s)
{
    DkVtxAttribState a;
    o2n_memcpy(&a, s, 4);
    return a;
}

static void nvnVertexAttribStateSetDefaults(NvnVertexAttribState *s)
{
    /* No format: a constant, given a size and type as deko3d gives unused
       attributes (the GPU rejects a constant without them). */
    DkVtxAttribState a = {0};
    a.isFixed = 1;
    a.size = DkVtxAttribSize_1x32;
    a.type = DkVtxAttribType_Float;
    o2n_memcpy(s, &a, 4);
}

static void nvnVertexAttribStateSetFormat(NvnVertexAttribState *s, int f, int64_t off)
{
    DkVtxAttribState a = va_get(s);
    const O2nNvnFormat *fm = o2n_nvn_format((uint32_t)f);
    if (!fm || !fm->vsize) {
        if (f) {
            ONCE("NVN: vertex format 0x%x has no Switch 1 counterpart; the attribute reads 0", f);
        }
        a.isFixed = 1;
        a.size = DkVtxAttribSize_1x32;
        a.type = DkVtxAttribType_Float;
        a.isBgra = 0;
    } else {
        a.isFixed = 0;
        a.size = (DkVtxAttribSize)fm->vsize;
        a.type = (DkVtxAttribType)fm->vtype;
        a.isBgra = (fm->flags & O2N_FMT_BGRA) != 0;
    }
    if (off < 0 || off >= (1 << 14)) {
        ONCE("NVN: vertex attribute offset 0x%lx is past deko3d's 14 bits", (unsigned long)off);
    }
    a.offset = (uint32_t)off & 0x3FFFu;
    o2n_memcpy(s, &a, 4);
}

/* The state keeps deko3d's size and type, not the NVN format: the first NVN
   format with the same attribute layout is returned (NONE for a constant). */
static void nvnVertexAttribStateGetFormat(const NvnVertexAttribState *s, int *f, ptrdiff_t *off)
{
    DkVtxAttribState a = va_get(s);
    int fmt = NVN_FORMAT_NONE;
    if (!a.isFixed) {
        for (uint32_t i = 1; i < NVN_FORMAT_COUNT; i++) {
            const O2nNvnFormat *fm = o2n_nvn_format(i);
            if (fm && fm->vsize == (uint32_t)a.size && fm->vtype == (uint32_t)a.type &&
                ((fm->flags & O2N_FMT_BGRA) != 0) == (a.isBgra != 0)) {
                fmt = (int)i;
                break;
            }
        }
    }
    put_i(f, fmt);
    if (off) {
        *off = a.offset;
    }
}

static void nvnVertexAttribStateSetStreamIndex(NvnVertexAttribState *s, int i)
{
    DkVtxAttribState a = va_get(s);
    a.bufferId = (uint32_t)i & 31u;
    o2n_memcpy(s, &a, 4);
}

static int nvnVertexAttribStateGetStreamIndex(const NvnVertexAttribState *s)
{
    return (int)va_get(s).bufferId;
}

static void nvnVertexStreamStateSetDefaults(NvnVertexStreamState *s)
{
    s->stride = 0;
    s->divisor = 0;
}

static void nvnVertexStreamStateSetStride(NvnVertexStreamState *s, int64_t st)
{
    s->stride = (uint32_t)st;
}

static ptrdiff_t nvnVertexStreamStateGetStride(const NvnVertexStreamState *s)
{
    return (ptrdiff_t)s->stride;
}

static void nvnVertexStreamStateSetDivisor(NvnVertexStreamState *s, int d)
{
    s->divisor = (uint32_t)d;
}

static int nvnVertexStreamStateGetDivisor(const NvnVertexStreamState *s)
{
    return (int)s->divisor;
}

/* --- device ------------------------------------------------------------------------------ */

static int nvnDeviceBuilderGetFlags(const NvnDevBuilder *b)
{
    return (int)b->flags;
}

/* NVN2 (no prototype known; as nvnDeviceBuilderGetFlags). */
static int nvnDeviceGetFlags(const NvnDev *d)
{
    return (int)d->flags;
}

static int nvnDeviceGetWindowOriginMode(const NvnDev *d)
{
    return (int)d->origin;
}

static int nvnDeviceGetDepthMode(const NvnDev *d)
{
    return (int)d->depth;
}

/* --- memory pools and buffers ------------------------------------------------------------- */

static void *nvnMemoryPoolBuilderGetDevice(const NvnPoolBuilder *b)
{
    return b->dev;
}

static int nvnMemoryPoolBuilderGetFlags(const NvnPoolBuilder *b)
{
    return (int)b->flags;
}

static void *nvnMemoryPoolBuilderGetMemory(const NvnPoolBuilder *b)
{
    return b->mem;
}

static size_t nvnMemoryPoolBuilderGetSize(const NvnPoolBuilder *b)
{
    return (size_t)b->size;
}

static size_t nvnMemoryPoolGetSize(const NvnPool *p)
{
    return p->magic == NVN_POOL_MAGIC ? (size_t)p->size : 0;
}

static void *nvnBufferBuilderGetDevice(const NvnBufBuilder *b)
{
    return b->dev;
}

static const NvnPool *nvnBufferBuilderGetMemoryPool(const NvnBufBuilder *b)
{
    return b->pool;
}

static ptrdiff_t nvnBufferBuilderGetMemoryOffset(const NvnBufBuilder *b)
{
    return (ptrdiff_t)b->off;
}

static size_t nvnBufferBuilderGetSize(const NvnBufBuilder *b)
{
    return (size_t)b->size;
}

static ptrdiff_t nvnBufferGetMemoryOffset(const NvnBuf *buf)
{
    return (ptrdiff_t)buf->off;
}

/* Debug IDs: unique while the object lives; the object's address. */
static uint64_t nvnBufferGetDebugID(const NvnBuf *buf)
{
    return (uint64_t)(uintptr_t)buf;
}

/* --- texture builders and textures -------------------------------------------------------- */

static void *nvnTextureBuilderGetDevice(const NvnTexBuilder *b)
{
    return b->dev;
}

static int nvnTextureBuilderGetFlags(const NvnTexBuilder *b)
{
    return (int)b->flags;
}

static int nvnTextureBuilderGetTarget(const NvnTexBuilder *b)
{
    return (int)b->target;
}

static int nvnTextureBuilderGetFormat(const NvnTexBuilder *b)
{
    return (int)b->format;
}

static int nvnTextureBuilderGetDepth(const NvnTexBuilder *b)
{
    return b->depth;
}

static int nvnTextureBuilderGetLevels(const NvnTexBuilder *b)
{
    return b->levels;
}

static int nvnTextureBuilderGetSamples(const NvnTexBuilder *b)
{
    return b->samples;
}

static const NvnPool *nvnTextureBuilderGetMemoryPool(const NvnTexBuilder *b)
{
    return b->pool;
}

static ptrdiff_t nvnTextureBuilderGetMemoryOffset(const NvnTexBuilder *b)
{
    return (ptrdiff_t)b->off;
}

static ptrdiff_t nvnTextureBuilderGetStride(const NvnTexBuilder *b)
{
    return (ptrdiff_t)b->stride;
}

static void nvnTextureBuilderSetSwizzle(NvnTexBuilder *b, int r, int g, int bl, int a)
{
    b->swizzle[0] = (uint8_t)r;
    b->swizzle[1] = (uint8_t)g;
    b->swizzle[2] = (uint8_t)bl;
    b->swizzle[3] = (uint8_t)a;
    b->has_swizzle = o2n_memcmp(b->swizzle, k_identity, 4) != 0;
}

static void get_swizzle(const uint8_t *sw, bool has, int *r, int *g, int *b, int *a)
{
    const uint8_t *s = has ? sw : k_identity;
    put_i(r, s[0]);
    put_i(g, s[1]);
    put_i(b, s[2]);
    put_i(a, s[3]);
}

static void nvnTextureBuilderGetSwizzle(const NvnTexBuilder *b, int *r, int *g, int *bl, int *a)
{
    get_swizzle(b->swizzle, b->has_swizzle, r, g, bl, a);
}

static void nvnTextureBuilderSetDepthStencilMode(NvnTexBuilder *b, int m)
{
    b->dsmode = (uint8_t)m;
}

static int nvnTextureBuilderGetDepthStencilMode(const NvnTexBuilder *b)
{
    return b->dsmode;
}

/* Packaged data is read from the pool the texture is placed in; the
   pointer is kept for the getter only. */
static void nvnTextureBuilderSetPackagedTextureData(NvnTexBuilder *b, const void *p)
{
    b->pkg_data = p;
}

static const void *nvnTextureBuilderGetPackagedTextureData(const NvnTexBuilder *b)
{
    return b->pkg_data;
}

/* NVN2 (no prototype known): the layout SetPackagedTextureLayout gave, or
   NULL. */
static const void *nvnTextureBuilderGetPackagedTextureLayout(const NvnTexBuilder *b)
{
    return b->has_layout ? b->layout : NULL;
}

static void nvnTextureBuilderSetGLTextureName(NvnTexBuilder *b, uint32_t name)
{
    if (name) {
        NOTE_ONCE("NVN: a GL texture name was given to a texture builder; there is no GL here "
                  "(kept for the getter only)");
    }
    b->gl_name = name;
}

static uint32_t nvnTextureBuilderGetGLTextureName(const NvnTexBuilder *b)
{
    return b->gl_name;
}

/* Storage classes: the GPU page kind of the texture's image (o2n/nvn_vmap.h).
   Games pass them back in nvnMemoryPoolMapVirtual requests, and the pages of
   a virtual pool are mapped with that kind. "Raw" classes are the same here:
   the backend makes no compressed images. */
static int nvnTextureBuilderGetStorageClass(const NvnTexBuilder *b)
{
    return (int)o2n_nvn_storage_class(b->format, b->flags, b->target);
}

static int nvnTextureBuilderGetRawStorageClass(const NvnTexBuilder *b)
{
    return (int)o2n_nvn_raw_storage_class(b->format, b->flags);
}

static int nvnTextureGetStorageClass(const NvnTex *t)
{
    return (int)o2n_nvn_storage_class(t->format, t->flags, t->target);
}

static int nvnTextureGetRawStorageClass(const NvnTex *t)
{
    return (int)o2n_nvn_raw_storage_class(t->format, t->flags);
}

/* ZCull save and restore are not done (a GPU optimisation only), so they
   need no storage. */
static size_t nvnTextureBuilderGetZCullStorageSize(const NvnTexBuilder *b)
{
    (void)b;
    return 0;
}

static size_t nvnTextureGetZCullStorageSize(const NvnTex *t)
{
    (void)t;
    return 0;
}

/* NVNtextureSparseTileLayout: 4 ints and 16 reserved bytes. No sparse
   textures here: no tiled levels. */
static void sparse_layout(void *out)
{
    ONCE("NVN: a sparse texture tile layout was asked for; the Switch 1 backend has no sparse "
         "textures (no tiled levels returned)");
    if (out) {
        o2n_memset(out, 0, 32);
    }
}

static void nvnTextureBuilderGetSparseTileLayout(const NvnTexBuilder *b, void *out)
{
    (void)b;
    sparse_layout(out);
}

static void nvnTextureGetSparseTileLayout(const NvnTex *t, void *out)
{
    (void)t;
    sparse_layout(out);
}

static int nvnTextureGetDepth(const NvnTex *t)
{
    return t->depth;
}

static int nvnTextureGetLevels(const NvnTex *t)
{
    return t->levels;
}

static int nvnTextureGetSamples(const NvnTex *t)
{
    return t->samples;
}

static const NvnPool *nvnTextureGetMemoryPool(const NvnTex *t)
{
    return t->pool;
}

static ptrdiff_t nvnTextureGetMemoryOffset(const NvnTex *t)
{
    return (ptrdiff_t)t->off;
}

static ptrdiff_t nvnTextureGetStride(const NvnTex *t)
{
    return (ptrdiff_t)t->stride;
}

static void nvnTextureGetSwizzle(const NvnTex *t, int *r, int *g, int *b, int *a)
{
    get_swizzle(t->swizzle, t->has_swizzle, r, g, b, a);
}

static int nvnTextureGetDepthStencilMode(const NvnTex *t)
{
    return t->dsmode;
}

static uint64_t nvnTextureGetTextureAddress(const NvnTex *t)
{
    return t->magic == NVN_TEX_MAGIC ? t->gpu : 0;
}

static uint64_t nvnTextureGetDebugID(const NvnTex *t)
{
    return (uint64_t)(uintptr_t)t;
}

/* Same properties and storage (not the same object). */
static bool nvnTextureCompare(const NvnTex *a, const NvnTex *b)
{
    return a->flags == b->flags && a->target == b->target && a->format == b->format &&
           a->width == b->width && a->height == b->height && a->depth == b->depth &&
           a->levels == b->levels && a->samples == b->samples && a->pool == b->pool &&
           a->off == b->off && a->stride == b->stride && a->has_swizzle == b->has_swizzle &&
           (!a->has_swizzle || o2n_memcmp(a->swizzle, b->swizzle, 4) == 0) &&
           a->dsmode == b->dsmode;
}

/* --- texture views ------------------------------------------------------------------------- */

static bool nvnTextureViewGetLevels(const NvnView *v, int *base, int *n)
{
    bool set = (v->set & NVN_VIEW_LEVELS) != 0;
    put_i(base, set ? v->base_level : 0);
    put_i(n, set ? v->nlevels : 0);
    return set;
}

static bool nvnTextureViewGetLayers(const NvnView *v, int *min, int *n)
{
    bool set = (v->set & NVN_VIEW_LAYERS) != 0;
    put_i(min, set ? v->min_layer : 0);
    put_i(n, set ? v->nlayers : 0);
    return set;
}

static bool nvnTextureViewGetFormat(const NvnView *v, int *f)
{
    bool set = (v->set & NVN_VIEW_FORMAT) != 0;
    put_i(f, set ? v->format : NVN_FORMAT_NONE);
    return set;
}

static bool nvnTextureViewGetTarget(const NvnView *v, int *t)
{
    bool set = (v->set & NVN_VIEW_TARGET) != 0;
    put_i(t, set ? v->target : 0);
    return set;
}

static bool nvnTextureViewGetSwizzle(const NvnView *v, int *r, int *g, int *b, int *a)
{
    bool set = (v->set & NVN_VIEW_SWIZZLE) != 0;
    get_swizzle(v->swizzle, set, r, g, b, a);
    return set;
}

static bool nvnTextureViewGetDepthStencilMode(const NvnView *v, int *m)
{
    bool set = (v->set & NVN_VIEW_DSMODE) != 0;
    put_i(m, set ? v->dsmode : 0);
    return set;
}

/* Equal when the same properties are set to the same values. */
static bool nvnTextureViewCompare(const NvnView *a, const NvnView *b)
{
    uint8_t s = a->set;
    if (s != b->set) {
        return false;
    }
    return (!(s & NVN_VIEW_LEVELS) ||
            (a->base_level == b->base_level && a->nlevels == b->nlevels)) &&
           (!(s & NVN_VIEW_LAYERS) || (a->min_layer == b->min_layer && a->nlayers == b->nlayers)) &&
           (!(s & NVN_VIEW_FORMAT) || a->format == b->format) &&
           (!(s & NVN_VIEW_TARGET) || a->target == b->target) &&
           (!(s & NVN_VIEW_SWIZZLE) || o2n_memcmp(a->swizzle, b->swizzle, 4) == 0) &&
           (!(s & NVN_VIEW_DSMODE) || a->dsmode == b->dsmode);
}

/* --- samplers ------------------------------------------------------------------------------ */

static void params_minmag(const NvnSamplerParams *p, int *mi, int *ma)
{
    put_i(mi, p->min_filter);
    put_i(ma, p->mag_filter);
}

static void params_wrap(const NvnSamplerParams *p, int *s, int *t, int *r)
{
    put_i(s, p->wrap_s);
    put_i(t, p->wrap_t);
    put_i(r, p->wrap_r);
}

static void params_lod(const NvnSamplerParams *p, float *lo, float *hi)
{
    if (lo) {
        *lo = p->lod_min;
    }
    if (hi) {
        *hi = p->lod_max;
    }
}

static void params_compare(const NvnSamplerParams *p, int *m, int *f)
{
    put_i(m, p->compare_mode);
    put_i(f, p->compare_func);
}

/* The border colour is kept as four raw 32-bit words: floats, or integers
   for the i and ui setters (the GPU reads the words by the format). */
static void params_border(const NvnSamplerParams *p, void *out)
{
    if (out) {
        o2n_memcpy(out, p->border, 16);
    }
}

/* NVN's own defaults, from the driver's code (the same in Switch 1 and
   Switch 2 drivers): linear min and mag filters without mipmaps, repeat on
   all three axes, compare LESS, LOD 0..1000, bias 0, anisotropy 1. The
   device stays: games set it before the defaults. */
static void nvnSamplerBuilderSetDefaults(NvnSamplerBuilder *b)
{
    void *dev = b->dev;
    o2n_memset(b, 0, sizeof(*b));
    b->dev = dev;
    b->p.min_filter = 1; /* LINEAR */
    b->p.mag_filter = 1; /* LINEAR */
    b->p.wrap_s = b->p.wrap_t = b->p.wrap_r = 1; /* REPEAT */
    b->p.compare_func = 2; /* LESS */
    b->p.lod_min = 0.0f;
    b->p.lod_max = 1000.0f;
    b->p.aniso = 1.0f;
}

static void *nvnSamplerBuilderGetDevice(const NvnSamplerBuilder *b)
{
    return b->dev;
}

static void nvnSamplerBuilderGetMinMagFilter(const NvnSamplerBuilder *b, int *mi, int *ma)
{
    params_minmag(&b->p, mi, ma);
}

static void nvnSamplerBuilderGetWrapMode(const NvnSamplerBuilder *b, int *s, int *t, int *r)
{
    params_wrap(&b->p, s, t, r);
}

static void nvnSamplerBuilderGetLodClamp(const NvnSamplerBuilder *b, float *lo, float *hi)
{
    params_lod(&b->p, lo, hi);
}

static float nvnSamplerBuilderGetLodBias(const NvnSamplerBuilder *b)
{
    return b->p.lod_bias;
}

static void nvnSamplerBuilderGetCompare(const NvnSamplerBuilder *b, int *m, int *f)
{
    params_compare(&b->p, m, f);
}

static void nvnSamplerBuilderGetBorderColor(const NvnSamplerBuilder *b, float *c)
{
    params_border(&b->p, c);
}

static void nvnSamplerBuilderGetBorderColori(const NvnSamplerBuilder *b, int *c)
{
    params_border(&b->p, c);
}

static void nvnSamplerBuilderGetBorderColorui(const NvnSamplerBuilder *b, uint32_t *c)
{
    params_border(&b->p, c);
}

static void nvnSamplerBuilderSetBorderColori(NvnSamplerBuilder *b, const int *c)
{
    if (c) {
        o2n_memcpy(b->p.border, c, 16);
    }
}

static void nvnSamplerBuilderSetBorderColorui(NvnSamplerBuilder *b, const uint32_t *c)
{
    if (c) {
        o2n_memcpy(b->p.border, c, 16);
    }
}

static float nvnSamplerBuilderGetMaxAnisotropy(const NvnSamplerBuilder *b)
{
    return b->p.aniso;
}

static int nvnSamplerBuilderGetReductionFilter(const NvnSamplerBuilder *b)
{
    return b->p.reduction;
}

/* The sampler object has no room for it (games tell samplers apart by all
   bytes from 8 on, and those 40 bytes are taken): trilinear filtering stays
   exact. */
static void nvnSamplerBuilderSetLodSnap(NvnSamplerBuilder *b, float v)
{
    (void)b;
    if (v != 0.0f) {
        ONCE("NVN: sampler LOD snap %d/1000 is not kept; trilinear filtering stays exact",
             (int)(v * 1000.0f));
    }
}

static float nvnSamplerBuilderGetLodSnap(const NvnSamplerBuilder *b)
{
    (void)b;
    return 0.0f;
}

static void nvnSamplerGetMinMagFilter(const NvnSampler *s, int *mi, int *ma)
{
    params_minmag(&s->p, mi, ma);
}

static void nvnSamplerGetWrapMode(const NvnSampler *s, int *w, int *t, int *r)
{
    params_wrap(&s->p, w, t, r);
}

static void nvnSamplerGetLodClamp(const NvnSampler *s, float *lo, float *hi)
{
    params_lod(&s->p, lo, hi);
}

static float nvnSamplerGetLodBias(const NvnSampler *s)
{
    return s->p.lod_bias;
}

static void nvnSamplerGetCompare(const NvnSampler *s, int *m, int *f)
{
    params_compare(&s->p, m, f);
}

static void nvnSamplerGetBorderColor(const NvnSampler *s, float *c)
{
    params_border(&s->p, c);
}

static void nvnSamplerGetBorderColori(const NvnSampler *s, int *c)
{
    params_border(&s->p, c);
}

static void nvnSamplerGetBorderColorui(const NvnSampler *s, uint32_t *c)
{
    params_border(&s->p, c);
}

static float nvnSamplerGetMaxAnisotropy(const NvnSampler *s)
{
    return s->p.aniso;
}

static int nvnSamplerGetReductionFilter(const NvnSampler *s)
{
    return s->p.reduction;
}

static uint64_t nvnSamplerGetDebugID(const NvnSampler *s)
{
    return (uint64_t)(uintptr_t)s;
}

static bool nvnSamplerCompare(const NvnSampler *a, const NvnSampler *b)
{
    return o2n_memcmp(&a->p, &b->p, sizeof(a->p)) == 0;
}

/* --- queue builders ------------------------------------------------------------------------ */

static void *nvnQueueBuilderGetDevice(const NvnQueueBuilder *b)
{
    return b->dev;
}

static int nvnQueueBuilderGetFlags(const NvnQueueBuilder *b)
{
    return (int)b->flags;
}

static size_t nvnQueueBuilderGetCommandMemorySize(const NvnQueueBuilder *b)
{
    return b->cmd_size;
}

static size_t nvnQueueBuilderGetComputeMemorySize(const NvnQueueBuilder *b)
{
    return b->comp_size;
}

static size_t nvnQueueBuilderGetControlMemorySize(const NvnQueueBuilder *b)
{
    return b->ctl_size;
}

static size_t nvnQueueBuilderGetCommandFlushThreshold(const NvnQueueBuilder *b)
{
    return b->flush;
}

static void *nvnQueueBuilderGetPrimaryQueue(const NvnQueueBuilder *b)
{
    return b->primary;
}

/* The runtime's queues keep their own command memory (deko3d rings), so a
   queue needs none of the game's: one page, so a game's allocation of it
   still succeeds. */
static size_t nvnQueueBuilderGetQueueMemorySize(const NvnQueueBuilder *b)
{
    (void)b;
    return 4096;
}

static void nvnQueueBuilderSetQueueMemory(NvnQueueBuilder *b, void *m, size_t n)
{
    b->mem = m;
    b->mem_size = n > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)n;
}

static void *nvnQueueBuilderGetMemory(const NvnQueueBuilder *b)
{
    return b->mem;
}

static size_t nvnQueueBuilderGetMemorySize(const NvnQueueBuilder *b)
{
    return b->mem_size;
}

/* NVN2 (no prototypes known; setters and getters of one value as the Switch
   1 ones). The priority is kept for the getter: deko3d queues have none. */
static void nvnQueueBuilderSetQueuePriority(NvnQueueBuilder *b, int p)
{
    b->priority = p;
}

static int nvnQueueBuilderGetQueuePriority(const NvnQueueBuilder *b)
{
    return b->priority;
}

static void nvnQueueBuilderSetRayTracingMemorySize(NvnQueueBuilder *b, size_t n)
{
    b->rt_size = n > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)n;
}

static size_t nvnQueueBuilderGetRayTracingMemorySize(const NvnQueueBuilder *b)
{
    return b->rt_size;
}

/* --- window builders and windows ----------------------------------------------------------- */

static void *nvnWindowBuilderGetDevice(const NvnWinBuilder *b)
{
    return b->dev;
}

static void *nvnWindowBuilderGetNativeWindow(const NvnWinBuilder *b)
{
    return b->native;
}

static int nvnWindowBuilderGetPresentInterval(const NvnWinBuilder *b)
{
    return b->interval;
}

static int nvnWindowBuilderGetNumTextures(const NvnWinBuilder *b)
{
    return b->ntex;
}

static const NvnTex *nvnWindowBuilderGetTexture(const NvnWinBuilder *b, int i)
{
    return i >= 0 && i < b->ntex && i < NVN_WINDOW_TEXTURES ? b->tex[i] : NULL;
}

/* 0: all of them. */
static void nvnWindowBuilderSetNumActiveTextures(NvnWinBuilder *b, int n)
{
    b->nactive = n;
}

static int nvnWindowBuilderGetNumActiveTextures(const NvnWinBuilder *b)
{
    return b->nactive > 0 && b->nactive <= b->ntex ? b->nactive : b->ntex;
}

static void nvnWindowBuilderSetColorSpace(NvnWinBuilder *b, int cs)
{
    if (cs) {
        NOTE_ONCE("NVN: window colour space %d asked for; the Switch 1 output is SDR (kept for "
                  "the getter only)",
                  cs);
    }
    b->color_space = cs;
}

static int nvnWindowBuilderGetColorSpace(const NvnWinBuilder *b)
{
    return b->color_space;
}

static void *nvnWindowGetNativeWindow(const NvnWin *w)
{
    return w->native;
}

static void nvnWindowGetCrop(const NvnWin *w, int *rect)
{
    if (rect) {
        for (int i = 0; i < 4; i++) {
            rect[i] = w->crop[i];
        }
    }
}

static int nvnWindowGetNumTextures(const NvnWin *w)
{
    return w->ntex;
}

static int nvnWindowGetNumActiveTextures(const NvnWin *w)
{
    return w->nactive > 0 && w->nactive <= w->ntex ? w->nactive : w->ntex;
}

/* --- events -------------------------------------------------------------------------------- */

static void nvnEventBuilderSetDefaults(NvnEventBuilder *b)
{
    b->pool = NULL;
    b->off = 0;
}

static void nvnEventBuilderSetStorage(NvnEventBuilder *b, const NvnPool *p, int64_t off)
{
    b->pool = p;
    b->off = off;
}

static const NvnPool *nvnEventBuilderGetMemoryPool(const NvnEventBuilder *b)
{
    return b->pool;
}

static int64_t nvnEventBuilderGetMemoryOffset(const NvnEventBuilder *b)
{
    return b->off;
}

static const NvnPool *nvnEventGetMemoryPool(const NvnEvent *e)
{
    return e->magic == NVN_EVENT_MAGIC ? e->pool : NULL;
}

static int64_t nvnEventGetMemoryOffset(const NvnEvent *e)
{
    return e->magic == NVN_EVENT_MAGIC ? e->off : 0;
}

/* --- the table ----------------------------------------------------------------------------- */

#define E(f) {#f, (void *)&f}

const O2nNvnEntry o2n_nvn_state_entries[] = {
    E(nvnBlendStateSetDefaults),
    E(nvnBlendStateSetBlendTarget),
    E(nvnBlendStateGetBlendTarget),
    E(nvnBlendStateSetBlendFunc),
    E(nvnBlendStateGetBlendFunc),
    E(nvnBlendStateSetBlendEquation),
    E(nvnBlendStateGetBlendEquation),
    E(nvnBlendStateSetAdvancedMode),
    E(nvnBlendStateGetAdvancedMode),
    E(nvnBlendStateSetAdvancedOverlap),
    E(nvnBlendStateGetAdvancedOverlap),
    E(nvnBlendStateSetAdvancedPremultipliedSrc),
    E(nvnBlendStateGetAdvancedPremultipliedSrc),
    E(nvnBlendStateSetAdvancedNormalizedDst),
    E(nvnBlendStateGetAdvancedNormalizedDst),
    E(nvnColorStateSetDefaults),
    E(nvnColorStateSetBlendEnable),
    E(nvnColorStateGetBlendEnable),
    E(nvnColorStateSetLogicOp),
    E(nvnColorStateGetLogicOp),
    E(nvnColorStateSetAlphaTest),
    E(nvnColorStateGetAlphaTest),
    E(nvnChannelMaskStateSetDefaults),
    E(nvnChannelMaskStateSetChannelMask),
    E(nvnChannelMaskStateGetChannelMask),
    E(nvnDepthStencilStateSetDefaults),
    E(nvnDepthStencilStateSetDepthTestEnable),
    E(nvnDepthStencilStateGetDepthTestEnable),
    E(nvnDepthStencilStateSetDepthWriteEnable),
    E(nvnDepthStencilStateGetDepthWriteEnable),
    E(nvnDepthStencilStateSetDepthFunc),
    E(nvnDepthStencilStateGetDepthFunc),
    E(nvnDepthStencilStateSetStencilTestEnable),
    E(nvnDepthStencilStateGetStencilTestEnable),
    E(nvnDepthStencilStateSetStencilFunc),
    E(nvnDepthStencilStateGetStencilFunc),
    E(nvnDepthStencilStateSetStencilOp),
    E(nvnDepthStencilStateGetStencilOp),
    E(nvnMultisampleStateSetDefaults),
    E(nvnMultisampleStateSetMultisampleEnable),
    E(nvnMultisampleStateGetMultisampleEnable),
    E(nvnMultisampleStateSetSamples),
    E(nvnMultisampleStateGetSamples),
    E(nvnMultisampleStateSetAlphaToCoverageEnable),
    E(nvnMultisampleStateGetAlphaToCoverageEnable),
    E(nvnMultisampleStateSetAlphaToCoverageDither),
    E(nvnMultisampleStateGetAlphaToCoverageDither),
    E(nvnMultisampleStateSetRasterSamples),
    E(nvnMultisampleStateGetRasterSamples),
    E(nvnMultisampleStateSetCoverageModulationMode),
    E(nvnMultisampleStateGetCoverageModulationMode),
    E(nvnMultisampleStateSetCoverageToColorEnable),
    E(nvnMultisampleStateGetCoverageToColorEnable),
    E(nvnMultisampleStateSetCoverageToColorOutput),
    E(nvnMultisampleStateGetCoverageToColorOutput),
    E(nvnMultisampleStateSetSampleLocationsEnable),
    E(nvnMultisampleStateGetSampleLocationsEnable),
    E(nvnMultisampleStateSetSampleLocationsGridEnable),
    E(nvnMultisampleStateGetSampleLocationsGridEnable),
    E(nvnMultisampleStateSetCoverageTruncationEnable),
    E(nvnMultisampleStateGetCoverageTruncationEnable),
    E(nvnMultisampleStateSetSampleLocations),
    E(nvnMultisampleStateGetSampleLocationsGrid),
    E(nvnPolygonStateSetDefaults),
    E(nvnPolygonStateSetCullFace),
    E(nvnPolygonStateGetCullFace),
    E(nvnPolygonStateSetFrontFace),
    E(nvnPolygonStateGetFrontFace),
    E(nvnPolygonStateSetPolygonMode),
    E(nvnPolygonStateGetPolygonMode),
    E(nvnPolygonStateSetPolygonOffsetEnables),
    E(nvnPolygonStateGetPolygonOffsetEnables),
    E(nvnVertexAttribStateSetDefaults),
    E(nvnVertexAttribStateSetFormat),
    E(nvnVertexAttribStateGetFormat),
    E(nvnVertexAttribStateSetStreamIndex),
    E(nvnVertexAttribStateGetStreamIndex),
    E(nvnVertexStreamStateSetDefaults),
    E(nvnVertexStreamStateSetStride),
    E(nvnVertexStreamStateGetStride),
    E(nvnVertexStreamStateSetDivisor),
    E(nvnVertexStreamStateGetDivisor),
    E(nvnDeviceBuilderGetFlags),
    E(nvnDeviceGetFlags),
    E(nvnDeviceGetWindowOriginMode),
    E(nvnDeviceGetDepthMode),
    E(nvnMemoryPoolBuilderGetDevice),
    E(nvnMemoryPoolBuilderGetFlags),
    E(nvnMemoryPoolBuilderGetMemory),
    E(nvnMemoryPoolBuilderGetSize),
    E(nvnMemoryPoolGetSize),
    E(nvnBufferBuilderGetDevice),
    E(nvnBufferBuilderGetMemoryPool),
    E(nvnBufferBuilderGetMemoryOffset),
    E(nvnBufferBuilderGetSize),
    E(nvnBufferGetMemoryOffset),
    E(nvnBufferGetDebugID),
    E(nvnTextureBuilderGetDevice),
    E(nvnTextureBuilderGetFlags),
    E(nvnTextureBuilderGetTarget),
    E(nvnTextureBuilderGetFormat),
    E(nvnTextureBuilderGetDepth),
    E(nvnTextureBuilderGetLevels),
    E(nvnTextureBuilderGetSamples),
    E(nvnTextureBuilderGetMemoryPool),
    E(nvnTextureBuilderGetMemoryOffset),
    E(nvnTextureBuilderGetStride),
    E(nvnTextureBuilderSetSwizzle),
    E(nvnTextureBuilderGetSwizzle),
    E(nvnTextureBuilderSetDepthStencilMode),
    E(nvnTextureBuilderGetDepthStencilMode),
    E(nvnTextureBuilderSetPackagedTextureData),
    E(nvnTextureBuilderGetPackagedTextureData),
    E(nvnTextureBuilderGetPackagedTextureLayout),
    E(nvnTextureBuilderSetGLTextureName),
    E(nvnTextureBuilderGetGLTextureName),
    E(nvnTextureBuilderGetStorageClass),
    E(nvnTextureBuilderGetRawStorageClass),
    E(nvnTextureBuilderGetZCullStorageSize),
    E(nvnTextureBuilderGetSparseTileLayout),
    E(nvnTextureGetStorageClass),
    E(nvnTextureGetRawStorageClass),
    E(nvnTextureGetZCullStorageSize),
    E(nvnTextureGetSparseTileLayout),
    E(nvnTextureGetDepth),
    E(nvnTextureGetLevels),
    E(nvnTextureGetSamples),
    E(nvnTextureGetMemoryPool),
    E(nvnTextureGetMemoryOffset),
    E(nvnTextureGetStride),
    E(nvnTextureGetSwizzle),
    E(nvnTextureGetDepthStencilMode),
    E(nvnTextureGetTextureAddress),
    E(nvnTextureGetDebugID),
    E(nvnTextureCompare),
    E(nvnTextureViewGetLevels),
    E(nvnTextureViewGetLayers),
    E(nvnTextureViewGetFormat),
    E(nvnTextureViewGetTarget),
    E(nvnTextureViewGetSwizzle),
    E(nvnTextureViewGetDepthStencilMode),
    E(nvnTextureViewCompare),
    E(nvnSamplerBuilderGetDevice),
    E(nvnSamplerBuilderSetDefaults),
    E(nvnSamplerBuilderGetMinMagFilter),
    E(nvnSamplerBuilderGetWrapMode),
    E(nvnSamplerBuilderGetLodClamp),
    E(nvnSamplerBuilderGetLodBias),
    E(nvnSamplerBuilderGetCompare),
    E(nvnSamplerBuilderGetBorderColor),
    E(nvnSamplerBuilderGetBorderColori),
    E(nvnSamplerBuilderGetBorderColorui),
    E(nvnSamplerBuilderSetBorderColori),
    E(nvnSamplerBuilderSetBorderColorui),
    E(nvnSamplerBuilderGetMaxAnisotropy),
    E(nvnSamplerBuilderGetReductionFilter),
    E(nvnSamplerBuilderSetLodSnap),
    E(nvnSamplerBuilderGetLodSnap),
    E(nvnSamplerGetMinMagFilter),
    E(nvnSamplerGetWrapMode),
    E(nvnSamplerGetLodClamp),
    E(nvnSamplerGetLodBias),
    E(nvnSamplerGetCompare),
    E(nvnSamplerGetBorderColor),
    E(nvnSamplerGetBorderColori),
    E(nvnSamplerGetBorderColorui),
    E(nvnSamplerGetMaxAnisotropy),
    E(nvnSamplerGetReductionFilter),
    E(nvnSamplerGetDebugID),
    E(nvnSamplerCompare),
    E(nvnQueueBuilderGetDevice),
    E(nvnQueueBuilderGetFlags),
    E(nvnQueueBuilderGetCommandMemorySize),
    E(nvnQueueBuilderGetComputeMemorySize),
    E(nvnQueueBuilderGetControlMemorySize),
    E(nvnQueueBuilderGetCommandFlushThreshold),
    E(nvnQueueBuilderGetPrimaryQueue),
    E(nvnQueueBuilderGetQueueMemorySize),
    E(nvnQueueBuilderSetQueueMemory),
    E(nvnQueueBuilderGetMemory),
    E(nvnQueueBuilderGetMemorySize),
    E(nvnQueueBuilderSetQueuePriority),
    E(nvnQueueBuilderGetQueuePriority),
    E(nvnQueueBuilderSetRayTracingMemorySize),
    E(nvnQueueBuilderGetRayTracingMemorySize),
    E(nvnWindowBuilderGetDevice),
    E(nvnWindowBuilderGetNativeWindow),
    E(nvnWindowBuilderGetPresentInterval),
    E(nvnWindowBuilderGetNumTextures),
    E(nvnWindowBuilderGetTexture),
    E(nvnWindowBuilderSetNumActiveTextures),
    E(nvnWindowBuilderGetNumActiveTextures),
    E(nvnWindowBuilderSetColorSpace),
    E(nvnWindowBuilderGetColorSpace),
    E(nvnWindowGetNativeWindow),
    E(nvnWindowGetCrop),
    E(nvnWindowGetNumTextures),
    E(nvnWindowGetNumActiveTextures),
    E(nvnEventBuilderSetDefaults),
    E(nvnEventBuilderSetStorage),
    E(nvnEventBuilderGetMemoryPool),
    E(nvnEventBuilderGetMemoryOffset),
    E(nvnEventGetMemoryPool),
    E(nvnEventGetMemoryOffset),
};

const size_t o2n_nvn_state_count = sizeof(o2n_nvn_state_entries) / sizeof(o2n_nvn_state_entries[0]);

static bool name_eq(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

void *o2n_nvn_state_lookup(const char *name)
{
    if (!name) {
        return NULL;
    }
    for (size_t i = 0; i < o2n_nvn_state_count; i++) {
        if (name_eq(o2n_nvn_state_entries[i].name, name)) {
            return o2n_nvn_state_entries[i].fn;
        }
    }
    return NULL;
}
