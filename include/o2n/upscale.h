#pragma once

/*
 * The runtime's present upscalers: for a game without an upscaler of its
 * own (no `upscale = <group>` in its profile), the present can scale a
 * picture smaller than the screen with a filter better than the 2D
 * engine's bilinear stretch.
 *
 *   none   the 2D engine's bilinear stretch (as without this file)
 *   sharp  "Bilinear + sharpening": bilinear taps, then RCAS (FidelityFX
 *          FSR 1's sharpening) on them, in one pass
 *   fsr1   "FSR 1": EASU (FSR 1's edge-adaptive upscale) into an image of
 *          the output size, then RCAS from it
 *
 * The shaders are src/runtime/shaders/up*.glsl (written from AMD's public
 * FSR 1 algorithm, MIT); the GPU side is src/runtime/nvn_upscale.c. This
 * file is the pure part: the names, the shaders' constants for a pair of
 * rectangles, and the start-up self-check's pattern and verdict.
 * Host-tested.
 */

#include <stdbool.h>
#include <stdint.h>

enum {
    O2N_UP_NONE = 0,
    O2N_UP_SHARP = 1,
    O2N_UP_FSR1 = 2,
    O2N_UP_COUNT = 3,
};

/* The settings value ("sharp", "fsr1"; "" for none) and the label the
   settings app shows ("None", "Bilinear + sharpening", "FSR 1"). */
const char *o2n_up_name(uint32_t mode);
const char *o2n_up_label(uint32_t mode);
/* The passes of the scene upscale for log lines: mode's label, or with the
   runtime's FXAA first (scene_fxaa) "FXAA + " and it, O2N_UP_NONE then
   being a bilinear pass ("FXAA + Bilinear"). */
const char *o2n_up_passes(uint32_t mode, bool fxaa);
/* The mode a settings value names: O2N_UP_NONE for "", "none" or an
   unknown name. */
uint32_t o2n_up_from_name(const char *name);

/* RCAS strength: exp2(-stops) on AMD's scale (0 stops is the strongest,
   each stop halves it). Bilinear + sharpening: 0 stops; FSR 1: 0.2 stops,
   AMD's usual setting. */
#define O2N_UP_SHARP_STRENGTH 1.0f
#define O2N_UP_FSR1_STRENGTH 0.87055056f

typedef struct {
    uint32_t x, y, w, h;
} O2nUpRect;

/* The shaders' uniform block (std140, binding 0 of the fragment stage). */
typedef struct {
    /* The output position (pixels from the target rectangle's first
       texel in memory, centres at .5): x = gl_FragCoord.x + frag[0],
       y = gl_FragCoord.y * frag[1] + frag[2]. */
    float frag[4];
    /* Source texel coordinate = output position * map[0..1] + map[2..3]. */
    float map[4];
    /* Bilinear taps: the texel centres of the crop's edges (x0, y0, x1, y1);
       a tap clamped there reads nothing outside the crop. */
    float lim[4];
    /* 1 / texture width, 1 / texture height, RCAS strength, 0. */
    float misc[4];
    /* Texel fetches: the crop's first and last texel (x0, y0, x1, y1). */
    int32_t box[4];
} O2nUpUniforms;
_Static_assert(sizeof(O2nUpUniforms) == 80, "std140 block");

/* A float source (linear light, values above 1) goes through the passes
   in a reversible tone map, c / (1 + max(r, g, b)), which puts it in 0..1
   as FSR 1 expects; the result goes back through its inverse,
   c / (1 - max(r, g, b)), with the max kept below 1 - 1/4096. Each pass
   has a variant of its own for that, built from the same source with
   O2N_TM defined (app/Makefile), so the byte passes are unchanged:
   Bilinear + sharpening reads through the tone map and writes through the
   inverse; FSR 1's analysis and EASU read through it into the
   intermediate, and RCAS writes through the inverse from there. The
   variants carry the source's alpha through as well. */

/* One pass from the rectangle src of a tex_w x tex_h texture to the
   rectangle dst of a render target target_h texels high (both in memory
   coordinates, first row first). flip_frag: gl_FragCoord.y counts from
   the target's last row (the start-up self-check finds out). */
void o2n_up_uniforms(O2nUpUniforms *u, O2nUpRect src, uint32_t tex_w, uint32_t tex_h,
                     O2nUpRect dst, uint32_t target_h, bool flip_frag, float strength);

/* The viewport and scissor for dst, in window coordinates: the same, or
   mirrored in a target_h high target when flip_window (the window's rows
   run from the target's last row). */
O2nUpRect o2n_up_window_rect(O2nUpRect dst, uint32_t target_h, bool flip_window);

/* The self-check: a 12x12 RGBA8 texture whose 8x8 crop at 2,2 has four
   flat quadrants (red, green, blue, white from the first row's left) in a
   magenta border, upscaled to the 12x12 rectangle at 0,0 of a 16x16 target
   filled with O2N_UP_TEST_MARKER. The right result has the quadrants'
   colours in the four 4x4 corners (no border colour bled in) and the
   marker everywhere outside the rectangle. */
