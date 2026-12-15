/*
 * GPU cost of the commands a game's draws are made of, measured once in the
 * NVN boot self-test on the runtime's deko3d device (service thread):
 *
 *  - batches of BENCH_DRAWS draws into a small offscreen target, each batch
 *    with one kind of command before every draw (index buffer bind, uniform
 *    buffer bind, push constants, texture bind, shader bind, vertex layout
 *    bind, rasterizer, colour and depth state), draws of 402 vertices (about
 *    a gameplay draw) with and without a uniform buffer bind, and the
 *    runtime's usual sequence for an indexed draw, and a pixel shader
 *    switch before every draw;
 *  - single draws of BENCH_VERTS vertices: zero-area triangles (culled),
 *    two-pixel triangles, the same indexed; a vertex shader of 1 input and
 *    no outputs (a shadow map's), with 1 or 3 attributes enabled; 3 inputs
 *    from 176-byte vertices with 3 or 11 attributes enabled (does the GPU
 *    fetch attributes the shader does not read?); 11 inputs and 1 or 8
 *    outputs (about a G-buffer shader's interface), and 8 outputs of which
 *    the pixel shader reads 1;
 *  - the same 1-input draw through a pass-through geometry shader as the
 *    offline translator writes it, to 1 viewport and to 4 (a shadow map's
 *    cascades; each the whole target, scissored to a quarter), and to 4
 *    and to 1 with the viewport mask written by the vertex shader and no
 *    geometry shader; after the timing, the pixels drawn in each quarter
 *    show whether both 4-viewport ways reached all 4 viewports;
 *  - with gpu_passthrough_test (a profile key, default off): the same draws
 *    through a hardware pass-through geometry shader (uam's "#pragma
 *    o2n_gs_passthrough"), to 1 viewport, with 1 input and with 3 inputs
 *    and 2 outputs (the GPU forwards them), and one that drops the triangles
 *    of the left half (viewport mask 0): as built, and with the shader's
 *    attribute skip mask written by hand, all 0 and with the bit of the
 *    viewport mask's word; after the timing, the pictures are compared with
 *    the same draws without a geometry shader;
 *  - what shared vertices change: the same number of triangles in strip
 *    order (each shares two vertices with the one before: about one vertex
 *    shader run a triangle, as in a game's meshes), with their own vertices
 *    and with shared ones, plain and through the geometry shader to 1
 *    viewport (log_shared);
 *  - a shadow map's 4 cascades as the 4 layers of a depth texture, depth
 *    test and write on: through a geometry shader that sends each viewport's
 *    copy to its own layer (what a translated pass-through shader does), and
 *    as 4 plain draws with no geometry stage, each with one viewport's
 *    scissor and its layer set in GPU register 0x573, the layer register
 *    (log_layers), and with the viewport mask and layer 0 written by the
 *    vertex shader, the layer made relative to the viewport by GPU
 *    register 0x47c set by hand; after the timing, each layer is read back
 *    to show where every draw landed, also next to a near triangle in
 *    another layer (does Zcull keep the layers apart?) and after the
 *    register is put back (layer_probe). These probes alone (layers_only,
 *    no timing) also run in a boot without Diagnostics when the game folds
 *    geometry shader draws (gpu_gs_fold), since the fold waits for them.
 *
 *  - a clustered lighting shader's light loop reading its index list and the
 *    lights' data as texel buffers, and as 2D rows of 16384 texels of a
 *    pitch-linear image over the same memory (fetch_bench).
 *
 * Each batch runs between full barriers and two GPU timestamps, twice; the
 * second run counts. The cost of a draw is the batch's time less the empty
 * batch's, divided by the draws. One log line per batch, with the raw
 * ticks, and for the single draws the vertex shader runs and the primitives
 * that reached the clipper (the GPU's counters, read around the first run).
 * Ticks are converted at 614.4 a microsecond, the rate the frame
 * pacing report measures against the CPU clock. The GPU clock is whatever
 * the system set at boot, so compare batches with each other.
 *
 * The batches run in groups, safest first, and each group's lines are
 * logged before the next group starts: deko3d's own commands into the
 * colour target, then the depth layers through the geometry shader, then
 * the batches that write the layer register by hand, then the one that
 * writes register 0x47c by hand. A group whose GPU work does not finish
 * ends the bench with a line that names the batch.
 */
#include <switch.h>

#include <deko3d.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "nvn_priv.h"
#include "o2n/log.h"

#include "benchconst_fsh_dksh.h"
#include "benchfastcull_gsh_dksh.h"
#include "benchfastgs_gsh_dksh.h"
#include "benchfetchbuf_csh_dksh.h"
#include "benchfetchrow_csh_dksh.h"
#include "benchfat1_vsh_dksh.h"
#include "benchfat8_fsh_dksh.h"
#include "benchfat8_vsh_dksh.h"
#include "benchgs1_gsh_dksh.h"
#include "benchgs4_gsh_dksh.h"
#include "benchgsl4_gsh_dksh.h"
#include "benchmask1_vsh_dksh.h"
#include "benchmask4_vsh_dksh.h"
#include "benchmasklayer4_vsh_dksh.h"
#include "benchpos_vsh_dksh.h"
#include "selftest_fsh_dksh.h"
#include "selftest_vsh_dksh.h"

#define BENCH_DRAWS 1000u
#define BENCH_VERTS 30000u /* a multiple of 3 */
#define BENCH_TRIS (BENCH_VERTS / 3u)
#define BENCH_GAME_VERTS 402u
#define BENCH_CMD_SIZE (1u << 20)
#define BENCH_RT 64u
#define BENCH_WAIT_NS 2000000000ll
/* The depth target's layers, one a viewport. A layer batch's viewport i is
   scissored to band i: BAND columns, the whole height. Columns, not
   quarters: where a band lands does not depend on the device's origin, so
   a readback tells which draw drew it. */
#define BENCH_LAYERS 4u
#define BAND (BENCH_RT / BENCH_LAYERS)
/* The strip triangles: STRIPS rows of STRIP_CELLS two-pixel squares, each
   square two triangles. A row has its own STRIP_VERTS vertices. */
#define STRIP_CELLS 25u
#define STRIP_VERTS (2u * STRIP_CELLS + 2u)
#define STRIPS (BENCH_VERTS / (6u * STRIP_CELLS))
_Static_assert(STRIPS * STRIP_CELLS * 6u == BENCH_VERTS, "whole strips");
_Static_assert(STRIP_CELLS <= BENCH_RT / 2u - 1u, "a strip fits the target");

typedef struct {
    float pos[4], colour[4], tex[4];
} Vertex;
typedef struct {
    float a[11][4];
} FatVertex;

/* Data block. Vertex arrays start at whole vertices (firstVertex = offset /
   stride). */
#define BENCH_UBO_A 0x0u
#define BENCH_UBO_B 0x100u
#define BENCH_IDX16 0x200u
#define BENCH_TRI (24u * sizeof(Vertex))
#define BENCH_COVER (40u * sizeof(Vertex)) /* one nearer triangle over the whole target */
#define BENCH_DEGEN (100u * sizeof(Vertex))
#define BENCH_SPREAD ((200u + BENCH_VERTS) * sizeof(Vertex))
#define BENCH_IDX32 0x2c2000u
#define BENCH_FAT (0x300000u / sizeof(FatVertex) * sizeof(FatVertex) + sizeof(FatVertex))
#define BENCH_STRIP (0x810000u / sizeof(Vertex) * sizeof(Vertex) + sizeof(Vertex))
#define BENCH_GRID (0x980000u / sizeof(Vertex) * sizeof(Vertex) + sizeof(Vertex))
#define BENCH_GRID_IDX 0xa00000u
/* The depth target's layers read back, twice: cleared, and after a layer
   probe's draws. 4 bytes a pixel. */
#define BENCH_LAYER_BYTES (BENCH_RT * BENCH_RT * 4u)
#define BENCH_SHOT 0xa40000u
#define BENCH_SHOT_SIZE (BENCH_LAYERS * BENCH_LAYER_BYTES)
#define BENCH_DATA_SIZE 0xb00000u
#define BENCH_PROBE (BENCH_DATA_SIZE - BENCH_RT * BENCH_RT * 4u) /* the target read back */
_Static_assert(BENCH_TRI >= BENCH_IDX16 + 6 && BENCH_TRI + 3 * sizeof(Vertex) <= BENCH_COVER &&
                   BENCH_COVER + 3 * sizeof(Vertex) <= BENCH_DEGEN &&
                   BENCH_DEGEN + BENCH_VERTS * sizeof(Vertex) <= BENCH_SPREAD &&
                   BENCH_SPREAD + BENCH_VERTS * sizeof(Vertex) <= BENCH_IDX32 &&
                   BENCH_IDX32 + BENCH_VERTS * 4u <= BENCH_FAT &&
                   BENCH_FAT + BENCH_VERTS * sizeof(FatVertex) <= BENCH_STRIP &&
                   BENCH_STRIP + BENCH_VERTS * sizeof(Vertex) <= BENCH_GRID &&
                   BENCH_GRID + STRIPS * STRIP_VERTS * sizeof(Vertex) <= BENCH_GRID_IDX &&
                   BENCH_GRID_IDX + BENCH_VERTS * 4u <= BENCH_SHOT &&
                   BENCH_SHOT + 2u * BENCH_SHOT_SIZE <= BENCH_PROBE,
               "bench data layout");

/* GPU register 0x573, the layer register (NVIDIA's SET_RT_LAYER). deko3d
   sets it to RT_LAYER_FROM_SHADERS for every queue: the shaders' layer
   output picks the layer of a layered target. With bit 16 clear, bits 0..15
   are the layer, whatever the shaders write. */
#define M_RT_LAYER 0x573u
#define RT_LAYER_FROM_SHADERS 0x10000u
/* GPU register 0x47c (NVIDIA's SET_OFFSET_RENDER_TARGET_INDEX): 1 adds the
   viewport index to the layer. deko3d writes it from a geometry shader's
   header when it binds one, and 0 when a bind leaves the stage empty. */
#define M_LAYER_BY_VIEWPORT 0x47cu
/* GPU registers 0x490 to 0x497 (NVIDIA's
   SET_POST_VTG_SHADER_ATTRIBUTE_SKIP_MASK): a pass-through geometry
   shader's attribute skip mask, one bit per attribute word (address / 4).
   deko3d writes it from the shader's header when it binds one. The viewport
   mask is attribute word 232 (address 0x3a0). */
#define M_SKIP_MASK 0x490u
#define VIEWPORT_MASK_WORD 232u
/* third_party/deko3d (o2n-deko3d-zcull.patch): one 3D engine method. */
void o2nCmdBufSetMethod3D(DkCmdBuf obj, uint32_t method, uint32_t value);

enum {
    B_EMPTY,
    B_DRAW,
    B_DRAW_IDX,
    B_UBO,
    B_PUSH,
    B_TEX,
    B_SHADERS,
    B_PS_SWITCH,
    B_VTX,
    B_STATE,
    B_DRAW_402,
    B_UBO_402,
    B_GAME_402,
    B_VERTS_CULLED, /* the first single-draw batch */
    B_VERTS,
    B_VERTS_INDEXED,
    B_VERTS_POS1,
    B_VERTS_POS3,
    B_VERTS_STRIDE,
    B_VERTS_EN11,
    B_VERTS_FAT1,
    B_VERTS_FAT8,
    B_VERTS_FAT8_R1,
    B_VERTS_GS1,
    B_VERTS_GS4,
    B_VERTS_MASK4,
    B_VERTS_MASK1,
    B_STRIP_POS1,
    B_STRIP_GS1,
    B_GRID_POS1,
    B_GRID_GS1,
    B_LAYER_PLAIN, /* the first batch into the depth layers */
    B_LAYER_GS4,
    B_LAYER_GRID_GS4,
    B_LAYER_REG4, /* the first batch that writes the layer register */
    B_LAYER_GRID_REG4,
    B_LAYER_MASK4, /* the first batch that writes register 0x47c */
    B_VERTS_FAST,  /* the first gpu_passthrough_test batch */
    B_VERTS_FAST_ATTR,
    B_VERTS_FAST_CULL,
    B_VERTS_FAST_CULL_SKIP0,
    B_VERTS_FAST_CULL_SKIPVM,
    B_COUNT
};

