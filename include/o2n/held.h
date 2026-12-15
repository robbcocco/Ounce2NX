#pragma once

/*
 * State held back in a frame the present gate does not show (nvn_dk.c
 * held_send). Such a frame leaves out nearly all of its draws, so sending
 * each state record to deko3d at once is mostly wasted. A few kinds of
 * state record only note their value here. The replay sends the last
 * value of each before the next record that may use the GPU's state or
 * does work (a draw or dispatch that runs, a clear, a copy, a barrier, a
 * fence, ...) and at the end of the submit.
 *
 * Only state a single deko3d 0.5.0 call writes whole is held: the call
 * writes the same registers whatever the values (per slot, colour target,
 * face or scissor), reads none and does nothing else. So the last value
 * alone leaves the GPU with the same registers as every value in turn.
 * The registers are apart from those of every record that is sent at once
 * meanwhile (nvn_dk.c k_un_kind), so the order between them does not
 * matter. Portable.
 */

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define O2N_HELD_VBUF 1u        /* vertex buffer extents, per slot */
#define O2N_HELD_VATTRIB 2u     /* vertex attribute state, all 32 attributes */
#define O2N_HELD_BLEND 4u       /* blend state, per colour target */
#define O2N_HELD_CHMASK 8u      /* colour write masks, all 8 targets */
#define O2N_HELD_STENCIL 16u    /* stencil masks and reference, per face */
#define O2N_HELD_DEPTH_BIAS 32u /* polygon offset: factor, units, clamp */
#define O2N_HELD_SCISSOR 64u    /* scissor rectangles, per scissor */

#define O2N_HELD_VBUFS 16u
#define O2N_HELD_ATTRIBS 32u
#define O2N_HELD_TARGETS 8u
#define O2N_HELD_SCISSORS 16u

typedef struct {
    uint32_t held;     /* O2N_HELD_* kinds with a value not sent yet */
    uint16_t vbuf;     /* the vertex buffer slots held */
    uint16_t scissor;  /* the scissors held */
    uint8_t blend;     /* the colour targets held */
    uint8_t stencil;   /* the faces held: 1 front, 2 back (the values are the caller's) */
    uint8_t nattrib;   /* attribute words held */
    uint64_t vbuf_addr[O2N_HELD_VBUFS];
    uint32_t vbuf_size[O2N_HELD_VBUFS];
    uint32_t blend_word[O2N_HELD_TARGETS];
    uint32_t chmask;
    uint32_t depth_bias[3];
    uint32_t attrib[O2N_HELD_ATTRIBS];
    uint32_t scissor_rect[O2N_HELD_SCISSORS][4]; /* x, y, width, height */
} O2nHeld;

/* After the caller sent everything held. */
static inline void o2n_held_sent(O2nHeld *h)
{
    h->held = 0;
    h->vbuf = h->scissor = 0;
    h->blend = h->stencil = 0;
}

/* Slots of 16 and more are not bound (the caller skips them too). */
static inline void o2n_held_vbuf(O2nHeld *h, uint32_t slot, uint64_t addr, uint32_t size)
{
    if (slot < O2N_HELD_VBUFS) {
        h->vbuf_addr[slot] = addr;
        h->vbuf_size[slot] = size;
        h->vbuf |= (uint16_t)(1u << slot);
        h->held |= O2N_HELD_VBUF;
    }
}

/* n words, at most 32 (more are cut, as the caller's bind cuts them). */
static inline void o2n_held_vattrib(O2nHeld *h, const uint32_t *words, uint32_t n)
{
    n = n < O2N_HELD_ATTRIBS ? n : O2N_HELD_ATTRIBS;
    memcpy(h->attrib, words, n * sizeof(uint32_t));
    h->nattrib = (uint8_t)n;
    h->held |= O2N_HELD_VATTRIB;
}

static inline void o2n_held_blend(O2nHeld *h, uint32_t target, uint32_t word)
{
    target &= O2N_HELD_TARGETS - 1;
    h->blend_word[target] = word;
    h->blend |= (uint8_t)(1u << target);
    h->held |= O2N_HELD_BLEND;
}

static inline void o2n_held_chmask(O2nHeld *h, uint32_t masks)
{
    h->chmask = masks;
    h->held |= O2N_HELD_CHMASK;
}

/* faces: bit 0 front, bit 1 back. */
static inline void o2n_held_stencil(O2nHeld *h, uint32_t faces)
{
    faces &= 3u;
    if (faces) {
        h->stencil |= (uint8_t)faces;
        h->held |= O2N_HELD_STENCIL;
    }
}

static inline void o2n_held_depth_bias(O2nHeld *h, const uint32_t words[3])
{
    memcpy(h->depth_bias, words, sizeof(h->depth_bias));
    h->held |= O2N_HELD_DEPTH_BIAS;
}

/* Scissors first .. first + n - 1, each x, y, width, height. False, with
   nothing held, when they do not fit the 16 scissors: the caller then
   sends what is held and the record as it is. */
static inline bool o2n_held_scissors(O2nHeld *h, uint32_t first, const uint32_t (*rect)[4],
                                     uint32_t n)
{
    if (first >= O2N_HELD_SCISSORS || n > O2N_HELD_SCISSORS - first) {
        return false;
    }
    for (uint32_t i = 0; i < n; i++) {
        memcpy(h->scissor_rect[first + i], rect[i], sizeof(h->scissor_rect[0]));
        h->scissor |= (uint16_t)(1u << (first + i));
    }
    if (n) {
        h->held |= O2N_HELD_SCISSOR;
    }
    return true;
}
