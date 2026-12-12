// Fast Fusion: the texture size cap (the Texture detail row, as Pokopia's).
// Source of patches/10-texture-cap.ini: run scripts/o2n_cave.py on this
// file after a change.
//
// The game's textures are .tex files: an SHN! container (main+0x140620
// loads every SHN! resource) with section 0, the TEX records (0x80 bytes
// each: +0xc width, +0x10 height, +0x14 depth, +0x18 last level, +0x20
// format, +0x24 type, +0x30 the data's offset in section 1, +0x38 the
// offset in section 0 of 16 bytes: the data's size, then the packaged
// layout, byte 0 the block height), and section 1, the textures' data,
// tiled, which the loader puts in a GPU pool (heap 1, alignment 512). 1871
// of the 1881 files pack section 1 with LZ4; the loader unpacks it into a
// temporary buffer and copies it in. Every file holds one texture but 17
// (three or four); their data offsets are in order and 512-aligned. The
// records are the game's texture objects (gfx::InitTexture, main+0x108220,
// makes each texture from its record); section 0's pointers (+0x30, +0x38)
// are made absolute after both sections are placed.
//
// The runtime's Texture size row leaves out larger levels after the
// texture is made and gives their memory back, but not where a GPU block
// covers it: at 512, 1701 MiB were left out and 1115 MiB given back.
// Here the levels above the cap never reach the pool.
//
// At main+0x140848, where the loader starts on section 1, a TEX file goes
// to the code here instead: section 1 is unpacked into a temporary buffer,
// each texture's kept levels are moved down in it (each at a 512-byte
// boundary), its record gets the smaller width, height and level count,
// its new offset and size and the block height of its new first level,
// and the pool gets only the bytes kept. Other files take the game's own
// path. A texture keeps its full size unless it is 2D, one layer, with
// two or more levels, in BC1 to BC5, BC7 or ASTC 4x4, and its levels'
// sizes (block-linear, the record's block height, smaller for small
// levels) add up to its data size: they do for every such texture of the
// game. The HDR skies (BC6H, up to 4096x2048) and the uncompressed sky and
// cloud textures keep their full size: a sky fills the screen.
//
// The cap is the row's: 128, 256 or 512 on the longest side (512 the
// default: the look of the play setup's Texture size 512, without the
// memory that setting cannot give back), or Full (the game's own code).
// A race at 256 (with Texture size 512) peaked at 1420 MiB of
// process memory, against 1790 to 1950 at the same points of two races
// at Full; it made 4 of the game's 128 MiB texture pools, not 7. "256 colour" and
// "512 colour" give the sRGB formats (BC1, BC2, BC3, BC7 and ASTC sRGB:
// the colour textures) one step more; the linear ones are material maps
// (packed roughness, metal and AO, "_pbr", ".ao", masks) and normal maps
// (BC5). A texture 4:1 or longer gets the cap on its shortest side, its
// longest side at most 1024 (as Pokopia's cloud strips). Section 1 of all
// 1881 files: 5766 MiB in full; 1470 MiB at 512, 1346 at 512 colour, 1242
// at 256, 1205 at 256 colour, 1165 at 128 (cube maps, 3D textures, skies
// and small textures make most of what is left).

//! base = 0x400
//! option = texcap:full off Texture detail: Full
//! option = texcap:512 on Texture detail: 512
//! option = texcap:512c off Texture detail: 512 colour
//! option = texcap:256 off Texture detail: 256
//! option = texcap:256c off Texture detail: 256 colour
//! option = texcap:128 off Texture detail: 128
//! note = texcap:full The game's own sizes, most memory
//! note = texcap:512 Sharper, much more memory
//! note = texcap:512c Colour textures at 512, the rest at 256
//! note = texcap:256 Sharper, more memory
//! note = texcap:256c Colour textures at 256, the rest at 128
//! note = texcap:128 Least memory
//! patch = @texcap:128 main+0x140848 0xb9402b08 bl:{cap128} texture cap 128
//! patch = @texcap:256 main+0x140848 0xb9402b08 bl:{cap256} texture cap 256
//! patch = @texcap:256c main+0x140848 0xb9402b08 bl:{cap256c} texture cap 256 colour
//! patch = @texcap:512c main+0x140848 0xb9402b08 bl:{cap512c} texture cap 512 colour
//! patch = @texcap:512 main+0x140848 0xb9402b08 bl:{cap512} texture cap 512

    .text
    .global cap128
    .global cap256
    .global cap256c
    .global cap512c
    .global cap512
    .p2align 4
cap128:
    mov     w9, #7                  // log2 of the row's cap
    b       cap
cap256:
    mov     w9, #8
    b       cap
cap256c:
    mov     w9, #0x107              // 128, the sRGB formats one step more (bit 8)
    b       cap
cap512c:
    mov     w9, #0x108              // 256, the sRGB formats one step more
    b       cap
cap512:
    mov     w9, #9