/* The timestamps block: two reports a batch at t * 32, from BENCH_CTR the
   counters of a single draw (four reports a batch), from BENCH_ZC the
   Zcull counters around a layer probe's draws (two reports a probe). */
#define BENCH_TS_SIZE 0x2000u
#define BENCH_CTR 0x1000u
#define BENCH_ZC 0x1c00u
_Static_assert(B_COUNT * 32u <= BENCH_CTR && BENCH_CTR + B_COUNT * 64u <= BENCH_ZC &&
                   BENCH_ZC + 8u * 32u <= BENCH_TS_SIZE,
               "timestamps and counters fit their block");

enum {
    SH_VSH,
    SH_FSH,
    SH_FAT1_VSH,
    SH_FAT8_VSH,
    SH_FAT8_FSH,
    SH_POS_VSH,
    SH_CONST_FSH,
    SH_GS1_GSH,
    SH_GS4_GSH,
    SH_GSL4_GSH,
    SH_MASK4_VSH,
    SH_FAST_GSH,
    SH_FASTCULL_GSH,
    SH_MASK1_VSH,
    SH_MASKL4_VSH,
    SH_COUNT
};
enum { L_THIN3, L_THIN1, L_FAT3, L_FAT11 }; /* vertex layouts: attributes, stride */
/* Where a batch's vertices start. V_STRIP: the strip triangles with a
   vertex of their own for every corner; V_GRID: the same triangles' shared
   vertices, drawn with their index list. */
enum { V_TRI, V_DEGEN, V_SPREAD, V_FAT, V_STRIP, V_GRID };
/* A pass-through geometry shader's skip mask by hand: all 0, or the bit of
   the viewport mask's word alone. */
enum { SKIP_AS_BUILT, SKIP_ZERO, SKIP_VIEWPORT_MASK };

typedef struct {
    const char *name;
    uint8_t vs, fs, layout, verts;
    uint8_t gs;     /* geometry shader + 1, 0 none */
    uint8_t vp4;    /* 4 viewports: the whole target, scissored to a quarter (a band) each */
    uint8_t layers; /* into the 4-layer depth target, depth test and write on */
    uint8_t reg4;   /* 4 draws, each with one viewport's scissor and its layer in
                       the layer register */
    uint8_t vprel;  /* the layer relative to the viewport by register 0x47c, set
                       after the shader bind and put back after the draw */
    uint8_t skip;   /* SKIP_*: the skip mask (registers 0x490 to 0x497) written
                       after the shader bind, and all 0 after the draw */
} Batch;

static const Batch k_batch[B_COUNT] = {
    [B_EMPTY] = {"empty batch", SH_VSH, SH_FSH, L_THIN3, V_TRI},
    [B_DRAW] = {"3-vertex draw", SH_VSH, SH_FSH, L_THIN3, V_TRI},
    [B_DRAW_IDX] = {"index buffer bind + indexed 3-vertex draw", SH_VSH, SH_FSH, L_THIN3, V_TRI},
    [B_UBO] = {"uniform buffer bind + 3-vertex draw", SH_VSH, SH_FSH, L_THIN3, V_TRI},
    [B_PUSH] = {"push constants + 3-vertex draw", SH_VSH, SH_FSH, L_THIN3, V_TRI},
    [B_TEX] = {"texture bind + 3-vertex draw", SH_VSH, SH_FSH, L_THIN3, V_TRI},
    [B_SHADERS] = {"shader bind + 3-vertex draw", SH_VSH, SH_FSH, L_THIN3, V_TRI},
    [B_PS_SWITCH] = {"other pixel shader + 3-vertex draw", SH_VSH, SH_FSH, L_THIN3, V_TRI},
    [B_VTX] = {"vertex buffer and layout bind + 3-vertex draw", SH_VSH, SH_FSH, L_THIN3, V_TRI},
    [B_STATE] = {"rasterizer, colour and depth state bind + 3-vertex draw", SH_VSH, SH_FSH,
                 L_THIN3, V_TRI},
    [B_DRAW_402] = {"402-vertex draw", SH_VSH, SH_FSH, L_THIN3, V_SPREAD},
    [B_UBO_402] = {"uniform buffer bind + 402-vertex draw", SH_VSH, SH_FSH, L_THIN3, V_SPREAD},
    [B_GAME_402] = {"index buffer bind + uniform buffer bind + push constants + indexed "
                    "402-vertex draw",
                    SH_VSH, SH_FSH, L_THIN3, V_SPREAD},
    [B_VERTS_CULLED] = {"zero-area triangles, 3 inputs", SH_VSH, SH_FSH, L_THIN3, V_DEGEN},
    [B_VERTS] = {"two-pixel triangles, 3 inputs, 2 outputs", SH_VSH, SH_FSH, L_THIN3, V_SPREAD},
    [B_VERTS_INDEXED] = {"indexed two-pixel triangles, 3 inputs, 2 outputs", SH_VSH, SH_FSH,
                         L_THIN3, V_SPREAD},
    [B_VERTS_POS1] = {"two-pixel triangles, 1 input, no outputs", SH_POS_VSH, SH_CONST_FSH,
                      L_THIN1, V_SPREAD},
    [B_VERTS_POS3] = {"two-pixel triangles, 1 input, no outputs, 3 attributes enabled",
                      SH_POS_VSH, SH_CONST_FSH, L_THIN3, V_SPREAD},
    [B_VERTS_STRIDE] = {"two-pixel triangles, 3 inputs of 176-byte vertices, 2 outputs", SH_VSH,
                        SH_FSH, L_FAT3, V_FAT},
    [B_VERTS_EN11] = {"two-pixel triangles, 3 inputs of 176-byte vertices, 11 attributes "
                      "enabled",
                      SH_VSH, SH_FSH, L_FAT11, V_FAT},
    [B_VERTS_FAT1] = {"two-pixel triangles, 11 inputs, 1 output", SH_FAT1_VSH, SH_FSH, L_FAT11,
                      V_FAT},
    [B_VERTS_FAT8] = {"two-pixel triangles, 11 inputs, 8 outputs", SH_FAT8_VSH, SH_FAT8_FSH,
                      L_FAT11, V_FAT},
    [B_VERTS_FAT8_R1] = {"two-pixel triangles, 11 inputs, 8 outputs, 1 read", SH_FAT8_VSH,
                         SH_FSH, L_FAT11, V_FAT},
    [B_VERTS_GS1] = {"two-pixel triangles, 1 input, pass-through geometry shader, 1 viewport",
                     SH_POS_VSH, SH_CONST_FSH, L_THIN1, V_SPREAD, SH_GS1_GSH + 1, 0},
    [B_VERTS_GS4] = {"two-pixel triangles, 1 input, pass-through geometry shader, 4 viewports",
                     SH_POS_VSH, SH_CONST_FSH, L_THIN1, V_SPREAD, SH_GS4_GSH + 1, 1},
    [B_VERTS_MASK4] = {"two-pixel triangles, 1 input, viewport mask from the vertex shader, "
                       "4 viewports",
                       SH_MASK4_VSH, SH_CONST_FSH, L_THIN1, V_SPREAD, 0, 1},
    [B_VERTS_FAST] = {"two-pixel triangles, 1 input, hardware pass-through geometry shader, "
                      "1 viewport",
                      SH_POS_VSH, SH_CONST_FSH, L_THIN1, V_SPREAD, SH_FAST_GSH + 1, 0},
    [B_VERTS_FAST_ATTR] = {"two-pixel triangles, 3 inputs, 2 outputs, hardware pass-through "
                           "geometry shader, 1 viewport",
                           SH_VSH, SH_FSH, L_THIN3, V_SPREAD, SH_FAST_GSH + 1, 0},
    [B_VERTS_FAST_CULL] = {"two-pixel triangles, 1 input, hardware pass-through geometry "
                           "shader dropping the left half",
                           SH_POS_VSH, SH_CONST_FSH, L_THIN1, V_SPREAD, SH_FASTCULL_GSH + 1, 0},
    [B_VERTS_FAST_CULL_SKIP0] = {"two-pixel triangles, 1 input, hardware pass-through geometry "
                                 "shader dropping the left half, skip mask 0 by hand",
                                 SH_POS_VSH, SH_CONST_FSH, L_THIN1, V_SPREAD,
                                 SH_FASTCULL_GSH + 1, .skip = SKIP_ZERO},
    /* The skip bit of the viewport mask's word. The names stay short: a
       timing line with one is a single log line. */
    [B_VERTS_FAST_CULL_SKIPVM] = {"two-pixel triangles, 1 input, hardware pass-through "
                                  "geometry shader dropping the left half, skip bit by hand",
                                  SH_POS_VSH, SH_CONST_FSH, L_THIN1, V_SPREAD,
                                  SH_FASTCULL_GSH + 1, .skip = SKIP_VIEWPORT_MASK},
    [B_VERTS_MASK1] = {"two-pixel triangles, 1 input, viewport mask from the vertex shader, "
                       "1 viewport",
                       SH_MASK1_VSH, SH_CONST_FSH, L_THIN1, V_SPREAD, 0, 0},
    [B_STRIP_POS1] = {"strip triangles, own vertices, 1 input, no outputs", SH_POS_VSH,
                      SH_CONST_FSH, L_THIN1, V_STRIP},
    [B_STRIP_GS1] = {"strip triangles, own vertices, pass-through geometry shader, 1 viewport",
                     SH_POS_VSH, SH_CONST_FSH, L_THIN1, V_STRIP, SH_GS1_GSH + 1, 0},
    [B_GRID_POS1] = {"strip triangles, shared vertices, 1 input, no outputs", SH_POS_VSH,
                     SH_CONST_FSH, L_THIN1, V_GRID},
    [B_GRID_GS1] = {"strip triangles, shared vertices, pass-through geometry shader, 1 viewport",
                    SH_POS_VSH, SH_CONST_FSH, L_THIN1, V_GRID, SH_GS1_GSH + 1, 0},
    [B_LAYER_PLAIN] = {"depth layers, two-pixel triangles, plain draw into layer 0", SH_POS_VSH,
                       SH_CONST_FSH, L_THIN1, V_SPREAD, 0, 0, 1, 0},
    [B_LAYER_GS4] = {"depth layers, two-pixel triangles, geometry shader to 4 viewports and "
                     "layers",
                     SH_POS_VSH, SH_CONST_FSH, L_THIN1, V_SPREAD, SH_GSL4_GSH + 1, 1, 1, 0},
    [B_LAYER_GRID_GS4] = {"depth layers, strip triangles, shared vertices, geometry shader to 4 "
                          "viewports and layers",
                          SH_POS_VSH, SH_CONST_FSH, L_THIN1, V_GRID, SH_GSL4_GSH + 1, 1, 1, 0},
    [B_LAYER_REG4] = {"depth layers, two-pixel triangles, 4 plain draws, layer by register",
                      SH_POS_VSH, SH_CONST_FSH, L_THIN1, V_SPREAD, 0, 0, 1, 1},
    [B_LAYER_GRID_REG4] = {"depth layers, strip triangles, shared vertices, 4 plain draws, layer "
                           "by register",
                           SH_POS_VSH, SH_CONST_FSH, L_THIN1, V_GRID, 0, 0, 1, 1},
    [B_LAYER_MASK4] = {"depth layers, two-pixel triangles, viewport mask and layer from the "
                       "vertex shader, layer by viewport set by hand",
                       SH_MASKL4_VSH, SH_CONST_FSH, L_THIN1, V_SPREAD, 0, 1, 1, 0, 1},
};

