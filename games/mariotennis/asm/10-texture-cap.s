// Mario Tennis Fever: the texture size cap (the Texture detail row, as
// Pokopia's and Fast Fusion's). Source of patches/10-texture-cap.ini: run
// scripts/o2n_cave.py on this file after a change.
//
// The game's textures are BNTX files (nn::gfx, the Switch 2's "Ounc"
// platform block) packed inside its own containers. Two loaders take one
// out with the container's getter, nro0+0x12384e8 (archive handle, entry,
// size out): it unpacks the entry into a new buffer from the game's heap
// (alignment from the archive, 4 KiB here) and returns it. The loader then
// relocates the file (nro0+0x2279c), puts a GPU pool (CPU invisible) over
// the BRTD block's data and makes each texture at its level 0 offset in
// it. The buffer stays as long as the textures, freed with the game's heap
// (the object at nro0+0x175ec90's address, +0x50).
//
// The runtime's Texture size row leaves out larger levels after the
// textures are made and gives most of their memory back, not all: at 512,
// 1027 MiB were left out and 673 MiB given back. Here the
// levels above the cap leave the file before the game sees it.
//
// The getter's four calls for textures (nro0+0x11b63c0, +0x11b6a94 and
// +0x11b6cb4 in the .ntex loader, +0x120f0a0 in the shared texture cache,
// which hashes the file after) come here instead. After the getter, a
// BNTX file has each texture's kept levels moved down (the first kept at
// the texture's alignment), its level offsets, width, height, level count,
// size and the block height of its new first level changed, the data block
// padded to whole 4 KiB pages, the relocation table moved after it, and
// the sizes in the header, the data block and the table's section of the
// data changed. The file then moves into a buffer of its new size from the
// same heap and the getter's buffer is freed; with no memory for it, the
// file stays in the getter's buffer. Any file that is not as expected
// (not a BNTX of this layout, relocated, textures out of order or not
// where their sizes put them) is left as it is.
//
// A texture keeps its full size unless it is 2D, one layer, block-linear
// with a packaged layout, with two or more levels, in BC1 to BC5, BC7 or
// ASTC, and its levels' sizes (block-linear, the layout's block height,
// smaller for small levels) add up to its size, each level where the sum
// puts it. Real Switch 2 BNTX files (3000 of another game's) all add up.
// BC6H (HDR) and uncompressed textures keep their full size, as in Fast
// Fusion.
//
// The cap is the row's: 128, 256 or 512 on the longest side, or Full (the
// game's own code). The default is 512 colour: colour textures at 512, the
// rest at 256 (512 alone: the look of the play setup's Texture size 512,
// without the memory that setting cannot give back).
// A run at 512 (with Texture size 512) left the runtime 95 MiB
// of larger levels to leave out, against 310 to 900 MiB in earlier runs
// of that length, and peaked at 2173 MiB of process memory, against 2400
// to 2930. "256 colour" and
// "512 colour" give the sRGB formats one step more. A texture 4:1 or
// longer gets the cap on its shortest side, its longest side at most 1024.
//
// The calls come through a veneer the runtime adds (ldr:ro places nro0 far
// from the cave), so x30 is the call site's return address: nro0's base is
// x30 less the site's offset + 4, and the getter and the heap are found
// from it.

//! base = 0x0
//! option = texcap:full off Texture detail: Full
//! option = texcap:512 off Texture detail: 512
//! option = texcap:512c on Texture detail: 512 colour
//! option = texcap:256 off Texture detail: 256
//! option = texcap:256c off Texture detail: 256 colour
//! option = texcap:128 off Texture detail: 128
//! note = texcap:full The game's own sizes, most memory
//! note = texcap:512 Sharper, much more memory
//! note = texcap:512c Colour textures at 512, the rest at 256
//! note = texcap:256 Sharper, more memory
//! note = texcap:256c Colour textures at 256, the rest at 128
//! note = texcap:128 Least memory
//! patch = @texcap:128 nro0+0x11b63c0 0x9402084a bl:{c128a} texture cap 128
//! patch = @texcap:128 nro0+0x11b6a94 0x94020695 bl:{c128b} texture cap 128
//! patch = @texcap:128 nro0+0x11b6cb4 0x9402060d bl:{c128c} texture cap 128
//! patch = @texcap:128 nro0+0x120f0a0 0x9400a512 bl:{c128d} texture cap 128
//! patch = @texcap:256 nro0+0x11b63c0 0x9402084a bl:{c256a} texture cap 256
//! patch = @texcap:256 nro0+0x11b6a94 0x94020695 bl:{c256b} texture cap 256
//! patch = @texcap:256 nro0+0x11b6cb4 0x9402060d bl:{c256c} texture cap 256
//! patch = @texcap:256 nro0+0x120f0a0 0x9400a512 bl:{c256d} texture cap 256
//! patch = @texcap:256c nro0+0x11b63c0 0x9402084a bl:{c256ca} texture cap 256 colour
//! patch = @texcap:256c nro0+0x11b6a94 0x94020695 bl:{c256cb} texture cap 256 colour
//! patch = @texcap:256c nro0+0x11b6cb4 0x9402060d bl:{c256cc} texture cap 256 colour
//! patch = @texcap:256c nro0+0x120f0a0 0x9400a512 bl:{c256cd} texture cap 256 colour
//! patch = @texcap:512c nro0+0x11b63c0 0x9402084a bl:{c512ca} texture cap 512 colour
//! patch = @texcap:512c nro0+0x11b6a94 0x94020695 bl:{c512cb} texture cap 512 colour
//! patch = @texcap:512c nro0+0x11b6cb4 0x9402060d bl:{c512cc} texture cap 512 colour
//! patch = @texcap:512c nro0+0x120f0a0 0x9400a512 bl:{c512cd} texture cap 512 colour
//! patch = @texcap:512 nro0+0x11b63c0 0x9402084a bl:{c512a} texture cap 512
//! patch = @texcap:512 nro0+0x11b6a94 0x94020695 bl:{c512b} texture cap 512
//! patch = @texcap:512 nro0+0x11b6cb4 0x9402060d bl:{c512c} texture cap 512
//! patch = @texcap:512 nro0+0x120f0a0 0x9400a512 bl:{c512d} texture cap 512

    .text
    .p2align 4