// x30 = main+0x14084c (bl from main+0x140848). x24 = the file (its SHN!
// header), x20 = {file, size}, x21 = the loader (heaps at +0x78), x19 =
// the result (+0x10/+0x18 section 0, +0x20 section 1's heap, +0x28/+0x30
// section 1). x21..x23 are free here; x19, x20 and x24 are used after.
cap:
    ldr     w8, [x24, #0x28]        // the replaced instruction: section 1's packed size
    cbz     w8, own
    ldr     x10, [x19, #0x18]       // section 0: at least one record
    cmp     x10, #0x80
    b.lo    own
    ldr     x10, [x19, #0x10]
    ldr     w11, [x10]
    movz    w12, #0x4554            // "TEX "
    movk    w12, #0x2058, lsl #16
    cmp     w11, w12
    b.ne    own
    ldr     w11, [x10, #8]
    movz    w12, #0xb308            // the record version
    movk    w12, #0x0134, lsl #16
    cmp     w11, w12
    b.ne    own
    ldr     w11, [x24, #0x3c]       // no pointers inside section 1
    cbz     w11, tex
own:
    ldr     w8, [x24, #0x28]
    ret                             // the game's code: cbz w8 at main+0x14084c

tex:
    stp     x29, x30, [sp, #-0x30]!
    mov     x29, sp
    stp     x25, x26, [sp, #0x10]
    stp     x27, x28, [sp, #0x20]
    mov     w22, w9                 // the cap
    ldr     w0, [x24, #0x2c]        // section 1, unpacked size
    bl      main_4e4160             // operator new[]
    mov     x23, x0                 // the temporary buffer
    ldp     w4, w2, [x24, #0x28]    // packed size, unpacked size
    ldr     w9, [x24, #0x24]
    ldr     x3, [x20]
    add     x3, x3, x9              // section 1 in the file
    cmp     w4, w2
    b.ne    1f
    mov     x1, x3
    bl      main_4e41a0             // memcpy(buffer, file data, size)
    b       2f
1:  ldr     x8, [x29, #8]           // main+0x14084c
    movz    x9, #0xaac4             // + 0x56aac4: main+0x6ab310, the
    movk    x9, #0x56, lsl #16      // decompressor's global (as main+0x140800)
    ldr     x8, [x8, x9]
    ldr     x0, [x8]
    mov     x1, x23
    ldrh    w5, [x24, #0x36]        // its packing
    ldr     x8, [x0]
    ldr     x8, [x8, #0x40]
    blr     x8                      // (decompressor, buffer, size, data, packed size, packing)
2:  ldr     x25, [x19, #0x10]       // section 0
    ldr     x26, [x19, #0x18]
    add     x26, x25, x26           // its end
    mov     x27, x25                // the record
    mov     x28, #0                 // bytes of section 1 so far

rec:
    add     x9, x27, #0x80
    cmp     x9, x26
    b.hi    done
    ldr     w9, [x27]
    movz    w10, #0x4554            // "TEX "
    movk    w10, #0x2058, lsl #16
    cmp     w9, w10
    b.ne    done
    bl      cut                     // w0 levels left out, x1 their bytes, x2 the size, w3 block height
    ldr     x9, [x27, #0x30]        // the data's offset now
    add     x10, x28, #0x1ff
    and     x10, x10, #~0x1ff       // its new offset
    sub     x2, x2, x1              // bytes kept
    add     x11, x9, x1             // where they start
    str     x10, [x27, #0x30]
    ldr     x12, [x27, #0x38]
    add     x12, x25, x12
    str     x2, [x12]               // the data's size
    cbz     w0, 3f
    ldp     w13, w14, [x27, #0xc]   // width and height >> k, at least 1
    lsr     w13, w13, w0
    cmp     w13, #0
    csinc   w13, w13, wzr, ne
    lsr     w14, w14, w0
    cmp     w14, #0
    csinc   w14, w14, wzr, ne
    stp     w13, w14, [x27, #0xc]
    ldr     w13, [x27, #0x18]       // the last level
    sub     w13, w13, w0
    str     w13, [x27, #0x18]
    ldrb    w13, [x12, #8]          // the block height of the new first level
    and     w13, w13, #0xf0
    orr     w13, w13, w3
    strb    w13, [x12, #8]
3:  add     x28, x10, x2
    add     x0, x23, x10
    add     x1, x23, x11
    bl      main_4e41b0             // memmove(new place, kept levels, bytes kept)
    add     x27, x27, #0x80
    b       rec

done:
    ldrh    w8, [x24, #0x34]        // section 1's heap
    str     w8, [x19, #0x20]
    str     x28, [x19, #0x30]       // its size
    add     x8, x21, x8, lsl #3
    ldr     x0, [x8, #0x78]
    mov     x1, x28
    ldr     w2, [x24, #0x30]        // alignment
    ldr     x8, [x0]
    ldr     x8, [x8, #0x10]
    blr     x8                      // (heap, size, alignment)
    str     x0, [x19, #0x28]
    mov     x1, x23
    mov     x2, x28
    bl      main_4e41a0             // memcpy(section 1, buffer, size)
    mov     x0, x23
    bl      main_4e4150             // operator delete[]
    ldp     x25, x26, [sp, #0x10]
    ldp     x27, x28, [sp, #0x20]
    ldp     x29, x30, [sp], #0x30
    b       main_1408f8             // section 0's pointers

// The levels record x27 leaves out (section 0 at x25, the cap in w22):
// w0 their count, x1 their bytes, x2 the data's size, w3 the block height
// (log2 GOBs) of the first level kept. Uses x0..x17.
cut:
    ldr     x10, [x27, #0x38]
    add     x10, x25, x10
    ldr     x2, [x10]               // the data's size
    mov     w0, #0
    mov     x1, #0
    ldp     w11, w12, [x27, #0xc]   // width, height
    ldp     w13, w14, [x27, #0x14]  // depth, last level
    ldp     w15, w16, [x27, #0x20]  // format, type
    cmp     w16, #0x15              // 2D
    b.ne    9f
    cmp     w13, #1
    b.ne    9f
    cbz     w14, 9f                 // one level
    mov     w17, #8                 // bytes of a 4x4 block
    cmp     w15, #0x1c              // BC1
    b.eq    4f
    cmp     w15, #0x1d              // BC1 sRGB
    b.eq    4f
    cmp     w15, #0x22              // BC4
    b.eq    4f
    mov     w17, #16
    sub     w9, w15, #0x1e          // BC2, BC2 sRGB, BC3, BC3 sRGB
    cmp     w9, #3
    b.ls    4f
    cmp     w15, #0x24              // BC5
    b.eq    4f
    sub     w9, w15, #0x28          // BC7, BC7 sRGB, ASTC 4x4, ASTC 4x4 sRGB
    cmp     w9, #3
    b.hi    9f                      // others keep their full size
4:  and     w3, w22, #0xff          // the cap
    tbz     w22, #8, 5f
    sub     w9, w15, #0x1c          // a colour step: sRGB formats one more
    mov     w16, #0xa02a            // bits of 0x1d 0x1f 0x21 0x29 0x2b
    lsr     w16, w16, w9
    and     w16, w16, #1
    add     w3, w3, w16
5:  mov     w16, #32                // log2 of the sides, rounded up
    sub     w9, w11, #1
    clz     w9, w9
    sub     w4, w16, w9
    sub     w9, w12, #1
    clz     w9, w9
    sub     w5, w16, w9
    cmp     w4, w5
    csel    w6, w4, w5, hi          // longest side
    csel    w7, w5, w4, hi          // shortest side
    sub     w8, w6, w7
    cmp     w8, #2
    b.lo    6f                      // under 4:1
    add     w8, w3, w8              // the cap on the shortest side
    mov     w9, #10
    cmp     w8, w9
    csel    w8, w8, w9, ls          // longest side at most 1024
    cmp     w8, w3
    csel    w3, w8, w3, hi
6:  subs    w0, w6, w3              // levels over the cap
    csel    w0, w0, wzr, gt
    cmp     w0, w14
    csel    w0, w0, w14, ls         // one level stays at least
    cbz     w0, 9f
    ldrb    w13, [x10, #8]          // (x10: the size and layout)
    and     w13, w13, #0xf          // the chain's block height
    mov     x4, #0                  // all levels' bytes
    mov     w5, #0                  // the level
7:  lsr     w6, w11, w5
    cmp     w6, #0
    csinc   w6, w6, wzr, ne
    lsr     w7, w12, w5
    cmp     w7, #0
    csinc   w7, w7, wzr, ne
    add     w6, w6, #3
    lsr     w6, w6, #2              // blocks across
    add     w7, w7, #3
    lsr     w7, w7, #2              // block rows
    mul     w6, w6, w17
    add     w6, w6, #63
    lsr     w6, w6, #6              // GOBs across
    add     w7, w7, #7
    lsr     w7, w7, #3              // GOB rows
    mov     w8, w13
8:  cbz     w8, 10f                 // the block height for this level:
    sub     w9, w8, #1              // halved while the level fits in half
    mov     w10, #1
    lsl     w10, w10, w9
    cmp     w7, w10
    b.hi    10f
    mov     w8, w9
    b       8b
10: cmp     w5, w0
    csel    w3, w8, w3, eq          // the first level kept
    mov     w9, #1
    lsl     w9, w9, w8
    sub     w9, w9, #1
    add     w7, w7, w9
    bic     w7, w7, w9              // whole blocks
    umull   x6, w6, w7
    lsl     x6, x6, #9              // bytes
    cmp     w5, w0
    b.hs    11f
    add     x1, x1, x6              // a level left out
11: add     x4, x4, x6
    add     w5, w5, #1
    cmp     w5, w14
    b.ls    7b
    cmp     x4, x2
    b.eq    12f
    mov     w0, #0                  // the sizes do not add up: full size
    mov     x1, #0
9:
12: ret