/* gpu_passthrough_test (boot): the B_VERTS_FAST batches run. */
static bool g_pt_test;

void o2n_nvn_set_passthrough_test(bool on)
{
    g_pt_test = on;
}

bool o2n_nvn_passthrough_test(void)
{
    return g_pt_test;
}

/* Whether a DKSH module's program is a hardware pass-through geometry
   shader: header word 0 bit 24 at its entry point (control section first,
   code after it; the program header's entry point at +4). */
static bool fast_gs_module(const uint8_t *d, uint32_t size)
{
    uint32_t h[6], entry, w0;
    if (size < sizeof(h)) {
        return false;
    }
    memcpy(h, d, sizeof(h));
    if ((uint64_t)h[4] + 8 > h[2] || h[2] > size) {
        return false;
    }
    memcpy(&entry, d + h[4] + 4, sizeof(entry));
    if ((uint64_t)h[2] + entry + 4 > size) {
        return false;
    }
    memcpy(&w0, d + h[2] + entry, sizeof(w0));
    return (w0 >> 24) & 1;
}

/* Whether a DKSH geometry module's own attribute skip mask has a bit set
   (its program header: +25 the module has a mask, +28 its 8 words). */
static bool skip_mask_bits(const uint8_t *d, uint32_t size)
{
    uint32_t h[6], w[8], any = 0;
    if (size < sizeof(h)) {
        return false;
    }
    memcpy(h, d, sizeof(h));
    if ((uint64_t)h[4] + 28 + sizeof(w) > h[2] || h[2] > size || !d[h[4] + 25]) {
        return false;
    }
    memcpy(w, d + h[4] + 28, sizeof(w));
    for (unsigned i = 0; i < 8; i++) {
        any |= w[i];
    }
    return any != 0;
}


typedef struct {
    DkMemBlock code, data, ts, img, zimg, cmd;
    DkQueue q;
    DkCmdBuf cb;
} Res;

typedef struct {
    DkCmdBuf cb;
    DkGpuAddr data, ts;
    DkImageView *view;
    DkImageView *zview; /* the depth target: all its layers */
    const DkShader *sh[SH_COUNT];
    DkVtxAttribState thin_attr[3], fat_attr[11];
    DkVtxBufferState thin_buf, fat_buf;
    DkRasterizerState rs;
    DkColorState cs;
    DkColorWriteState cws;
    DkDepthStencilState ds;
    DkDepthStencilState zds; /* for the depth target: test and write on */
} Bench;

static const DkViewport k_vp = {0.0f, 0.0f, (float)BENCH_RT, (float)BENCH_RT, 0.0f, 1.0f};
static const DkScissor k_full = {0, 0, BENCH_RT, BENCH_RT};

static uint32_t up(uint32_t v, uint32_t a)
{
    return (v + a - 1) & ~(a - 1);
}

static void release(Res *r)
{
    if (r->q) {
        dkQueueDestroy(r->q);
    }
    if (r->cb) {
        dkCmdBufDestroy(r->cb);
    }
    DkMemBlock *mb[6] = {&r->cmd, &r->zimg, &r->img, &r->ts, &r->data, &r->code};
    for (unsigned i = 0; i < 6; i++) {
        if (*mb[i]) {
            dkMemBlockDestroy(*mb[i]);
        }
    }
}

static void set_vertex(Vertex *v, float x, float y)
{
    *v = (Vertex){{x, y, 0.5f, 1.0f}, {1.0f, 1.0f, 1.0f, 1.0f}, {0.0f, 0.0f, 0.0f, 0.0f}};
}

/* The batch's shaders (a stage of the mask without one is unbound). */
static void bench_shaders(const Bench *b, const Batch *k)
{
    const DkShader *sh[3] = {b->sh[k->vs], b->sh[k->fs], k->gs ? b->sh[k->gs - 1] : NULL};
    dkCmdBufBindShaders(b->cb, DkStageFlag_GraphicsMask, sh, k->gs ? 3 : 2);
}

/* The batch's vertex layout: attributes enabled and stride. */
static void bench_layout(const Bench *b, const Batch *k)
{
    bool fat = k->layout == L_FAT3 || k->layout == L_FAT11;
    uint32_t n = k->layout == L_THIN1 ? 1u : k->layout == L_FAT11 ? 11u : 3u;
    dkCmdBufBindVtxAttribState(b->cb, fat ? b->fat_attr : b->thin_attr, n);
    dkCmdBufBindVtxBufferState(b->cb, fat ? &b->fat_buf : &b->thin_buf, 1);
}

/* Scissor i of a 4-viewport batch. Each viewport is the whole target and
   its scissor a quarter of it (a band for the depth layers), so a triangle
   is drawn only by the viewport of its quarter (the others set it up and
   cut it away). */
static DkScissor bench_scissor(const Batch *k, uint32_t i)
{
    const uint32_t h = BENCH_RT / 2u;
    if (k->layers) {
        return (DkScissor){i * BAND, 0, BAND, BENCH_RT};
    }
    return (DkScissor){(i & 1u) * h, (i >> 1) * h, h, h};
}

/* The batch's target: the colour image, or the depth image's layers alone
   (a shadow map's pass has no colour target). */
static void bench_target(const Bench *b, const Batch *k)
{
    if (k->layers) {
        dkCmdBufBindRenderTargets(b->cb, NULL, 0, b->zview);
    } else {
        dkCmdBufBindRenderTarget(b->cb, b->view, NULL);
    }
}

/* Clears every layer of the bound depth target to the far plane. A clear
   keeps to scissor 0: that is the whole target first. The bench clears
   only while the layer register is as deko3d left it. */
static void bench_clear_layers(const Bench *b)
{
    dkCmdBufSetViewports(b->cb, 0, &k_vp, 1);
    dkCmdBufSetScissors(b->cb, 0, &k_full, 1);
    dkCmdBufBindDepthStencilState(b->cb, &b->zds);
    dkCmdBufClearDepthStencil(b->cb, true, 1.0f, 0, 0);
}

/* Writes a pass-through geometry shader's attribute skip mask: all 0, or
   the bit of the viewport mask's word alone. */
static void bench_skip_mask(DkCmdBuf cb, bool viewport_mask)
{
    for (uint32_t i = 0; i < 8; i++) {
        const bool bit = viewport_mask && i == VIEWPORT_MASK_WORD / 32u;
        o2nCmdBufSetMethod3D(cb, M_SKIP_MASK + i, bit ? 1u << (VIEWPORT_MASK_WORD % 32u) : 0u);
    }
}

/* Every state the batch's draws need but the target. */
static void bench_draw_state(const Bench *b, unsigned t)
{
    DkCmdBuf cb = b->cb;
    const Batch *k = &k_batch[t];
    if (k->vp4) {
        const DkViewport vps[4] = {k_vp, k_vp, k_vp, k_vp};
        DkScissor sc[4];
        for (uint32_t i = 0; i < 4; i++) {
            sc[i] = bench_scissor(k, i);
        }
        dkCmdBufSetViewports(cb, 0, vps, 4);
        dkCmdBufSetScissors(cb, 0, sc, 4);
    } else {
        dkCmdBufSetViewports(cb, 0, &k_vp, 1);
        dkCmdBufSetScissors(cb, 0, &k_full, 1);
    }
    dkCmdBufBindRasterizerState(cb, &b->rs);
    dkCmdBufBindColorState(cb, &b->cs);
    dkCmdBufBindColorWriteState(cb, &b->cws);
    dkCmdBufBindDepthStencilState(cb, k->layers ? &b->zds : &b->ds);
    dkCmdBufBindUniformBuffer(cb, DkStage_Vertex, 0, b->data + BENCH_UBO_A,
                              DK_UNIFORM_BUF_ALIGNMENT);
    dkCmdBufBindVtxBuffer(cb, 0, b->data, BENCH_DATA_SIZE);
    bench_layout(b, k);
    bench_shaders(b, k);
    if (k->vprel) {
        /* After the bind: a bind with no geometry shader writes 0 there. */
        o2nCmdBufSetMethod3D(cb, M_LAYER_BY_VIEWPORT, 1);
    }
    if (k->skip) {
        /* After the bind: it writes the shader's own mask there. */
        bench_skip_mask(cb, k->skip == SKIP_VIEWPORT_MASK);
    }
}

/* Binds the target and every state the batch's draws need. The depth
   target's layers are cleared first, as a game clears its shadow map
   before it draws into it. */
static void bench_state(const Bench *b, unsigned t)
{
    bench_target(b, &k_batch[t]);
    if (k_batch[t].layers) {
        bench_clear_layers(b);
    }
    bench_draw_state(b, t);
}

/* One draw of a single-draw batch's BENCH_VERTS vertices (the index buffer
   of V_GRID bound). */
static void bench_draw(const Bench *b, const Batch *k)
{
    if (k->verts == V_GRID) {
        dkCmdBufDrawIndexed(b->cb, DkPrimitive_Triangles, BENCH_VERTS, 1, 0,
                            (int32_t)(BENCH_GRID / sizeof(Vertex)), 0);
        return;
    }
    const uint32_t first = k->verts == V_DEGEN    ? BENCH_DEGEN / sizeof(Vertex)
                           : k->verts == V_SPREAD ? BENCH_SPREAD / sizeof(Vertex)
                           : k->verts == V_FAT    ? BENCH_FAT / sizeof(FatVertex)
                           : k->verts == V_STRIP  ? BENCH_STRIP / sizeof(Vertex)
                                                  : BENCH_TRI / sizeof(Vertex);
    dkCmdBufDraw(b->cb, DkPrimitive_Triangles, BENCH_VERTS, 1, first, 0);
}

/* What the runtime would send in place of a pass-through geometry shader to
   4 viewports with a viewport-relative layer: each viewport and its scissor
   as viewport 0 and scissor 0, its layer in the layer register, the draw;
   then the register as deko3d left it. */
static void bench_reg4(const Bench *b, const Batch *k)
{
    for (uint32_t i = 0; i < BENCH_LAYERS; i++) {
        const DkScissor sc = bench_scissor(k, i);
        dkCmdBufSetViewports(b->cb, 0, &k_vp, 1);
        dkCmdBufSetScissors(b->cb, 0, &sc, 1);
        o2nCmdBufSetMethod3D(b->cb, M_RT_LAYER, i);
        bench_draw(b, k);
    }
    o2nCmdBufSetMethod3D(b->cb, M_RT_LAYER, RT_LAYER_FROM_SHADERS);
}

