// Donkey Kong Bananza: the texture size cap (the Texture detail row, as
// the other titles'). Source of patches/10-texture-cap.ini: run
// scripts/o2n_cave.py on this file after a change.
//
// The game's textures are BNTX files (nn::gfx, the Switch 2's "Ounc"
// platform block), relocated in memory. Its texture cache (main+0x1f01c0:
// find a texture by name, else load it) gives each texture a slot:
// main+0x1f0624 (cache, slot out, BRTI, data, name, ...) reserves GPU
// memory of the record's size (+0x50) at its alignment (+0x54), copies the
// record and that many bytes from the data pointer into the slot
// (main+0x1f0d50) and makes the texture there from the copy. Four calls
// lead to it: two (main+0x1f02b0, +0x26a210) pass the record and its first
// level's data, two (main+0x15cd120, +0x15cd238) a slot's own copy and no
// data (they move a slot's memory to a new slot).
//
// The runtime's Texture size row leaves out larger levels after the
// textures are made, which gives no memory back in this game. Here the
// loader takes fewer levels: on entry to
// main+0x1f0624 (its first word, pacibsp, is a no-op on the Switch 1 and
// is left out), when it is given data and the data is the record's first
// level, the cave copies the record (0xa0 bytes) and its level pointers to
// its stack, cuts the copy's levels over the cap (width and height shift
// down; level count, size and the new first level's block height change;
// the level pointers move down) and calls the loader with the copy and the
// data moved past the levels left out. The slot gets only the kept levels.
// The file's record stays as it is, so two threads loading one texture,
// a texture loaded again and other readers of the file see the original.
// The loader reads the record only while it runs (the slot keeps its own
// copy and level table); the cache finds slots by name only, and the
// callers use the slot's copy (main+0x1f01c0, +0x2693e0, +0x555d70 read).
// Textures the game makes from descriptions (main+0x556180, effects, the
// asset factory at main+0x86e7fc) stay whole; Texture size still cuts them.
// The terrain's array textures are such: 512x512, 10 levels, each layer
// copied level for level from a loaded texture (the "drawTextureArray"
// job, main+0x1a58214: as many levels as the array has, whatever the
// source's count). With a loaded texture cut, the runtime records each of
// those copies to the level of the source's size and draws the array from
// there on (docs/architecture.md, Texture size).
//
// A texture keeps its full size unless it is 2D, one layer, block-linear
// with a packaged layout, with two or more levels, in BC1 to BC5, BC7 or
// ASTC, and its levels' sizes add up, each level where the sum puts it
// (as in Mario Tennis Fever's cap). BC6H and uncompressed textures keep
// their full size. "256 colour" and "512 colour" give the sRGB formats one
// step more; a texture 4:1 or longer gets the cap on its shortest side.

//! base = 0x200
//! option = texcap:full off Texture detail: Full
//! option = texcap:512 off Texture detail: 512
//! option = texcap:512c off Texture detail: 512 colour
//! option = texcap:256 on Texture detail: 256
//! option = texcap:256c off Texture detail: 256 colour
//! option = texcap:128 off Texture detail: 128
//! note = texcap:full The game's own sizes, most memory
//! note = texcap:512 Sharper, much more memory
//! note = texcap:512c Colour textures at 512, the rest at 256
//! note = texcap:256 Sharper, more memory
//! note = texcap:256c Colour textures at 256, the rest at 128
//! note = texcap:128 Least memory
//! patch = @texcap:128 main+0x1f0624 0xd503237f b:{c128} texture cap 128
//! patch = @texcap:256 main+0x1f0624 0xd503237f b:{c256} texture cap 256
//! patch = @texcap:256c main+0x1f0624 0xd503237f b:{c256c} texture cap 256 colour
//! patch = @texcap:512 main+0x1f0624 0xd503237f b:{c512} texture cap 512
//! patch = @texcap:512c main+0x1f0624 0xd503237f b:{c512c} texture cap 512 colour
    .text
    .p2align 4
c128:
    mov     w9, #7
    b       cut
c256:
    mov     w9, #8
    b       cut
c256c:
    mov     w9, #0x107
    b       cut
c512:
    mov     w9, #9
    b       cut
c512c:
    mov     w9, #0x108