// One entry per cap and call site: w17 the cap (log2; bit 8: the sRGB
// formats one step more), then the site's stub.
    .macro  entry name, cap, site
    .global \name
\name:
    mov     w17, #\cap
    b       \site
    .endm
    entry   c128a, 7, sa
    entry   c128b, 7, sb
    entry   c128c, 7, sc
    entry   c128d, 7, sd
    entry   c256a, 8, sa
    entry   c256b, 8, sb
    entry   c256c, 8, sc
    entry   c256d, 8, sd
    entry   c256ca, 0x107, sa
    entry   c256cb, 0x107, sb
    entry   c256cc, 0x107, sc
    entry   c256cd, 0x107, sd
    entry   c512ca, 0x108, sa
    entry   c512cb, 0x108, sb
    entry   c512cc, 0x108, sc
    entry   c512cd, 0x108, sd
    entry   c512a, 9, sa
    entry   c512b, 9, sb
    entry   c512c, 9, sc
    entry   c512d, 9, sd

// x16 = nro0's base: x30 less the call's offset + 4.
sa: movz    x16, #0x63c4            // nro0+0x11b63c0
    movk    x16, #0x11b, lsl #16
    b       site
sb: movz    x16, #0x6a98            // nro0+0x11b6a94
    movk    x16, #0x11b, lsl #16
    b       site
sc: movz    x16, #0x6cb8            // nro0+0x11b6cb4
    movk    x16, #0x11b, lsl #16
    b       site
sd: movz    x16, #0xf0a4            // nro0+0x120f0a0
    movk    x16, #0x120, lsl #16
site:
    sub     x16, x30, x16