static void bench_body(const Bench *b, unsigned t)
{
    DkCmdBuf cb = b->cb;
    const Batch *k = &k_batch[t];
    const uint32_t tri = BENCH_TRI / sizeof(Vertex), spread = BENCH_SPREAD / sizeof(Vertex);
    if (t == B_EMPTY) {
        return;
    }
    if (t == B_VERTS_INDEXED) {
        dkCmdBufBindIdxBuffer(cb, DkIdxFormat_Uint32, b->data + BENCH_IDX32);
        dkCmdBufDrawIndexed(cb, DkPrimitive_Triangles, BENCH_VERTS, 1, 0, (int32_t)spread, 0);
        return;
    }
    if (t >= B_VERTS_CULLED) {
        if (k->verts == V_GRID) {
            dkCmdBufBindIdxBuffer(cb, DkIdxFormat_Uint32, b->data + BENCH_GRID_IDX);
        }
        if (k->reg4) {
            bench_reg4(b, k);
        } else {
            bench_draw(b, k);
        }
        if (k->vprel) {
            o2nCmdBufSetMethod3D(cb, M_LAYER_BY_VIEWPORT, 0);
        }
        if (k->skip) {
            bench_skip_mask(cb, false);
        }
        return;
    }
    for (uint32_t i = 0; i < BENCH_DRAWS; i++) {
        /* 402-vertex draws: 134 two-pixel triangles, a different stretch of
           the spread array each time. */
        uint32_t first = (i * BENCH_GAME_VERTS) % (BENCH_VERTS - BENCH_GAME_VERTS);
        first -= first % 3u;
        if (t == B_UBO || t == B_UBO_402 || t == B_GAME_402) {
            dkCmdBufBindUniformBuffer(cb, DkStage_Vertex, 0,
                                      b->data + ((i & 1) ? BENCH_UBO_B : BENCH_UBO_A),
                                      DK_UNIFORM_BUF_ALIGNMENT);
        }
        if (t == B_PUSH || t == B_GAME_402) {
            /* Past the transform the shader reads. */
            dkCmdBufPushConstants(cb, b->data + ((i & 1) ? BENCH_UBO_B : BENCH_UBO_A),
                                  DK_UNIFORM_BUF_ALIGNMENT, 0x80, 4, &i);
        }
        switch (t) {
        case B_TEX: {
            DkResHandle h = dkMakeTextureHandle(i & 1, 0);
            dkCmdBufBindTextures(cb, DkStage_Fragment, 0, &h, 1);
            break;
        }
        case B_SHADERS:
            bench_shaders(b, k);
            break;
        case B_PS_SWITCH: {
            /* The fragment stage alone, the other shader each draw. */
            const DkShader *fs = b->sh[(i & 1) ? SH_CONST_FSH : SH_FSH];
            dkCmdBufBindShaders(cb, DkStageFlag_Fragment, &fs, 1);
            break;
        }
        case B_VTX:
            dkCmdBufBindVtxBuffer(cb, 0, b->data, BENCH_DATA_SIZE);
            bench_layout(b, k);
            break;
        case B_STATE:
            dkCmdBufBindRasterizerState(cb, &b->rs);
            dkCmdBufBindColorState(cb, &b->cs);
            dkCmdBufBindColorWriteState(cb, &b->cws);
            dkCmdBufBindDepthStencilState(cb, &b->ds);
            break;
        default:
            break;
        }
        switch (t) {
        case B_DRAW_IDX:
            dkCmdBufBindIdxBuffer(cb, DkIdxFormat_Uint16, b->data + BENCH_IDX16);
            dkCmdBufDrawIndexed(cb, DkPrimitive_Triangles, 3, 1, 0, (int32_t)tri, 0);
            break;
        case B_DRAW_402:
        case B_UBO_402:
            dkCmdBufDraw(cb, DkPrimitive_Triangles, BENCH_GAME_VERTS, 1, spread + first, 0);
            break;
        case B_GAME_402:
            dkCmdBufBindIdxBuffer(cb, DkIdxFormat_Uint32, b->data + BENCH_IDX32);
            dkCmdBufDrawIndexed(cb, DkPrimitive_Triangles, BENCH_GAME_VERTS, 1, first,
                                (int32_t)spread, 0);
            break;
        default:
            dkCmdBufDraw(cb, DkPrimitive_Triangles, 3, 1, tri, 0);
            break;
        }
    }
}

/* Ticks to nanoseconds at 614.4 ticks per microsecond. */
static uint64_t ticks_ns(uint64_t ticks)
{
    return ticks * 625u / 384u;
}

/* Fills the data block: two copies of the transform, a two-pixel triangle
   at the target's centre (it covers pixel centres), one triangle over the
   whole target nearer than all others, BENCH_VERTS vertices at one point
   (zero-area triangles), BENCH_VERTS vertices as two-pixel triangles over
   the target, their indices, the same triangles as 11-attribute vertices,
   and the strip triangles. */
static void fill(uint8_t *p)
{
    const float transform[4] = {1.0f, 1.0f, 0.0f, 0.0f};
    memcpy(p + BENCH_UBO_A, transform, sizeof(transform));
    memcpy(p + BENCH_UBO_B, transform, sizeof(transform));
    const uint16_t idx3[3] = {0, 1, 2};
    memcpy(p + BENCH_IDX16, idx3, sizeof(idx3));
    const float px = 2.0f / (float)BENCH_RT, sz = 2.0f * px;
    Vertex *v = (Vertex *)(p + BENCH_TRI);
    set_vertex(&v[0], 0.0f, 0.0f);
    set_vertex(&v[1], sz, 0.0f);
    set_vertex(&v[2], 0.0f, sz);
    /* z 0.1 against the others' 0.5: nearer with either depth range of the
       device (-1..1 or 0..1). */
    v = (Vertex *)(p + BENCH_COVER);
    set_vertex(&v[0], -1.0f, -1.0f);
    set_vertex(&v[1], 3.0f, -1.0f);
    set_vertex(&v[2], -1.0f, 3.0f);
    for (uint32_t i = 0; i < 3; i++) {
        v[i].pos[2] = 0.1f;
    }
    v = (Vertex *)(p + BENCH_DEGEN);
    for (uint32_t i = 0; i < BENCH_VERTS; i++) {
        set_vertex(&v[i], 0.25f, 0.25f);
    }
    v = (Vertex *)(p + BENCH_SPREAD);
    uint32_t *idx = (uint32_t *)(p + BENCH_IDX32);
    FatVertex *f = (FatVertex *)(p + BENCH_FAT);
    for (uint32_t i = 0; i < BENCH_VERTS; i += 3) {
        uint32_t k = i / 3, cols = BENCH_RT / 2 - 1;
        float x = -1.0f + sz * (float)(1 + k % cols);
        float y = -1.0f + sz * (float)(1 + (k / cols) % cols);
        set_vertex(&v[i], x, y);
        set_vertex(&v[i + 1], x + sz, y);
        set_vertex(&v[i + 2], x, y + sz);
        for (uint32_t j = 0; j < 3; j++) {
            idx[i + j] = i + j;
            for (uint32_t a = 0; a < 11; a++) {
                for (uint32_t c = 0; c < 4; c++) {
                    f[i + j].a[a][c] = a ? 0.05f : v[i + j].pos[c];
                }
            }
        }
    }
    /* The strip triangles: STRIPS rows of STRIP_CELLS two-pixel squares on
       the same grid, each square two triangles. In list order every
       triangle but a row's first shares two vertices with the one before. A
       row has its own vertices (BENCH_GRID, drawn with the index list), so
       a triangle brings 1.04 new vertices however far back the GPU looks
       for a vertex it has run already. BENCH_STRIP holds the same triangles
       with a vertex of its own for every corner. */
    Vertex *g = (Vertex *)(p + BENCH_GRID), *own = (Vertex *)(p + BENCH_STRIP);
    uint32_t *gi = (uint32_t *)(p + BENCH_GRID_IDX);
    const uint32_t rows = BENCH_RT / 2u - 1u;
    for (uint32_t s = 0; s < STRIPS; s++) {
        const uint32_t col = 1u + (s / rows) % (rows - STRIP_CELLS + 1u), base = s * STRIP_VERTS;
        const float y = -1.0f + sz * (float)(1u + s % rows);
        for (uint32_t i = 0; i <= STRIP_CELLS; i++) {
            const float x = -1.0f + sz * (float)(col + i);
            set_vertex(&g[base + 2u * i], x, y);
            set_vertex(&g[base + 2u * i + 1u], x, y + sz);
        }
        for (uint32_t i = 0; i < STRIP_CELLS; i++) {
            const uint32_t a = base + 2u * i, at = (s * STRIP_CELLS + i) * 6u;
            const uint32_t corner[6] = {a, a + 2u, a + 1u, a + 2u, a + 3u, a + 1u};
            for (uint32_t j = 0; j < 6; j++) {
                gi[at + j] = corner[j];
                own[at + j] = g[corner[j]];
            }
        }
    }
}

/* --- texel fetches -------------------------------------------------------------
 *
 * A texel buffer longer than 16384 texels can be read as a texel buffer
 * (TLD) or as 2D rows of a pitch-linear image ((i & 0x3FFF, i >> 14),
 * TLDS). The same light loop both ways over the same memory
 * (benchfetch*_csh.glsl): FB_N entries of a 32-bit index list, FB_N texels
 * of RGBA32F light data (two a light), 64 entries a lane. Lanes of a group
 * read the same entries (a tile's light list, as a lighting pass does) or
 * entries FB_SPREAD apart. Each dispatch is timed between full barriers,
 * twice, the second time counting; the outputs of the two ways must be
 * equal (the values are exact in single precision). */

#define FB_N 65536u
#define FB_ROW 16384u
#define FB_GROUPS 1024u
#define FB_OUT (FB_GROUPS * 64u * 16u)
#define FB_SPREAD 977
#define FB_CMD_SIZE 0x10000u
/* Data block: list, lights, descriptors, parameters, timestamps, commands,
   the four outputs. The image block: list at 0, lights at FB_LIGHTS. */
#define FB_LIGHTS (FB_N * 4u)
#define FB_DESC (FB_LIGHTS + FB_N * 16u)
#define FB_SAMP (FB_DESC + 0x100u)
#define FB_PARAMS (FB_SAMP + 0x100u)
#define FB_TS (FB_PARAMS + 0x200u)
#define FB_CMD (FB_TS + 0x1000u)
#define FB_OUTS (FB_CMD + FB_CMD_SIZE)
#define FB_DATA_SIZE (FB_OUTS + 4u * FB_OUT)