cut:
    // The loader's arguments: x2 the record, x3 the data (0: none). Only
    // data that is the record's first level, with at most 16 levels.
    cbz     x2, own
    cbz     x3, own
    ldr     x10, [x2, #0x70]
    cbz     x10, own
    ldr     x10, [x10]
    cmp     x10, x3
    b.ne    own
    ldrh    w10, [x2, #0x16]
    cmp     w10, #16
    b.hi    own
    // Frame: x29/x30, x0..x5, x20/x22, the copy at +0x60 (0xa0 bytes),
    // its level pointers at +0x100 (16).
    sub     sp, sp, #0x180
    stp     x29, x30, [sp]
    mov     x29, sp
    stp     x0, x1, [sp, #16]
    stp     x2, x3, [sp, #32]
    stp     x4, x5, [sp, #48]
    stp     x20, x22, [sp, #64]
    mov     w20, w9                 // the cap
    mov     x22, #0                 // relocated: the level table holds pointers
    mov     x9, x2
    bl      plan
    cbz     w0, keep
    ldr     x9, [sp, #32]           // the record into the copy
    add     x10, sp, #0x60
    mov     w11, #10
1:  ldp     x12, x13, [x9], #16
    stp     x12, x13, [x10], #16
    subs    w11, w11, #1
    b.ne    1b
    add     x9, sp, #0x60
    ldrh    w10, [x9, #0x16]        // the levels
    sub     w11, w10, w0            // the levels kept
    strh    w11, [x9, #0x16]
    ldp     w12, w13, [x9, #0x24]   // width, height: at least 1
    lsr     w12, w12, w0
    cmp     w12, #0
    csinc   w12, w12, wzr, ne
    lsr     w13, w13, w0
    cmp     w13, #0
    csinc   w13, w13, wzr, ne
    stp     w12, w13, [x9, #0x24]
    ldr     w12, [x9, #0x50]        // the size less the levels left out
    sub     w12, w12, w1
    str     w12, [x9, #0x50]
    ldrh    w12, [x9, #0x34]        // the new first level's block height
    and     w12, w12, #0xfff0
    orr     w12, w12, w3
    strh    w12, [x9, #0x34]
    ldr     x12, [x9, #0x70]        // the kept level pointers, moved down
    add     x14, sp, #0x100
    str     x14, [x9, #0x70]
    mov     w13, #0
2:  add     w15, w13, w0
    ldr     x15, [x12, w15, uxtw #3]
    str     x15, [x14, w13, uxtw #3]
    add     w13, w13, #1
    cmp     w13, w11
    b.lo    2b
    ldp     x0, x1, [sp, #16]       // the loader with the copy and its data
    ldp     x4, x5, [sp, #48]
    mov     x2, x9
    ldr     x3, [x14]
    bl      main_1f0628
    ldp     x20, x22, [sp, #64]
    ldp     x29, x30, [sp]
    add     sp, sp, #0x180
    ret
keep:
    ldp     x0, x1, [sp, #16]
    ldp     x2, x3, [sp, #32]
    ldp     x4, x5, [sp, #48]
    ldp     x20, x22, [sp, #64]
    ldp     x29, x30, [sp]
    add     sp, sp, #0x180
own:
    b       main_1f0628

// The levels BRTI x9 leaves out: w0 their count (0: none), x1 their bytes,
// w3 the block height (log2 GOBs) of the first level kept. Keeps x9, w20
// (the cap) and x22; uses x0..x8, x10..x17.
plan:
    mov     w0, #0
    mov     x1, #0
    ldrb    w10, [x9, #0x10]        // flags: a packaged layout
    tbz     w10, #0, 9f
    ldrb    w10, [x9, #0x11]        // 2D storage
    cmp     w10, #2
    b.ne    9f
    ldrh    w10, [x9, #0x12]        // block-linear
    cbnz    w10, 9f
    ldrb    w10, [x9, #0x5c]        // a 2D image
    cmp     w10, #1
    b.ne    9f
    ldp     w11, w12, [x9, #0x24]   // width, height
    ldp     w13, w14, [x9, #0x2c]   // depth, layers
    cmp     w13, #1
    b.ne    9f
    cmp     w14, #1
    b.ne    9f
    cmp     w11, #1
    b.lt    9f
    cmp     w12, #1
    b.lt    9f
    ldrh    w13, [x9, #0x18]        // samples
    cmp     w13, #1
    b.ne    9f
    ldrh    w14, [x9, #0x16]        // levels
    cmp     w14, #2
    b.lo    9f
    ldrh    w13, [x9, #0x34]        // the layout: no tile depth, no width alignment
    tst     w13, #0xff0
    b.ne    9f
    and     w13, w13, #0xf          // the chain's block height
    ldr     w15, [x9, #0x1c]        // the format: channels << 8 | type
    lsr     w16, w15, #8
    mov     w5, #4                  // block width, height, bytes
    mov     w6, #4
    mov     w7, #8
    cmp     w16, #0x1a              // BC1
    b.eq    2f
    cmp     w16, #0x1d              // BC4
    b.eq    2f
    mov     w7, #16
    cmp     w16, #0x1b              // BC2
    b.eq    2f
    cmp     w16, #0x1c              // BC3
    b.eq    2f
    cmp     w16, #0x1e              // BC5
    b.eq    2f
    cmp     w16, #0x20              // BC7
    b.eq    2f
    sub     w8, w16, #0x2d          // ASTC 4x4 .. 12x12
    cmp     w8, #13
    b.hi    9f
    adr     x10, astc
    add     x10, x10, w8, uxtw #1
    ldrb    w5, [x10]
    ldrb    w6, [x10, #1]
2:  and     w2, w20, #0xff          // the cap
    tbz     w20, #8, 3f
    and     w8, w15, #0xff
    cmp     w8, #6                  // sRGB: one step more
    cinc    w2, w2, eq
3:  mov     w8, #32                 // log2 of the sides, rounded up
    sub     w10, w11, #1
    clz     w10, w10
    sub     w10, w8, w10
    sub     w17, w12, #1
    clz     w17, w17
    sub     w17, w8, w17
    cmp     w10, w17
    csel    w4, w10, w17, hi        // longest side
    csel    w8, w17, w10, hi        // shortest side
    sub     w8, w4, w8
    cmp     w8, #2
    b.lo    4f                      // under 4:1
    add     w8, w2, w8              // the cap on the shortest side
    mov     w10, #10
    cmp     w8, w10
    csel    w8, w8, w10, ls         // longest side at most 1024
    cmp     w8, w2
    csel    w2, w8, w2, hi
4:  subs    w0, w4, w2              // levels over the cap
    csel    w0, w0, wzr, gt
    sub     w10, w14, #1
    cmp     w0, w10
    csel    w0, w0, w10, ls         // one level stays at least
    cbz     w0, 9f
    ldr     x8, [x9, #0x70]
    add     x8, x22, x8             // the level offsets
    ldr     x10, [x8]               // level 0's
    mov     x2, #0                  // bytes so far
    mov     w4, #0                  // the level
5:  lsr     w16, w12, w4            // GOB rows
    cmp     w16, #0
    csinc   w16, w16, wzr, ne
    add     w16, w16, w6
    sub     w16, w16, #1
    udiv    w16, w16, w6
    add     w16, w16, #7
    lsr     w16, w16, #3
    mov     w17, w13                // the block height for this level:
6:  cbz     w17, 7f                 // halved while the level fits in half
    mov     w15, #1
    lsl     w15, w15, w17
    lsr     w15, w15, #1
    cmp     w16, w15
    b.hi    7f
    sub     w17, w17, #1
    b       6b
7:  mov     w15, #1                 // whole blocks
    lsl     w15, w15, w17
    sub     w15, w15, #1
    add     w16, w16, w15
    bic     w16, w16, w15
    cmp     w4, w0
    csel    w3, w17, w3, eq         // the first level kept
    lsr     w15, w11, w4            // GOBs across
    cmp     w15, #0
    csinc   w15, w15, wzr, ne
    add     w15, w15, w5
    sub     w15, w15, #1
    udiv    w15, w15, w5
    mul     w15, w15, w7
    add     w15, w15, #63
    lsr     w15, w15, #6
    umull   x15, w15, w16
    lsl     x15, x15, #9            // the level's bytes
    ldr     x17, [x8, w4, uxtw #3]  // where it is
    add     x16, x10, x2
    cmp     x17, x16
    b.ne    8f                      // not where the sizes put it
    cmp     w4, w0
    b.hs    1f
    add     x1, x1, x15             // a level left out
1:  add     x2, x2, x15
    add     w4, w4, #1
    cmp     w4, w14
    b.lo    5b
    ldr     w15, [x9, #0x50]
    cmp     x2, x15
    b.eq    9f
8:  mov     w0, #0                  // the sizes do not add up: full size
    mov     x1, #0
9:  ret

astc:                               // ASTC block width and height
    .byte   4, 4, 5, 4, 5, 5, 6, 5, 6, 6, 8, 5, 8, 6, 8, 8
    .byte   10, 5, 10, 6, 10, 8, 10, 10, 12, 10, 12, 12
    .p2align 2