// The getter's arguments in x0..x2 (archive handle, entry, size out or 0),
// the cap in w17, nro0's base in x16. Returns as the getter does: the file
// or 0, its size in the size out.
    stp     x29, x30, [sp, #-0x70]!
    mov     x29, sp
    stp     x19, x20, [sp, #0x10]
    stp     x21, x22, [sp, #0x20]
    stp     x23, x24, [sp, #0x30]
    stp     x25, x26, [sp, #0x40]
    stp     x27, x28, [sp, #0x50]
    mov     x19, x0                 // the archive handle
    mov     w20, w17                // the cap
    mov     x21, x2                 // the caller's size out
    mov     x24, x16                // nro0
    str     xzr, [sp, #0x60]
    add     x2, sp, #0x60           // the size, always
    movz    x9, #0x84e8             // nro0+0x12384e8: the getter
    movk    x9, #0x123, lsl #16
    add     x9, x24, x9
    blr     x9
    cbz     x0, out                 // no file: as the getter
    mov     x22, x0                 // the file
    ldr     x23, [sp, #0x60]        // its size

// The header: a little-endian BNTX of the Ounc platform, not relocated, its
// data block (BRTD) and relocation table (_RLT) where it says.
    cmp     x23, #0x60
    b.lo    keep
    ldr     x9, [x22]
    movz    x10, #0x4e42            // "BNTX\0\0\0\0"
    movk    x10, #0x5854, lsl #16
    cmp     x9, x10
    b.ne    keep
    ldr     w9, [x22, #0x20]
    movz    w10, #0x754f            // "Ounc"
    movk    w10, #0x636e, lsl #16
    cmp     w9, w10
    b.ne    keep
    ldrh    w9, [x22, #0xc]
    mov     w10, #0xfeff
    cmp     w9, w10
    b.ne    keep
    ldrh    w9, [x22, #0x14]
    tbnz    w9, #0, keep            // relocated
    ldp     w10, w11, [x22, #0x18]  // _RLT, the file's size
    cmp     x11, x23
    b.hi    keep
    add     x9, x10, #0x10
    cmp     x9, x11
    b.hi    keep
    add     x13, x22, x10
    ldr     w9, [x13]
    movz    w12, #0x525f            // "_RLT"
    movk    w12, #0x544c, lsl #16
    cmp     w9, w12
    b.ne    keep
    ldr     w9, [x13, #4]           // its place
    cmp     w9, w10
    b.ne    keep
    ldr     w9, [x13, #8]           // its sections
    cmp     w9, #16
    b.hi    keep
    mov     w12, #0x18
    umaddl  x9, w9, w12, x10
    add     x9, x9, #0x10
    cmp     x9, x11
    b.hi    keep
    ldr     x12, [x22, #0x30]       // BRTD
    add     x9, x12, #0x10
    cmp     x9, x10
    b.hi    keep
    ldr     w9, [x22, x12]
    movz    w13, #0x5242            // "BRTD"
    movk    w13, #0x4454, lsl #16
    cmp     w9, w13
    b.ne    keep
    add     x9, x22, x12
    ldr     w13, [x9, #8]           // its size: up to _RLT
    add     x13, x12, x13
    cmp     x13, x10
    b.ne    keep
    ldr     w26, [x22, #0x24]       // textures
    cbz     w26, keep
    cmp     w26, #0x400
    b.hi    keep
    ldr     x9, [x22, #0x28]        // their BRTI offsets
    add     x13, x9, x26, lsl #3
    cmp     x13, x12
    b.hi    keep
    add     x25, x22, x9

// Pass 1: every texture's BRTI before BRTD, its data in order at its
// alignment, before _RLT; any levels to leave out (x23).
    add     x28, x12, #0x10         // where the data goes so far
    mov     x27, #0
    mov     x23, #0
1:  ldr     x12, [x22, #0x30]
    ldr     x9, [x25, x27, lsl #3]
    add     x13, x9, #0xa0
    cmp     x13, x12
    b.hi    keep
    ldr     w13, [x22, x9]
    movz    w14, #0x5242            // "BRTI"
    movk    w14, #0x4954, lsl #16
    cmp     w13, w14
    b.ne    keep
    add     x9, x22, x9
    ldrh    w13, [x9, #0x16]        // levels
    cbz     w13, keep
    cmp     w13, #16
    b.hi    keep
    ldr     x14, [x9, #0x70]        // the level offsets
    add     x15, x14, x13, lsl #3
    cmp     x15, x12
    b.hi    keep
    ldr     x14, [x22, x14]         // level 0's
    ldr     w15, [x9, #0x54]        // the alignment, a power of two
    cmp     w15, #0
    csinc   w15, w15, wzr, ne
    sub     w16, w15, #1
    tst     w15, w16
    b.ne    keep
    add     x17, x28, x16
    bic     x17, x17, x16
    cmp     x14, x17
    b.ne    keep
    ldr     w15, [x9, #0x50]        // the size
    add     x28, x14, x15
    ldr     w16, [x22, #0x18]
    cmp     x28, x16
    b.hi    keep
    bl      plan
    orr     x23, x23, x0
    add     x27, x27, #1
    cmp     x27, x26
    b.lo    1b
    cbz     x23, keep               // nothing to leave out
    ldr     x12, [x22, #0x30]       // the data: whole 4 KiB pages to _RLT
    add     x12, x12, #0x10
    sub     x13, x28, x12
    add     x13, x13, #0xfff
    and     x13, x13, #~0xfff
    add     x13, x12, x13
    ldr     w16, [x22, #0x18]
    cmp     x13, x16
    b.ne    keep

// Pass 2: each texture's kept levels move down to the next place at its
// alignment, with its record changed.
    mov     x28, x12                // where the data goes so far
    mov     x27, #0
2:  ldr     x9, [x25, x27, lsl #3]
    add     x9, x22, x9
    bl      plan                    // w0 levels out, x1 their bytes, w3 block height
    ldr     w15, [x9, #0x54]
    cmp     w15, #0
    csinc   w15, w15, wzr, ne
    sub     w15, w15, #1
    add     x10, x28, x15
    bic     x10, x10, x15           // the new place
    ldr     w11, [x9, #0x50]
    sub     x11, x11, x1            // bytes kept
    ldr     x12, [x9, #0x70]
    add     x12, x22, x12           // the level offsets
    ldr     x13, [x12, w0, uxtw #3] // where the kept ones start
    ldrh    w14, [x9, #0x16]        // levels
    mov     w15, #0
3:  add     w16, w15, w0            // offset k: that of k + out, moved; the rest the new place
    mov     x17, x10
    cmp     w16, w14
    b.hs    4f
    ldr     x17, [x12, w16, uxtw #3]
    sub     x17, x17, x13
    add     x17, x17, x10
4:  str     x17, [x12, w15, uxtw #3]
    add     w15, w15, #1
    cmp     w15, w14
    b.lo    3b
    cbz     w0, 5f
    sub     w14, w14, w0
    strh    w14, [x9, #0x16]        // levels
    ldp     w15, w16, [x9, #0x24]   // width, height >> out, at least 1
    lsr     w15, w15, w0
    cmp     w15, #0
    csinc   w15, w15, wzr, ne
    lsr     w16, w16, w0
    cmp     w16, #0
    csinc   w16, w16, wzr, ne
    stp     w15, w16, [x9, #0x24]
    ldrb    w15, [x9, #0x34]        // the layout's block height
    and     w15, w15, #0xf0
    orr     w15, w15, w3
    strb    w15, [x9, #0x34]
    str     w11, [x9, #0x50]        // the size
5:  add     x0, x22, x10
    add     x1, x22, x13
    mov     x2, x11
    bl      copy
    add     x28, x10, x11
    add     x27, x27, #1
    cmp     x27, x26
    b.lo    2b

// The data block to whole 4 KiB pages (zeros), _RLT after it, the sizes.
    ldr     x12, [x22, #0x30]       // BRTD
    add     x13, x12, #0x10
    sub     x14, x28, x13
    add     x14, x14, #0xfff
    and     x14, x14, #~0xfff
    add     x14, x13, x14           // the new _RLT place
6:  cmp     x28, x14
    b.hs    7f
    strb    wzr, [x22, x28]
    add     x28, x28, #1
    b       6b
7:  ldp     w15, w16, [x22, #0x18]  // _RLT, the file's size
    sub     x16, x16, x15           // _RLT's size
    add     x0, x22, x14
    add     x1, x22, x15
    mov     x2, x16
    bl      copy
    sub     w15, w14, w12           // BRTD's size
    add     x13, x22, x12
    str     w15, [x13, #8]
    str     w14, [x22, #0x18]
    add     x23, x14, x16           // the file's size
    str     w23, [x22, #0x1c]
    add     x13, x22, x14
    str     w14, [x13, #4]          // _RLT's place
    ldr     w0, [x13, #8]
    add     x13, x13, #0x10
8:  cbz     w0, 9f                  // the section of BRTD: its size
    ldr     w1, [x13, #8]
    cmp     w1, w12
    b.ne    10f
    str     w15, [x13, #12]
10: add     x13, x13, #0x18
    sub     w0, w0, #1
    b       8b

// A buffer of the new size from the game's heap, with the getter's
// alignment; the getter's freed. None: the file stays where it is.
9:  movz    x9, #0xec90             // nro0+0x175ec90: the heap's address
    movk    x9, #0x175, lsl #16
    ldr     x0, [x24, x9]
    mov     x1, x23
    ldr     x9, [x19]               // the archive: +0xc its alignment
    ldrsw   x2, [x9, #0xc]
    ldr     x9, [x0]
    ldr     x9, [x9, #0x48]
    blr     x9                      // allocate (heap, size, alignment)
    cbz     x0, done
    mov     x25, x0
    mov     x1, x22
    mov     x2, x23
    bl      copy
    movz    x9, #0xec90
    movk    x9, #0x175, lsl #16
    ldr     x0, [x24, x9]
    mov     x1, x22
    ldr     x9, [x0]
    ldr     x9, [x9, #0x50]
    blr     x9                      // free (heap, the getter's buffer)
    mov     x22, x25
    b       done

keep:
    ldr     x23, [sp, #0x60]        // the getter's size
done:
    cbz     x21, 11f
    str     x23, [x21]
11: mov     x0, x22
out:
    ldp     x19, x20, [sp, #0x10]
    ldp     x21, x22, [sp, #0x20]
    ldp     x23, x24, [sp, #0x30]
    ldp     x25, x26, [sp, #0x40]
    ldp     x27, x28, [sp, #0x50]
    ldp     x29, x30, [sp], #0x70
    ret

// copy(x0 to, x1 from, x2 bytes), forward (to <= from when they overlap).
// Uses x0..x2, x4, x5.
copy:
    cmp     x2, #16
    b.lo    2f
1:  ldp     x4, x5, [x1], #16
    stp     x4, x5, [x0], #16
    sub     x2, x2, #16
    cmp     x2, #16
    b.hs    1b
2:  cbz     x2, 3f
    ldrb    w4, [x1], #1
    strb    w4, [x0], #1
    sub     x2, x2, #1
    b       2b
3:  ret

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