static void fetch_bench(DkDevice dev)
{
    static const struct {
        const uint8_t *data;
        uint32_t size;
    } mods[2] = {{benchfetchbuf_csh_dksh, benchfetchbuf_csh_dksh_size},
                 {benchfetchrow_csh_dksh, benchfetchrow_csh_dksh_size}};
    uint32_t ctl[2], csz[2], off[2], total = 0;
    for (unsigned i = 0; i < 2; i++) {
        uint32_t h[4] = {0};
        if (mods[i].size >= sizeof(h)) {
            memcpy(h, mods[i].data, sizeof(h));
        }
        if (h[0] != 0x48534B44u || (uint64_t)h[2] + h[3] > mods[i].size || !h[3]) {
            O2N_ERR("gfx bench: built-in fetch shader %u is not a DKSH module", i);
            return;
        }
        ctl[i] = h[2];
        csz[i] = h[3];
        off[i] = total;
        total = up(total + h[3], DK_SHADER_CODE_ALIGNMENT);
    }
    DkMemBlock code = NULL, data = NULL, img = NULL;
    DkQueue q = NULL;
    DkCmdBuf cb = NULL;
    DkMemBlockMaker mm;
    dkMemBlockMakerDefaults(&mm, dev, up(total + DK_SHADER_CODE_UNUSABLE_SIZE, DK_MEMBLOCK_ALIGNMENT));
    mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code;
    code = o2n_nvn_memblock(&mm);
    dkMemBlockMakerDefaults(&mm, dev, up(FB_DATA_SIZE, DK_MEMBLOCK_ALIGNMENT));
    data = code ? o2n_nvn_memblock(&mm) : NULL;
    dkMemBlockMakerDefaults(&mm, dev, up(FB_DESC, DK_MEMBLOCK_ALIGNMENT));
    mm.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
    img = data ? o2n_nvn_memblock(&mm) : NULL;
    uint32_t e0 = o2n_nvn_dk_errors();
    DkShader sh[2];
    bool ok = img != NULL;
    for (unsigned i = 0; ok && i < 2; i++) {
        memcpy((uint8_t *)dkMemBlockGetCpuAddr(code) + off[i], mods[i].data + ctl[i], csz[i]);
        DkShaderMaker sm;
        dkShaderMakerDefaults(&sm, code, off[i]);
        sm.control = mods[i].data;
        dkShaderInitialize(&sh[i], &sm);
        ok = o2n_nvn_dk_errors() == e0 && dkShaderIsValid(&sh[i]);
    }
    if (ok) {
        DkQueueMaker qm;
        dkQueueMakerDefaults(&qm, dev);
        qm.flags = DkQueueFlags_Compute | DkQueueFlags_MediumPrio;
        q = dkQueueCreate(&qm);
        DkCmdBufMaker cbm;
        dkCmdBufMakerDefaults(&cbm, dev);
        cb = q ? dkCmdBufCreate(&cbm) : NULL;
        ok = cb && o2n_nvn_dk_errors() == e0;
    }
    if (!ok) {
        O2N_ERR("gfx bench: texel fetches: setup failed");
        goto out;
    }

    uint8_t *d = dkMemBlockGetCpuAddr(data);
    uint32_t *list = (uint32_t *)d;
    float *lights = (float *)(d + FB_LIGHTS);
    uint32_t x = 12345u;
    for (uint32_t i = 0; i < FB_N; i++) {
        x = x * 1103515245u + 12345u;
        list[i] = (x >> 8) % (FB_N / 2u);
        for (uint32_t c = 0; c < 4; c++) {
            lights[i * 4u + c] = (float)((i * (7u + 6u * c)) & 255u) / 256.0f;
        }
    }
    memset(d + FB_TS, 0, 0x1000u);
    const int32_t spread[2] = {0, FB_SPREAD};
    memcpy(d + FB_PARAMS, &spread[0], 4);
    memcpy(d + FB_PARAMS + 0x100u, &spread[1], 4);

    /* Views: [0] list and [1] lights as texel buffers, [2] and [3] as rows. */
    DkImage im[4];
    for (unsigned v = 0; v < 4; v++) {
        bool rows = v >= 2, li = v & 1u;
        DkImageLayoutMaker lm;
        dkImageLayoutMakerDefaults(&lm, dev);
        lm.format = li ? DkImageFormat_RGBA32_Float : DkImageFormat_R32_Uint;
        if (rows) {
            lm.type = DkImageType_2D;
            lm.flags = DkImageFlags_PitchLinear;
            lm.dimensions[0] = FB_ROW;
            lm.dimensions[1] = FB_N / FB_ROW;
            lm.pitchStride = FB_ROW * (li ? 16u : 4u);
        } else {
            lm.type = DkImageType_Buffer;
            lm.dimensions[0] = FB_N;
        }
        DkImageLayout l;
        dkImageLayoutInitialize(&l, &lm);
        dkImageInitialize(&im[v], &l, img, li ? FB_LIGHTS : 0);
        DkImageView view;
        dkImageViewDefaults(&view, &im[v]);
        dkImageDescriptorInitialize((DkImageDescriptor *)(d + FB_DESC) + v, &view, false, false);
    }
    DkSampler smp;
    dkSamplerDefaults(&smp);
    dkSamplerDescriptorInitialize((DkSamplerDescriptor *)(d + FB_SAMP), &smp);

    DkGpuAddr g = dkMemBlockGetGpuAddr(data);
    for (unsigned pass = 0; pass < 2 && ok; pass++) {
        dkCmdBufClear(cb);
        dkCmdBufAddMemory(cb, data, FB_CMD, FB_CMD_SIZE);
        dkCmdBufCopyBuffer(cb, g, dkMemBlockGetGpuAddr(img), FB_DESC);
        dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
        dkCmdBufBindImageDescriptorSet(cb, g + FB_DESC, 4);
        dkCmdBufBindSamplerDescriptorSet(cb, g + FB_SAMP, 1);
        for (unsigned k = 0; k < 4; k++) { /* k & 1: rows; k >> 1: spread */
            unsigned rows = k & 1u, sp = k >> 1;
            const DkShader *p = &sh[rows];
            dkCmdBufBindShaders(cb, DkStageFlag_Compute, &p, 1);
            DkResHandle t[2] = {dkMakeTextureHandle(rows * 2u, 0), dkMakeTextureHandle(rows * 2u + 1u, 0)};
            dkCmdBufBindTextures(cb, DkStage_Compute, 0, t, 2);
            dkCmdBufBindUniformBuffer(cb, DkStage_Compute, 0, g + FB_PARAMS + sp * 0x100u, 0x100);
            dkCmdBufBindStorageBuffer(cb, DkStage_Compute, 0, g + FB_OUTS + k * FB_OUT, FB_OUT);
            dkCmdBufBarrier(cb, DkBarrier_Full, 0);
            dkCmdBufReportCounter(cb, DkCounter_Timestamp, g + FB_TS + k * 32u);
            dkCmdBufDispatchCompute(cb, FB_GROUPS, 1, 1);
            dkCmdBufBarrier(cb, DkBarrier_Full, 0);
            dkCmdBufReportCounter(cb, DkCounter_Timestamp, g + FB_TS + k * 32u + 16u);
        }
        dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_L2Cache);
        dkQueueSubmitCommands(q, dkCmdBufFinishList(cb));
        DkFence done;
        dkQueueSignalFence(q, &done, true);
        dkQueueFlush(q);
        DkResult wr = dkFenceWait(&done, BENCH_WAIT_NS);
        if (wr != DkResult_Success || o2n_nvn_dk_errors() != e0) {
            O2N_ERR("gfx bench: texel fetches: the GPU work did not finish (wait %d, deko3d "
                    "errors %u)",
                    wr, o2n_nvn_dk_errors() - e0);
            return; /* the queue may still run: its memory is not freed */
        }
    }
    const volatile uint64_t *rep = (const volatile uint64_t *)(d + FB_TS);
    for (unsigned sp = 0; sp < 2; sp++) {
        uint64_t ns[2];
        bool have = true;
        for (unsigned rows = 0; rows < 2; rows++) {
            unsigned k = sp * 2u + rows;
            uint64_t a = rep[k * 4u + 1u], e = rep[k * 4u + 3u];
            have = have && a && e > a;
            ns[rows] = have ? ticks_ns(e - a) : 0;
        }
        bool same = !memcmp(d + FB_OUTS + sp * 2u * FB_OUT, d + FB_OUTS + (sp * 2u + 1u) * FB_OUT,
                            FB_OUT);
        /* Which way read right: every 61st lane against the loop on the CPU
           (exact: the values are multiples of 1/256, the sums need 22 bits). */
        uint32_t wrong[2] = {0, 0}, checked = 0;
        for (uint32_t gid = 0; gid < FB_GROUPS * 64u; gid += 61u, checked++) {
            int32_t base = (int32_t)(gid / 64u * 64u) + (int32_t)(gid % 64u) * spread[sp];
            float acc[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            for (int32_t j = 0; j < 64; j++) {
                uint32_t l = list[(uint32_t)(base + j) & 0xFFFFu];
                const float *t0 = lights + 2u * l * 4u, *t1 = lights + (2u * l + 1u) * 4u;
                for (uint32_t c = 0; c < 4; c++) {
                    acc[c] += t0[c] * t1[0];
                }
            }
            for (unsigned rows = 0; rows < 2; rows++) {
                const uint8_t *o = d + FB_OUTS + (sp * 2u + rows) * FB_OUT + gid * 16u;
                wrong[rows] += memcmp(o, acc, sizeof(acc)) != 0;
            }
        }
        if (!have) {
            O2N_INFO("gfx bench: texel fetches, %s: not measured",
                     sp ? "lanes spread" : "lanes on the same entries");
            continue;
        }
        O2N_INFO("gfx bench: texel fetches, %s (%u groups of 64 lanes, 192 fetches a lane): "
                 "texel buffer %lu us, 2D rows %lu us (%lu%%); results %s; against the CPU, "
                 "wrong lanes of %u: texel buffer %u, 2D rows %u",
                 sp ? "lanes spread over the list" : "lanes on the same entries", FB_GROUPS,
                 (unsigned long)(ns[0] / 1000u), (unsigned long)(ns[1] / 1000u),
                 (unsigned long)(ns[1] ? ns[0] * 100u / ns[1] : 0), same ? "equal" : "DIFFER",
                 checked, wrong[0], wrong[1]);
    }
out:
    if (q) {
        dkQueueDestroy(q);
    }
    if (cb) {
        dkCmdBufDestroy(cb);
    }
    DkMemBlock *mb[3] = {&img, &data, &code};
    for (unsigned i = 0; i < 3; i++) {
        if (*mb[i]) {
            dkMemBlockDestroy(*mb[i]);
        }
    }
}

/* Draws batch t once into the cleared target and counts the pixels drawn in
   each quarter (viewport); *hash: FNV-1a of the picture. */
static bool probe_one(const Bench *b, const Res *r, const DkImageView *view, unsigned t,
                      uint32_t e0, uint32_t n[4], uint32_t *hash)
{
    DkCmdBuf cb = r->cb;
    dkCmdBufClear(cb);
    dkCmdBufAddMemory(cb, r->cmd, 0, BENCH_CMD_SIZE);
    bench_state(b, B_EMPTY); /* a clear keeps to scissor 0: the whole target */
    dkCmdBufClearColorFloat(cb, 0, DkColorMask_RGBA, 0.0f, 0.0f, 0.0f, 0.0f);
    bench_state(b, t);
    bench_body(b, t);
    dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
    const DkImageRect rect = {0, 0, 0, BENCH_RT, BENCH_RT, 1};
    const DkCopyBuf dst = {b->data + BENCH_PROBE, 0, 0};
    dkCmdBufCopyImageToBuffer(cb, view, &rect, &dst, 0);
    dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_L2Cache);
    dkQueueSubmitCommands(r->q, dkCmdBufFinishList(cb));
    DkFence done;
    dkQueueSignalFence(r->q, &done, true);
    dkQueueFlush(r->q);
    if (dkFenceWait(&done, BENCH_WAIT_NS) != DkResult_Success || o2n_nvn_dk_errors() != e0) {
        return false;
    }
    const uint32_t *px = (const uint32_t *)((const uint8_t *)dkMemBlockGetCpuAddr(r->data) +
                                            BENCH_PROBE);
    memset(n, 0, 4 * sizeof(*n));
    uint32_t hv = 2166136261u;
    for (uint32_t y = 0; y < BENCH_RT; y++) {
        for (uint32_t x = 0; x < BENCH_RT; x++) {
            n[(y >= BENCH_RT / 2u) * 2u + (x >= BENCH_RT / 2u)] += px[y * BENCH_RT + x] != 0;
            hv = (hv ^ px[y * BENCH_RT + x]) * 16777619u;
        }
    }
    *hash = hv;
    return true;
}

/* Which of the 4 viewports the two 4-viewport batches reached (this shows
   whether a vertex shader's viewport mask works). False when the GPU work
   did not finish. */
