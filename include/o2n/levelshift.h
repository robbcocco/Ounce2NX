/*
 * A level copied between block-compressed textures of two sizes (nvn.c
 * t2t_put).
 *
 * NVN's texture-to-texture copy cannot scale block-compressed data, and a
 * game does not ask for it: it copies level L of a texture into level L of
 * one of the same size. A game hook that loads a texture with fewer levels
 * (the Texture detail row) breaks that when the game then copies the
 * texture, level for level, into one it made at the full size: each level
 * lands in a level four times as large and fills a quarter of it.
 *
 * The source's level L holds what belongs in the destination's level
 * L + n, n being how often the source was halved. The copy goes there. The
 * destination's first n levels get no data, so its descriptors start below
 * them. The copy of a level the source does not have is left out (the
 * game copies as many levels as the destination has). A level with no
 * place in the destination stays as the game asked.
 *
 * Portable: tested on the host.
 */
#pragma once

#include <stdint.h>

enum {
    O2N_LS_ASIS,  /* the copy stays as the game asked */
    O2N_LS_SHIFT, /* it goes *n levels further down in the destination */
    O2N_LS_DROP,  /* the source has no such level: left out */
};

/* A level's side: the texture's, halved level times, 1 at least. */
static inline uint32_t o2n_ls_side(uint32_t side, uint32_t level)
{
    side >>= level < 31 ? level : 31;
    return side ? side : 1;
}

/* sw, sh, slevels: the source texture; dw, dh, dlevels: the destination;
   level: the level the game copies, the same on both sides. */
static inline int o2n_level_shift(uint32_t sw, uint32_t sh, uint32_t slevels, uint32_t dw,
                                  uint32_t dh, uint32_t dlevels, uint32_t level, uint32_t *n)
{
    if (!sw || !sh || sw > dw || sh > dh || (sw == dw && sh == dh)) {
        return O2N_LS_ASIS;
    }
    for (uint32_t k = 1; k < 16; k++) {
        if (o2n_ls_side(dw, k) == sw && o2n_ls_side(dh, k) == sh) {
            *n = k;
            return level >= slevels      ? O2N_LS_DROP
                   : level + k < dlevels ? O2N_LS_SHIFT
                                         : O2N_LS_ASIS;
        }
    }
    return O2N_LS_ASIS;
}
