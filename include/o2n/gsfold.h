#pragma once

/*
 * Pass-through geometry shaders folded into plain draws (nvn_dk.c fold_*,
 * docs/architecture.md "Geometry shader fold"). Portable.
 *
 * A Switch 2 pass-through geometry shader only picks, for each primitive,
 * the viewports its copies go to (the viewport mask) and their layer. The
 * Switch 1 runs its translation as an ordinary geometry shader that copies
 * every triangle by hand, which costs about three times a plain draw.
 * Where both numbers come only from uniform buffers, they are the same for
 * every primitive of a draw: the replay works them out on the CPU and sends
 * the draw once for each viewport, with no geometry stage.
 *
 * Where the numbers come from (the recipe) is read from the shader's
 * translated GLSL when the pack is built (tools/shaders/o2n_gsfold.py) and
 * kept in a table next to the pack, O2N_GSFOLD_NAME: an O2nPackHeader
 * (o2n/nvn_pack.h) with O2N_GSFOLD_MAGIC, then O2nGsFold[count] sorted by
 * key.
 *
 * A recipe is a program for a small machine with a stack of 32-bit words:
 * each step is one byte (O2N_GSF_*); CONST is followed by its word (little
 * endian), LOAD by a constant bank (the hardware's numbering: a game
 * uniform buffer slot is bank - 3). The program ends with one word on the
 * stack: the mask, or the layer.
 */

#include <stdbool.h>
#include <stdint.h>

#define O2N_GSFOLD_NAME "shaders.gsfold"
#define O2N_GSFOLD_MAGIC "O2NGSFD1"
#define O2N_GSFOLD_MAX 4096u   /* entries in a table */
#define O2N_GSFOLD_CODE 112u   /* bytes of both programs together */
#define O2N_GSFOLD_STACK 8u    /* words on the stack */
#define O2N_GSFOLD_BANKS 18u   /* constant banks a LOAD may name */

/* O2nGsFold.flags */
#define O2N_GSFOLD_MASK 1u     /* it writes the viewport mask: code[0, nmask) */
#define O2N_GSFOLD_LAYER 2u    /* it writes the layer: code[nmask, nmask + nlayer) */
#define O2N_GSFOLD_RELATIVE 4u /* each viewport's copy goes to the layer + its index */

typedef struct {
    uint64_t key;
    uint8_t flags;
    uint8_t nmask, nlayer;
    uint8_t reserved[5];
    uint8_t code[O2N_GSFOLD_CODE];
} O2nGsFold;
_Static_assert(sizeof(O2nGsFold) == 128, "geometry shader fold entry");

enum {
    O2N_GSF_CONST = 1, /* then the word */
    O2N_GSF_LOAD,      /* then the bank: the word at the byte offset popped */
    O2N_GSF_ADD,
    O2N_GSF_SUB,
    O2N_GSF_MUL,
    O2N_GSF_SHL, /* shifts by 32 or more have no value (GLSL leaves them undefined) */
    O2N_GSF_SHR, /* logical */
    O2N_GSF_SAR, /* arithmetic */
    O2N_GSF_AND,
    O2N_GSF_OR,
    O2N_GSF_XOR,
    O2N_GSF_F2I, /* float bits to a signed integer, toward zero; none for NaN or out of range */
    O2N_GSF_F2U, /* the same to an unsigned one; none below 0 */
    O2N_GSF_COUNT
};

/* The word at a byte offset of a constant bank; false when there is none
   (no buffer bound there, past its end, not aligned, written by the GPU). */
typedef bool (*O2nGsFoldRead)(void *ctx, uint32_t bank, uint32_t offset, uint32_t *word);

/* Runs n bytes of code: true with *out when every step had a value and the
   program ended with exactly one word on the stack. */
bool o2n_gsfold_run(const uint8_t *code, uint32_t n, O2nGsFoldRead read, void *ctx,
                    uint32_t *out);

/* An entry as read from the table: known flags and steps, its programs
   within the code, each leaves one word and never more than the stack. */
bool o2n_gsfold_valid(const O2nGsFold *e);

/* The entry for key in a table sorted by key, or NULL. */
const O2nGsFold *o2n_gsfold_find(const O2nGsFold *t, uint32_t n, uint64_t key);

/* Why a draw keeps its geometry stage (o2n_gsfold_copies). */
#define O2N_GSF_KEEP_SHARED (-1)   /* copies to several viewports would share a layer */
#define O2N_GSF_KEEP_VIEWPORT (-2) /* a copy's viewport is not one of the usable ones */
#define O2N_GSF_KEEP_LAYERS (-3)   /* a copy's layer is at or past the targets' layers */

/* The copies of a draw whose shader gave mask (bit k: viewport k, of 16)
   and layer: one for each set bit k, to viewport k (vp[i]) and to layer +
   k when relative, else layer (layer_of[i]), in order of k. Copies of
   several viewports into one layer would depend on their order (the
   shader sends each triangle to all its viewports before the next):
   relative must be set for a mask of more than one bit. usable: the
   viewports a copy may go to (bit k); layers: how many the bound targets
   have. The number of copies (0 for a mask of 0), or an O2N_GSF_KEEP_*. */
int o2n_gsfold_copies(uint32_t mask, uint32_t layer, bool relative, uint32_t usable,
                      uint32_t layers, uint8_t vp[16], uint16_t layer_of[16]);

/* Whether the stages around the geometry shader allow its draw without
   it, from their hardware headers (o2n/gsfold.h's caller reads them):
   the stage before (vertex or tessellation) must not write a primitive
   id, layer or viewport index (bits 0..2 of before_sv), nor clip
   distances (before_clip) the geometry shader does not write itself
   (gs_clip), nor a point size (bit 3) it does not write (gs_sv) when the
   draw can make points (points: a point list, or polygons drawn as
   points; other primitives never use the size); the pixel shader
   (has_ps) must not read a primitive id, layer or viewport index (bits
   0..2 of ps_sv). */
bool o2n_gsfold_io_ok(uint8_t before_sv, uint8_t before_clip, uint8_t gs_sv, uint8_t gs_clip,
                      bool has_ps, uint8_t ps_sv, bool points);