static bool viewport_probe(const Bench *b, const Res *r, const DkImageView *view, uint32_t e0)
{
    static const unsigned which[2] = {B_VERTS_GS4, B_VERTS_MASK4};
    for (unsigned i = 0; i < 2; i++) {
        uint32_t n[4], hv;
        if (!probe_one(b, r, view, which[i], e0, n, &hv)) {
            O2N_ERR("gfx bench: viewport probe (%s): the GPU work did not finish",
                    k_batch[which[i]].name);
            return false;
        }
        unsigned reached = (n[0] > 0) + (n[1] > 0) + (n[2] > 0) + (n[3] > 0);
        O2N_INFO("gfx bench: %s: drew into %u of the 4 viewports (pixels %u %u %u %u of %u "
                 "each)",
                 k_batch[which[i]].name, reached, n[0], n[1], n[2], n[3],
                 BENCH_RT * BENCH_RT / 4u);
    }
    return true;
}

/* gpu_passthrough_test: the hardware pass-through geometry shader's
   pictures against the same draws without a geometry shader, and what its
   attribute skip mask does to the viewport mask it writes (own_bits: the
   module's own skip mask has a bit set). False when the GPU work did not
   finish. */
static bool passthrough_probe(const Bench *b, const Res *r, const DkImageView *view,
                              uint32_t e0, bool own_bits)
{
    static const unsigned which[7] = {B_VERTS_POS1, B_VERTS_FAST, B_VERTS, B_VERTS_FAST_ATTR,
                                      B_VERTS_FAST_CULL, B_VERTS_FAST_CULL_SKIP0,
                                      B_VERTS_FAST_CULL_SKIPVM};
    uint32_t n[7][4], hv[7];
    for (unsigned i = 0; i < 7; i++) {
        if (!probe_one(b, r, view, which[i], e0, n[i], &hv[i])) {
            O2N_ERR("gfx bench: pass-through probe (%s): the GPU work did not finish",
                    k_batch[which[i]].name);
            return false;
        }
    }
    /* The culling draw as built, with the skip mask 0 and with the viewport
       mask's skip bit. */
    uint32_t left[3], right[3];
    bool cull[3];
    uint32_t left0 = n[0][0] + n[0][2], right0 = n[0][1] + n[0][3];
    for (unsigned i = 0; i < 3; i++) {
        left[i] = n[4 + i][0] + n[4 + i][2];
        right[i] = n[4 + i][1] + n[4 + i][3];
        cull[i] = left0 && right0 && left[i] * 10u < left0 && right[i] * 10u > right0 * 9u;
    }
    bool same1 = hv[1] == hv[0], same3 = hv[3] == hv[2];
    if (same1 && same3 && cull[0]) {
        O2N_INFO_LONG("gfx bench: hardware pass-through geometry shader: the same pictures as "
                      "without a geometry shader (1 input; 3 inputs and 2 outputs forwarded), "
                      "and a viewport mask of 0 drops the triangle (left half %u pixels, right "
                      "%u; without the shader %u, %u)",
                      left[0], right[0], left0, right0);
    } else {
        O2N_ERR("gfx bench: hardware pass-through geometry shader: 1 input %s, 3 inputs and "
                "2 outputs %s (pictures %08x %08x, %08x %08x), viewport mask 0 %s (left half "
                "%u pixels, right %u; without the shader %u, %u)",
                same1 ? "right" : "WRONG", same3 ? "right" : "WRONG", hv[0], hv[1], hv[2], hv[3],
                cull[0] ? "drops" : "WRONG", left[0], right[0], left0, right0);
    }
    /* What decides it: the shaders' own skip mask (uam's) and both masks by
       hand. If a set bit drops the word, this reads "drops" for all 0 and
       "is ignored" for the bit. */
    O2N_INFO_LONG("gfx bench: hardware pass-through geometry shader, skip mask: the shader's "
                  "own %s; all 0 by hand: viewport mask 0 %s (left half %u pixels, right %u); "
                  "the viewport mask's bit by hand: %s (left half %u, right %u)",
                  own_bits ? "has bits" : "is all 0", cull[1] ? "drops" : "is ignored", left[1],
                  right[1], cull[2] ? "drops" : "is ignored", left[2], right[2]);
    return true;
}

/* Submits the command list and waits for it. False, with a line that names
   `what`, when the GPU work did not finish. */
static bool submit_wait(const Res *r, uint32_t e0, const char *what)
{
    dkQueueSubmitCommands(r->q, dkCmdBufFinishList(r->cb));
    DkFence done;
    dkQueueSignalFence(r->q, &done, true);
    dkQueueFlush(r->q);
    DkResult wr = dkFenceWait(&done, BENCH_WAIT_NS);
    if (wr != DkResult_Success || o2n_nvn_dk_errors() != e0) {
        O2N_ERR("gfx bench: %s: the GPU work did not finish (wait %d, deko3d errors %u)", what, wr,
                o2n_nvn_dk_errors() - e0);
        return false;
    }
    return true;
}

/* The GPU's counters for single-draw batch t, before (at 0) or after (at
   32) its draws: vertex shader runs and primitives that reached the
   clipper. */
static void bench_counters(const Bench *b, unsigned t, uint32_t at)
{
    const DkGpuAddr a = b->ts + BENCH_CTR + t * 64u + at;
    dkCmdBufReportCounter(b->cb, DkCounter_VertexShaderInvocations, a);
    dkCmdBufReportCounter(b->cb, DkCounter_ClipperInputPrimitives, a + 16u);
}

/* Runs batches first..end-1 twice; the second run counts. The first run
   also reads the counters around each single draw. False when the GPU work
   did not finish. */
static bool run_group(const Bench *b, const Res *r, unsigned first, unsigned end, uint32_t e0)
{
    for (unsigned pass = 0; pass < 2; pass++) {
        for (unsigned t = first; t < end; t++) {
            const bool count = pass == 0 && t >= B_VERTS_CULLED;
            dkCmdBufClear(r->cb);
            dkCmdBufAddMemory(r->cb, r->cmd, 0, BENCH_CMD_SIZE);
            bench_state(b, t);
            dkCmdBufBarrier(r->cb, DkBarrier_Full, 0);
            if (count) {
                bench_counters(b, t, 0);
            }
            dkCmdBufReportCounter(r->cb, DkCounter_Timestamp, b->ts + t * 32u);
            bench_body(b, t);
            dkCmdBufBarrier(r->cb, DkBarrier_Full, 0);
            dkCmdBufReportCounter(r->cb, DkCounter_Timestamp, b->ts + t * 32u + 16u);
            if (count) {
                bench_counters(b, t, 32u);
            }
            if (!submit_wait(r, e0, k_batch[t].name)) {
                return false;
            }
        }
    }
    return true;
}

/* Batch t's time in ticks; 0 when a timestamp is missing. */
static uint64_t span_of(const volatile uint64_t *rep, unsigned t)
{
    uint64_t a = rep[t * 4u + 1u], e = rep[t * 4u + 3u];
    return a && e > a ? e - a : 0;
}

/* Single-draw batch t's vertex shader runs and clipper primitives. */
static bool counted(const volatile uint64_t *rep, unsigned t, uint64_t *vs, uint64_t *clip)
{
    const volatile uint64_t *c = rep + (BENCH_CTR + t * 64u) / 8u;
    if (!c[1] || !c[3] || !c[5] || !c[7] || c[4] < c[0] || c[6] < c[2]) {
        return false;
    }
    *vs = c[4] - c[0];
    *clip = c[6] - c[2];
    return true;
}

/* Single-draw batch t's time less the empty batch's, in picoseconds a
   triangle fed in (BENCH_TRIS); -1 when not measured. */
static int64_t ps_tri(const volatile uint64_t *rep, unsigned t)
{
    uint64_t s = span_of(rep, t), e = span_of(rep, B_EMPTY);
    if (!s || !e) {
        return -1;
    }
    return (int64_t)(ticks_ns((s > e ? s - e : 0) * 1000u) / BENCH_TRIS);
}

/* One line per batch of first..end-1. */
static void log_group(const volatile uint64_t *rep, unsigned first, unsigned end)
{
    const uint64_t empty = span_of(rep, B_EMPTY);
    for (unsigned t = first; t < end; t++) {
        if (t == B_EMPTY) {
            O2N_INFO("gfx bench: %u draws a batch into a %ux%u target, single draws of %u "
                     "vertices; %s %lu ticks",
                     BENCH_DRAWS, BENCH_RT, BENCH_RT, BENCH_VERTS, k_batch[B_EMPTY].name,
                     (unsigned long)empty);
            continue;
        }
        const uint64_t s = span_of(rep, t);
        if (!s || !empty) {
            O2N_INFO("gfx bench: %s: not measured (timestamps 0x%lx, 0x%lx)", k_batch[t].name,
                     (unsigned long)rep[t * 4u + 1u], (unsigned long)rep[t * 4u + 3u]);
            continue;
        }
        const uint64_t d = s > empty ? s - empty : 0;
        uint64_t vs, clip;
        if (t < B_VERTS_CULLED) {
            O2N_INFO("gfx bench: %s: %lu ns a draw (%lu ticks)", k_batch[t].name,
                     (unsigned long)(ticks_ns(d) / BENCH_DRAWS), (unsigned long)s);
        } else if (counted(rep, t, &vs, &clip)) {
            O2N_INFO("gfx bench: %s: %lu ps a vertex (%lu ticks; %lu vertex shader runs, %lu "
                     "primitives at the clipper)",
                     k_batch[t].name, (unsigned long)(ticks_ns(d * 1000u) / BENCH_VERTS),
                     (unsigned long)s, (unsigned long)vs, (unsigned long)clip);
        } else {
            O2N_INFO("gfx bench: %s: %lu ps a vertex (%lu ticks; counters not read)",
                     k_batch[t].name, (unsigned long)(ticks_ns(d * 1000u) / BENCH_VERTS),
                     (unsigned long)s);
        }
    }
}

/* What shared vertices change: the strip triangles with their own and with
   shared vertices, plain and through the geometry shader to 1 viewport, a
   triangle each. */
static void log_shared(const volatile uint64_t *rep)
{
    const int64_t own = ps_tri(rep, B_STRIP_POS1), shared = ps_tri(rep, B_GRID_POS1);
    const int64_t gown = ps_tri(rep, B_STRIP_GS1), gshared = ps_tri(rep, B_GRID_GS1);
    uint64_t vo, vs, clip;
    if (own <= 0 || shared < 0 || gown < 0 || gshared < 0 ||
        !counted(rep, B_STRIP_POS1, &vo, &clip) || !counted(rep, B_GRID_POS1, &vs, &clip)) {
        O2N_INFO("gfx bench: shared vertices: not measured");
        return;
    }
    /* Vertex shader runs a triangle, in hundredths. */
    vo = vo * 100u / BENCH_TRIS;
    vs = vs * 100u / BENCH_TRIS;
    O2N_INFO_LONG("gfx bench: shared vertices: a plain triangle costs %ld ps with its own "
                  "vertices (%lu.%02lu vertex shader runs a triangle) and %ld ps with shared "
                  "ones (%lu.%02lu runs a triangle), %ld%%; the geometry shader to 1 viewport "
                  "adds %ld and %ld ps a triangle",
                  (long)own, (unsigned long)(vo / 100u), (unsigned long)(vo % 100u),
                  (long)shared, (unsigned long)(vs / 100u), (unsigned long)(vs % 100u),
                  (long)(shared * 100 / own), (long)(gown - own), (long)(gshared - shared));
}

/* The 4 layers by register against the geometry shader, a triangle fed in
   each. */