#define O2N_UP_TEST_SRC 12u
#define O2N_UP_TEST_CROP_X 2u
#define O2N_UP_TEST_CROP_Y 2u
#define O2N_UP_TEST_CROP 8u
#define O2N_UP_TEST_DST 16u
#define O2N_UP_TEST_RECT 12u
#define O2N_UP_TEST_MARKER 0x44332211u /* RGBA8 bytes 11 22 33 44 */
#define O2N_UP_TEST_TOL 8u

/* Fills O2N_UP_TEST_SRC^2 texels (RGBA8 as 0xAABBGGRR, rows tight). */
void o2n_up_test_source(uint32_t *texels);
/* Checks O2N_UP_TEST_DST^2 texels read back; returns how many are wrong
   (0: passed) and the first wrong one's index in *first. */
uint32_t o2n_up_test_check(const uint32_t *texels, uint32_t *first);

/* The float check, after the self-check above found the orientation: the
   same pattern and rectangles in RGBA16F, the quadrants and the border in
   linear light above 1, alpha differing too, through the tone map (the
   mode's tone-mapped passes, into an RGBA16F target). The right result
   has the quadrants' values in the four corners (the tone map and its
   inverse give back what went in where the picture is flat) and the marker
   outside the rectangle. Texels are 4 halfs (r, g, b, a), rows tight. */
#define O2N_UP_HDR_MARKER 0xC700u /* -7.0 */
/* Half floats (IEEE 754 binary16): from a float, rounded to nearest, and
   back. */
uint16_t o2n_up_half(float f);
float o2n_up_float(uint16_t h);
/* Fills O2N_UP_TEST_SRC^2 texels. */
void o2n_up_hdr_source(uint16_t *texels);
/* Checks O2N_UP_TEST_DST^2 texels read back: returns how many are wrong
   (0: passed), the first's index in *first. */
uint32_t o2n_up_hdr_check(const uint16_t *texels, uint32_t *first);

/* The FXAA check (the runtime FXAA before the scene upscale, scene_fxaa),
   with the orientation the self-check found: a 16x16 texture, light above
   an edge that drops a row every three columns (rows 4 to 8) and dark below,
   through the FXAA pass 1:1 into a 16x16 target filled with a marker
   (O2N_UP_TEST_MARKER, or O2N_UP_HDR_MARKER in each half). In RGBA8, and
   for float colour in RGBA16F with the light above 1, through the tone map.
   The right result has every texel written; each texel whose 5x5
   neighbourhood in the source is one colour exactly that colour (FXAA
   leaves a pixel without an edge alone; a flipped picture moves the edge,
   so it fails here); each texel within the range of its 3x3 neighbourhood
   (FXAA only blends neighbours); and at least O2N_UP_FXAA_BLEND texels
   blended, their red away from both colours (a plain copy fails). */
#define O2N_UP_FXAA_N 16u
#define O2N_UP_FXAA_BLEND 8u
/* Fills O2N_UP_FXAA_N^2 texels: RGBA8 as 0xAABBGGRR, or 4 halfs each
   (r, g, b, a); rows tight. */
void o2n_up_fxaa_source(uint32_t *texels);
void o2n_up_fxaa_hdr_source(uint16_t *texels);
/* Checks O2N_UP_FXAA_N^2 texels read back: returns how many are wrong (0
   and *blended at least O2N_UP_FXAA_BLEND: passed), the first's index in
   *first, the blended texels in *blended. */
uint32_t o2n_up_fxaa_check(const uint32_t *texels, uint32_t *blended, uint32_t *first);
uint32_t o2n_up_fxaa_hdr_check(const uint16_t *texels, uint32_t *blended, uint32_t *first);

/* FSR 1's edge check, after the self-check above passed. The flat
   quadrants give the same picture whatever edge direction EASU works
   with; this pattern has edges at many angles and no symmetry (stripes at
   two angles and an off-centre disc). A 20x20 RGBA8 texture whose 16x16
   crop at 2,2 (magenta around it) EASU upscales 2x into a 32x32
   intermediate, read back and compared with the same algorithm on the CPU
   (in one pass, as AMD writes it). It passes when at most
   O2N_UP_EDGE_ALLOW colour values are more than O2N_UP_EDGE_TOL levels
   off: the GPU's 16-bit edge analysis and filter weights move single
   pixels by a few levels. */
#define O2N_UP_EDGE_SRC 20u
#define O2N_UP_EDGE_CROP_XY 2u
#define O2N_UP_EDGE_CROP 16u
#define O2N_UP_EDGE_DST 32u
#define O2N_UP_EDGE_TOL 16u
#define O2N_UP_EDGE_ALLOW 48u

/* Fills O2N_UP_EDGE_SRC^2 texels (RGBA8 as 0xAABBGGRR, rows tight). */
void o2n_up_edge_source(uint32_t *texels);
/* The CPU's result: O2N_UP_EDGE_DST^2 texels, alpha 0xFF. */
void o2n_up_edge_expect(uint32_t *texels);
/* Checks O2N_UP_EDGE_DST^2 texels read back: returns how many colour
   values are more than O2N_UP_EDGE_TOL levels off (passed: at most
   O2N_UP_EDGE_ALLOW), the largest difference in *worst. */
uint32_t o2n_up_edge_check(const uint32_t *texels, uint32_t *worst);
