/* Maxwell block-linear addressing, for reading a tiled texture on the CPU.
 *
 * A GOB is 64 bytes by 8 rows (512 bytes). Inside it, bytes x (0..63) and
 * row y (0..7) sit at
 *   (x / 32) * 256 + (y / 2) * 64 + ((x / 16) % 2) * 32 + (y % 2) * 16 + x % 16
 * (Tegra X1 TRM 20.1 "Tiling Formats"; the same layout as nouveau's, Ryujinx's
 * and deko3d's). A block is one GOB wide and 1 << tile_h GOBs tall, and the
 * blocks of a 2D image level run row by row: one row of blocks is the image's
 * width in GOBs, rounded up.
 *
 * deko3d (dk_image.cpp adjustTileSize) halves the block height while the
 * block is taller than twice the level, when it computes where each level
 * starts and for views of level 1 and up; for level 0 it gives the GPU the
 * image's own block height. Which one the GPU then uses for a level 0 of
 * fewer rows is not known, so the runtime takes no height for granted and
 * matches a GPU copy first (nvn.c bl_check).
 *
 * Portable: it builds on the PC as is.
 */
#pragma once

#include <stdint.h>
#include <string.h>

static inline uint32_t o2n_bl_gob_offset(uint32_t x, uint32_t y)
{
    return (x & 0x20) << 3 | (y & 6) << 5 | (x & 0x10) << 1 | (y & 1) << 4 | (x & 0xF);
}

/* deko3d's adjustTileSize(tile_h, 8, rows): the halved block height. */
static inline uint32_t o2n_bl_level_tile_h(uint32_t tile_h, uint32_t rows)
{
    while (tile_h && rows <= (8u << (tile_h - 1))) {
        tile_h--;
    }
    return tile_h;
}

/* Byte offset of byte x of row y in a 2D level width_bytes wide with blocks
   of 1 << tile_h GOBs. */
static inline uint64_t o2n_bl_offset(uint32_t x, uint32_t y, uint32_t width_bytes, uint32_t tile_h)
{
    uint32_t gobs_x = (width_bytes + 63) / 64;
    uint32_t block_rows = 8u << tile_h;
    uint64_t block = (uint64_t)(y / block_rows) * gobs_x + x / 64;
    return (block << (9 + tile_h)) + (uint64_t)((y % block_rows) / 8) * 512 +
           o2n_bl_gob_offset(x % 64, y % 8);
}

/* Bytes a level of `rows` rows takes. */
static inline uint64_t o2n_bl_size(uint32_t width_bytes, uint32_t rows, uint32_t tile_h)
{
    uint32_t block_rows = 8u << tile_h;
    uint64_t blocks = (uint64_t)((rows + block_rows - 1) / block_rows) * ((width_bytes + 63) / 64);
    return blocks << (9 + tile_h);
}

/* Copies w bytes of each of rows y..y+h-1, from byte x on, of a tiled level
   at `base` to packed rows at `out` (w bytes apart). Runs inside a GOB row
   are 16 bytes, so texels of up to 16 bytes, aligned, never split. */
static inline void o2n_bl_read(const uint8_t *base, uint32_t width_bytes, uint32_t tile_h,
                               uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint8_t *out)
{
    for (uint32_t r = 0; r < h; r++) {
        uint8_t *d = out + (uint64_t)r * w;
        for (uint32_t c = 0; c < w;) {
            uint32_t xb = x + c;
            uint32_t n = 16 - (xb & 15);
            if (n > w - c) {
                n = w - c;
            }
            memcpy(d + c, base + o2n_bl_offset(xb, y + r, width_bytes, tile_h), n);
            c += n;
        }
    }
}