static void log_layers(const volatile uint64_t *rep)
{
    const int64_t g = ps_tri(rep, B_LAYER_GS4), r = ps_tri(rep, B_LAYER_REG4);
    const int64_t gg = ps_tri(rep, B_LAYER_GRID_GS4), rg = ps_tri(rep, B_LAYER_GRID_REG4);
    if (g <= 0 || r < 0 || gg <= 0 || rg < 0) {
        O2N_INFO("gfx bench: depth layers: not measured");
        return;
    }
    O2N_INFO("gfx bench: depth layers: 4 plain draws by layer register %ld ps a triangle, "
             "geometry shader to 4 viewports and layers %ld (%ld%%); with shared vertices %ld "
             "and %ld (%ld%%)",
             (long)r, (long)g, (long)(r * 100 / g), (long)rg, (long)gg, (long)(rg * 100 / gg));
}

/* --- layer probes ---------------------------------------------------------------
 *
 * Each probe clears the depth target's 4 layers, reads them back, draws, and
 * reads them back again. A pixel counts as drawn where the two differ. The
 * counts go by layer and by band of BAND columns (band i is viewport i's
 * scissor). want: by layer, one character a band: '.' nothing drawn, 'T'
 * the triangles (the first probe's pixels in that band), 'C' the whole band
 * (the near triangle). */

enum { LP_GS4, LP_REG4, LP_PUTBACK, LP_ZC_REG, LP_ZC_PLAIN, LP_VPREL, LP_COUNT };
_Static_assert(LP_COUNT <= 8u, "the Zcull counters' room (BENCH_ZC)");

/* The probes that came out as expected in this boot (bit = probe). */
static uint32_t g_lp_ok;

bool o2n_nvn_bench_layer_register_ok(void)
{
    const uint32_t need = 1u << LP_GS4 | 1u << LP_REG4 | 1u << LP_PUTBACK | 1u << LP_ZC_REG |
                          1u << LP_ZC_PLAIN;
    return (g_lp_ok & need) == need;
}

static const struct {
    const char *name;
    const char *want[BENCH_LAYERS];
} k_lp[LP_COUNT] = {
    [LP_GS4] = {"geometry shader to 4 viewports and layers", {"T...", ".T..", "..T.", "...T"}},
    [LP_REG4] = {"4 plain draws, layer by register", {"T...", ".T..", "..T.", "...T"}},
    [LP_PUTBACK] = {"4 plain draws by register, register put back, cleared, a plain draw",
                    {"TTTT", "....", "....", "...."}},
    [LP_ZC_REG] = {"near triangle into layer 0, then 4 plain draws by register",
                   {"CCCC", ".T..", "..T.", "...T"}},
    [LP_ZC_PLAIN] = {"near triangle into layer 2 by register, register put back, a plain draw",
                     {"TTTT", "....", "CCCC", "...."}},
    [LP_VPREL] = {"viewport mask and layer from the vertex shader, layer by viewport set by hand",
                  {"T...", ".T..", "..T.", "...T"}},
};

/* Copies the depth target's layers to the data block at `at`, one after the
   other, between full barriers. */
static void lp_shot(const Bench *b, uint32_t at)
{
    dkCmdBufBarrier(b->cb, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
    for (uint32_t l = 0; l < BENCH_LAYERS; l++) {
        const DkImageRect rect = {0, 0, l, BENCH_RT, BENCH_RT, 1};
        const DkCopyBuf dst = {b->data + at + l * BENCH_LAYER_BYTES, 0, 0};
        dkCmdBufCopyImageToBuffer(b->cb, b->zview, &rect, &dst, 0);
    }
    dkCmdBufBarrier(b->cb, DkBarrier_Full, DkInvalidateFlags_L2Cache);
}

/* Probe p's draws into the cleared layers. */
static void lp_draws(const Bench *b, unsigned p)
{
    DkCmdBuf cb = b->cb;
    const uint32_t cover = BENCH_COVER / sizeof(Vertex);
    switch (p) {
    case LP_GS4:
        bench_draw_state(b, B_LAYER_GS4);
        bench_body(b, B_LAYER_GS4);
        break;
    case LP_REG4:
        bench_draw_state(b, B_LAYER_REG4);
        bench_body(b, B_LAYER_REG4);
        break;
    case LP_PUTBACK:
        bench_draw_state(b, B_LAYER_PLAIN);
        bench_body(b, B_LAYER_PLAIN);
        break;
    case LP_ZC_REG:
        /* Layer 0 holds a nearer depth everywhere: if Zcull took it for
           the other layers, their draws would be culled. */
        bench_draw_state(b, B_LAYER_PLAIN);
        dkCmdBufDraw(cb, DkPrimitive_Triangles, 3, 1, cover, 0);
        bench_draw_state(b, B_LAYER_REG4);
        bench_body(b, B_LAYER_REG4);
        break;
    case LP_ZC_PLAIN:
        /* The same the other way: the near triangle in layer 2 by register,
           then a plain draw into layer 0. */
        bench_draw_state(b, B_LAYER_PLAIN);
        o2nCmdBufSetMethod3D(cb, M_RT_LAYER, 2);
        dkCmdBufDraw(cb, DkPrimitive_Triangles, 3, 1, cover, 0);
        o2nCmdBufSetMethod3D(cb, M_RT_LAYER, RT_LAYER_FROM_SHADERS);
        bench_body(b, B_LAYER_PLAIN);
        break;
    case LP_VPREL:
        bench_draw_state(b, B_LAYER_MASK4);
        bench_body(b, B_LAYER_MASK4);
        break;
    default:
        break;
    }
}

/* Runs probe p and logs its counts. tri: the triangles' pixels in each band,
   set by LP_GS4 (its layer i, band i) and compared by the others. False
   when the GPU work did not finish. */
static bool layer_probe(const Bench *b, const Res *r, unsigned p, uint32_t e0,
                        uint32_t tri[BENCH_LAYERS])
{
    DkCmdBuf cb = r->cb;
    dkCmdBufClear(cb);
    dkCmdBufAddMemory(cb, r->cmd, 0, BENCH_CMD_SIZE);
    if (p == LP_PUTBACK) {
        /* The register's last value before the put-back is a layer. */
        bench_state(b, B_LAYER_REG4);
        bench_body(b, B_LAYER_REG4);
    }
    bench_target(b, &k_batch[B_LAYER_PLAIN]);
    bench_clear_layers(b);
    lp_shot(b, BENCH_SHOT);
    /* The GPU's 4 Zcull counters around the draws (what each counts is not
       documented; all 0 would mean Zcull did nothing). */
    const DkGpuAddr zc = b->ts + BENCH_ZC + p * 32u;
    dkCmdBufReportCounter(cb, DkCounter_ZcullStats, zc);
    lp_draws(b, p);
    dkCmdBufBarrier(cb, DkBarrier_Full, 0);
    dkCmdBufReportCounter(cb, DkCounter_ZcullStats, zc + 16u);
    lp_shot(b, BENCH_SHOT + BENCH_SHOT_SIZE);
    char what[128];
    snprintf(what, sizeof(what), "layer probe, %s", k_lp[p].name);
    if (!submit_wait(r, e0, what)) {
        return false;
    }
    const volatile uint32_t *z =
        (const volatile uint32_t *)((const uint8_t *)dkMemBlockGetCpuAddr(r->ts) + BENCH_ZC +
                                    p * 32u);
    const uint8_t *d = (const uint8_t *)dkMemBlockGetCpuAddr(r->data);
    const uint32_t *before = (const uint32_t *)(d + BENCH_SHOT);
    const uint32_t *after = (const uint32_t *)(d + BENCH_SHOT + BENCH_SHOT_SIZE);
    uint32_t n[BENCH_LAYERS][BENCH_LAYERS] = {{0}};
    for (uint32_t l = 0; l < BENCH_LAYERS; l++) {
        for (uint32_t y = 0; y < BENCH_RT; y++) {
            for (uint32_t x = 0; x < BENCH_RT; x++) {
                const uint32_t i = (l * BENCH_RT + y) * BENCH_RT + x;
                n[l][x / BAND] += before[i] != after[i];
            }
        }
    }
    if (p == LP_GS4) {
        for (uint32_t i = 0; i < BENCH_LAYERS; i++) {
            tri[i] = n[i][i];
        }
    }
    bool ok = true;
    for (uint32_t l = 0; l < BENCH_LAYERS; l++) {
        for (uint32_t i = 0; i < BENCH_LAYERS; i++) {
            const char w = k_lp[p].want[l][i];
            if (w == 'T') {
                ok = ok && n[l][i] && n[l][i] == tri[i];
            } else {
                ok = ok && n[l][i] == (w == 'C' ? BAND * BENCH_RT : 0u);
            }
        }
    }
    char got[224];
    int at = 0;
    for (uint32_t l = 0; l < BENCH_LAYERS && at >= 0 && (size_t)at < sizeof(got); l++) {
        at += snprintf(got + at, sizeof(got) - (size_t)at, "%slayer %u: %u %u %u %u",
                       l ? "; " : "", l, n[l][0], n[l][1], n[l][2], n[l][3]);
    }
    if (at >= 0 && (size_t)at < sizeof(got)) {
        snprintf(got + at, sizeof(got) - (size_t)at, "; Zcull counters +%u +%u +%u +%u",
                 z[4] - z[0], z[5] - z[1], z[6] - z[2], z[7] - z[3]);
    }
    /* The verdict first: a long line goes out in pieces. */
    if (ok) {
        g_lp_ok |= 1u << p;
        O2N_INFO_LONG("gfx bench: layer probe, %s: as expected; pixels drawn by band of %u "
                      "columns: %s",
                      k_lp[p].name, BAND, got);
    } else {
        o2n_log_long(O2N_LOG_ERROR,
                     "gfx bench: layer probe, %s: WRONG, expected by layer %s %s %s %s (T: the "
                     "first probe's pixels in that band, C: all %u); pixels drawn by band of %u "
                     "columns: %s",
                     k_lp[p].name, k_lp[p].want[0], k_lp[p].want[1], k_lp[p].want[2],
                     k_lp[p].want[3], BAND * BENCH_RT, BAND, got);
    }
    return true;
}

void o2n_nvn_bench(DkDevice dev, bool layers_only)
{
    u64 t0 = armGetSystemTick();
    Res r = {0};
    static const struct {
        const uint8_t *data;
        uint32_t size;
    } mods[SH_COUNT] = {
        [SH_VSH] = {selftest_vsh_dksh, selftest_vsh_dksh_size},
        [SH_FSH] = {selftest_fsh_dksh, selftest_fsh_dksh_size},
        [SH_FAT1_VSH] = {benchfat1_vsh_dksh, benchfat1_vsh_dksh_size},
        [SH_FAT8_VSH] = {benchfat8_vsh_dksh, benchfat8_vsh_dksh_size},
        [SH_FAT8_FSH] = {benchfat8_fsh_dksh, benchfat8_fsh_dksh_size},
        [SH_POS_VSH] = {benchpos_vsh_dksh, benchpos_vsh_dksh_size},
        [SH_CONST_FSH] = {benchconst_fsh_dksh, benchconst_fsh_dksh_size},
        [SH_GS1_GSH] = {benchgs1_gsh_dksh, benchgs1_gsh_dksh_size},
        [SH_GS4_GSH] = {benchgs4_gsh_dksh, benchgs4_gsh_dksh_size},
        [SH_GSL4_GSH] = {benchgsl4_gsh_dksh, benchgsl4_gsh_dksh_size},
        [SH_MASK4_VSH] = {benchmask4_vsh_dksh, benchmask4_vsh_dksh_size},
        [SH_FAST_GSH] = {benchfastgs_gsh_dksh, benchfastgs_gsh_dksh_size},
        [SH_FASTCULL_GSH] = {benchfastcull_gsh_dksh, benchfastcull_gsh_dksh_size},
        [SH_MASK1_VSH] = {benchmask1_vsh_dksh, benchmask1_vsh_dksh_size},
        [SH_MASKL4_VSH] = {benchmasklayer4_vsh_dksh, benchmasklayer4_vsh_dksh_size},
    };
    /* The pass-through batches: with gpu_passthrough_test, when both
       modules are pass-through ones (built with Ounce2NX's uam). */
    bool fast = g_pt_test;
    if (fast && !(fast_gs_module(mods[SH_FAST_GSH].data, mods[SH_FAST_GSH].size) &&
                  fast_gs_module(mods[SH_FASTCULL_GSH].data, mods[SH_FASTCULL_GSH].size))) {
        O2N_ERR("gfx bench: gpu_passthrough_test: the bench's pass-through geometry shaders "
                "are plain ones (compiled by the stock uam); not tested");
        fast = false;
    }
    /* DKSH: a 24-byte header (magic, header size, control size, code size,
       ...); the control section first, the code after it. */
    uint32_t ctl[SH_COUNT], csz[SH_COUNT], off[SH_COUNT], total = 0;
    for (unsigned i = 0; i < SH_COUNT; i++) {
        uint32_t h[4];
        if (mods[i].size < sizeof(h)) {
            O2N_ERR("gfx bench: built-in shader %u is too short", i);
            return;
        }
        memcpy(h, mods[i].data, sizeof(h));
        if (h[0] != 0x48534B44u || (uint64_t)h[2] + h[3] > mods[i].size || !h[3]) {
            O2N_ERR("gfx bench: built-in shader %u is not a DKSH module", i);
            return;
        }
        ctl[i] = h[2];
        csz[i] = h[3];
        off[i] = total;
        total = up(total + h[3], DK_SHADER_CODE_ALIGNMENT);
    }

    DkMemBlockMaker mm;
    dkMemBlockMakerDefaults(&mm, dev, up(total + DK_SHADER_CODE_UNUSABLE_SIZE, DK_MEMBLOCK_ALIGNMENT));
    mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code;
    r.code = o2n_nvn_memblock(&mm);
    dkMemBlockMakerDefaults(&mm, dev, BENCH_DATA_SIZE);
    r.data = r.code ? o2n_nvn_memblock(&mm) : NULL;
    dkMemBlockMakerDefaults(&mm, dev, BENCH_TS_SIZE);
    r.ts = r.data ? o2n_nvn_memblock(&mm) : NULL;
    dkMemBlockMakerDefaults(&mm, dev, BENCH_CMD_SIZE);
    r.cmd = r.ts ? o2n_nvn_memblock(&mm) : NULL;
    DkImageLayoutMaker lm;
    dkImageLayoutMakerDefaults(&lm, dev);
    lm.flags = DkImageFlags_UsageRender;
    lm.format = DkImageFormat_RGBA8_Unorm;
    lm.dimensions[0] = BENCH_RT;
    lm.dimensions[1] = BENCH_RT;
    DkImageLayout layout;
    dkImageLayoutInitialize(&layout, &lm);
    dkMemBlockMakerDefaults(&mm, dev,
                            up(up((uint32_t)dkImageLayoutGetSize(&layout),
                                  dkImageLayoutGetAlignment(&layout)),
                               DK_MEMBLOCK_ALIGNMENT));
    mm.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
    r.img = r.cmd ? o2n_nvn_memblock(&mm) : NULL;
    /* The depth target: a 2D array of BENCH_LAYERS layers in Z24X8, the
       format of a shadow map's depth texture (NVN format 0x33). */
    DkImageLayoutMaker zm;
    dkImageLayoutMakerDefaults(&zm, dev);
    zm.type = DkImageType_2DArray;
    zm.flags = DkImageFlags_UsageRender;
    zm.format = DkImageFormat_Z24X8;
    zm.dimensions[0] = BENCH_RT;
    zm.dimensions[1] = BENCH_RT;
    zm.dimensions[2] = BENCH_LAYERS;
    DkImageLayout zlayout;
    dkImageLayoutInitialize(&zlayout, &zm);
    dkMemBlockMakerDefaults(&mm, dev,
                            up(up((uint32_t)dkImageLayoutGetSize(&zlayout),
                                  dkImageLayoutGetAlignment(&zlayout)),
                               DK_MEMBLOCK_ALIGNMENT));
    mm.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
    r.zimg = r.img ? o2n_nvn_memblock(&mm) : NULL;
    if (!r.zimg) {
        O2N_ERR("gfx bench: memory blocks (data 0x%x, commands 0x%x): failed", BENCH_DATA_SIZE,
                BENCH_CMD_SIZE);
        release(&r);
        return;
    }

    uint8_t *code = dkMemBlockGetCpuAddr(r.code);
    DkShader sh[SH_COUNT];
    uint32_t e0 = o2n_nvn_dk_errors();
    for (unsigned i = 0; i < SH_COUNT; i++) {
        memcpy(code + off[i], mods[i].data + ctl[i], csz[i]);
        DkShaderMaker sm;
        dkShaderMakerDefaults(&sm, r.code, off[i]);
        sm.control = mods[i].data;
        dkShaderInitialize(&sh[i], &sm);
        if (o2n_nvn_dk_errors() != e0 || !dkShaderIsValid(&sh[i])) {
            O2N_ERR("gfx bench: deko3d refused built-in shader %u", i);
            release(&r);
            return;
        }
    }

    DkQueueMaker qm;
    dkQueueMakerDefaults(&qm, dev);
    qm.flags = DkQueueFlags_Graphics | DkQueueFlags_MediumPrio;
    r.q = dkQueueCreate(&qm);
    DkCmdBufMaker cbm;
    dkCmdBufMakerDefaults(&cbm, dev);
    r.cb = r.q ? dkCmdBufCreate(&cbm) : NULL;
    if (!r.cb || o2n_nvn_dk_errors() != e0) {
        O2N_ERR("gfx bench: queue or command buffer: failed");
        release(&r);
        return;
    }

    DkImage image;
    dkImageInitialize(&image, &layout, r.img, 0);
    DkImageView view;
    dkImageViewDefaults(&view, &image);
    DkImage zimage;
    dkImageInitialize(&zimage, &zlayout, r.zimg, 0);
    DkImageView zview;
    dkImageViewDefaults(&zview, &zimage);
    fill(dkMemBlockGetCpuAddr(r.data));
    volatile uint64_t *rep = dkMemBlockGetCpuAddr(r.ts);
    for (unsigned i = 0; i < BENCH_TS_SIZE / 8u; i++) {
        rep[i] = 0;
    }

    static Bench b; /* about 1 KiB: off the service thread's stack */
    memset(&b, 0, sizeof(b));
    b.cb = r.cb;
    b.data = dkMemBlockGetGpuAddr(r.data);
    b.ts = dkMemBlockGetGpuAddr(r.ts);
    b.view = &view;
    b.zview = &zview;
    for (unsigned i = 0; i < SH_COUNT; i++) {
        b.sh[i] = &sh[i];
    }
    for (uint32_t a = 0; a < 3; a++) {
        b.thin_attr[a] = (DkVtxAttribState){.bufferId = 0, .isFixed = 0, .offset = a * 16u,
                                            .size = DkVtxAttribSize_4x32,
                                            .type = DkVtxAttribType_Float, .isBgra = 0};
    }
    for (uint32_t a = 0; a < 11; a++) {
        b.fat_attr[a] = (DkVtxAttribState){.bufferId = 0, .isFixed = 0, .offset = a * 16u,
                                           .size = DkVtxAttribSize_4x32,
                                           .type = DkVtxAttribType_Float, .isBgra = 0};
    }
    b.thin_buf = (DkVtxBufferState){sizeof(Vertex), 0};
    b.fat_buf = (DkVtxBufferState){sizeof(FatVertex), 0};
    dkRasterizerStateDefaults(&b.rs);
    b.rs.cullMode = DkFace_None;
    dkColorStateDefaults(&b.cs);
    dkColorWriteStateDefaults(&b.cws);
    dkDepthStencilStateDefaults(&b.ds);
    b.ds.depthTestEnable = false;
    b.ds.depthWriteEnable = false;
    dkDepthStencilStateDefaults(&b.zds);
    b.zds.depthTestEnable = true;
    b.zds.depthWriteEnable = true;
    b.zds.depthCompareOp = DkCompareOp_Less;

    uint32_t tri[BENCH_LAYERS] = {0};
    if (layers_only) {
        /* The probes the fold needs (o2n_nvn_bench_layer_register_ok); each
           sets up its own targets and state. */
        for (unsigned p = LP_GS4; p < LP_VPREL; p++) {
            if (!layer_probe(&b, &r, p, e0, tri)) {
                return;
            }
        }
        release(&r);
        O2N_INFO("gfx bench: layer probes for gpu_gs_fold done in %lu ms",
                 (unsigned long)(armTicksToNs(armGetSystemTick() - t0) / 1000000ULL));
        return;
    }
    /* On a return before release() the queue may still run: its memory is
       not freed. Group 1: deko3d's own commands into the colour target. */
    if (!run_group(&b, &r, B_EMPTY, B_LAYER_PLAIN, e0)) {
        return;
    }
    log_group(rep, B_EMPTY, B_LAYER_PLAIN);
    log_shared(rep);
    if (!viewport_probe(&b, &r, &view, e0)) {
        return;
    }
    /* Group 2: the depth layers, through the geometry shader. */
    if (!run_group(&b, &r, B_LAYER_PLAIN, B_LAYER_REG4, e0)) {
        return;
    }
    log_group(rep, B_LAYER_PLAIN, B_LAYER_REG4);
    if (!layer_probe(&b, &r, LP_GS4, e0, tri)) {
        return;
    }
    /* Group 3: the layer register written by hand. */
    if (!run_group(&b, &r, B_LAYER_REG4, B_LAYER_MASK4, e0)) {
        return;
    }
    log_group(rep, B_LAYER_REG4, B_LAYER_MASK4);
    log_layers(rep);
    for (unsigned p = LP_REG4; p < LP_VPREL; p++) {
        if (!layer_probe(&b, &r, p, e0, tri)) {
            return;
        }
    }
    /* Group 4: register 0x47c written by hand. */
    if (!run_group(&b, &r, B_LAYER_MASK4, B_VERTS_FAST, e0)) {
        return;
    }
    log_group(rep, B_LAYER_MASK4, B_VERTS_FAST);
    if (!layer_probe(&b, &r, LP_VPREL, e0, tri)) {
        return;
    }
    /* Group 5 (gpu_passthrough_test): the hardware pass-through geometry
       shader. */
    if (fast) {
        if (!run_group(&b, &r, B_VERTS_FAST, B_COUNT, e0)) {
            return;
        }
        log_group(rep, B_VERTS_FAST, B_COUNT);
        if (!passthrough_probe(&b, &r, &view, e0,
                               skip_mask_bits(mods[SH_FAST_GSH].data, mods[SH_FAST_GSH].size) ||
                                   skip_mask_bits(mods[SH_FASTCULL_GSH].data,
                                                  mods[SH_FASTCULL_GSH].size))) {
            return;
        }
    }
    release(&r);
    fetch_bench(dev);
    O2N_INFO("gfx bench: done in %lu ms",
             (unsigned long)(armTicksToNs(armGetSystemTick() - t0) / 1000000ULL));
}
