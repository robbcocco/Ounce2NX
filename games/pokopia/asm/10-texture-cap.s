// Pokopia: the texture size cap. Source of patches/10-texture-cap.ini: run
// scripts/o2n_cave.py on this file after a change.
//
// The game's texture loader (main+0x1797ac0, x1 = the G1T texture header,
// x4 = its extended header or 0, w3 = the caller's cap as log2 of the
// longest side) leaves out the levels above a size cap for every texture
// with two or more levels. Each resource's properties overwrite the callers'
// cap with their own (none, 0x7fffffff), and without a cap the game ran out
// of memory between the menu and the world (run 30, 18 November). At both
// places the loader reads that cap (main+0x1797bf4, main+0x1797c08: "mov
// w8,#0x7fffffff", then "cmp w3,w8"), the code here sets w3 and goes on
// where the loader cuts the chain (main+0x1797c14). w0 (the levels left out
// so far), x1 and x4 stay; w8..w14 are free there.
//
// The cap is the Texture detail row's: 128 (the default), 256 or 512 on
// the longest side, or Full, the game's own code (no cap). The textures
// with levels of a world scene took 99 MiB at 128, and about
// 420 MiB were free in the world. 256 needs about three times as much: it
// ran, slower and with less memory free. 512 (about 900 MiB)
// and Full (about 2.9 GB) most likely run out of memory. They are choices
// for the player, never the default.
//
// Two steps between them: "256 colour" (BC1 and BC7 at 256, the rest at
// 128, about 215 MiB) and "512 colour" (BC1 and BC7 at 512, the rest at
// 256, about 635 MiB). The estimates scale the measured 99 MiB by the
// first texture of each of the game's G1T files. BC1 (G1T format 0x60)
// and BC7 (0x66) hold most of the game's colour pictures: of 250 random
// textures of each, from 7 and 8 files, colour pictures held 71% (BC1)
// and 61% (BC7) of the bytes this step adds, grey or one-channel ones
// (masks, grey pictures) the rest. BC5 (0x64) holds normal maps (three of
// four samples), BC4 (0x63) one-channel masks, BC6H (0x65) HDR sky
// pictures (decoded 10 December). Two exceptions to the cap cost little
// memory:
// - Uncompressed RGBA8 textures (G1T format 0x0a) get at least 512. The
//   game keeps its world textures block-compressed. Of its files with an
//   RGBA8 texture with levels first, 17 are the sky's (sets of four
//   2048x256 cloud strips, 1024x1024 sky domes, 512x512 star sprites, a
//   horizon gradient) and 18 hold grey effect masks (smoke puffs, a
//   sparkle, ripple lines; four of 2048x2048, one of them cloud-shaped
//   blobs). A world frame held 16 RGBA8 textures with
//   levels: at most 19 MiB with this rule, 1 MiB at 128. All of them at
//   once: about 50 MiB more.
// - A texture 4:1 or longer gets the cap on its shortest side, its longest
//   side at most 1024. A cap on the longest side cut the cloud strips
//   16 times each way to 128x16; each sky cloud was then 5 by 3 texels,
//   blocky on screen in draw dumps. Now
//   1024x128 at most; the runtime's Texture size setting may cut them
//   further (512 on the longest side by default). Twelve other textures
//   with levels are this long; together under 1 MiB.
// The caller's cap stays when it is smaller.

//! base = 0xb80
//! option = texcap:full off Texture detail: Full
//! option = texcap:512 off Texture detail: 512
//! option = texcap:512c off Texture detail: 512 colour
//! option = texcap:256 off Texture detail: 256
//! option = texcap:256c off Texture detail: 256 colour
//! option = texcap:128 on Texture detail: 128
//! note = texcap:full The game's own sizes, most memory
//! note = texcap:512 Sharper, much more memory
//! note = texcap:512c Colour textures at 512, the rest at 256
//! note = texcap:256 Sharper, more memory
//! note = texcap:256c Colour textures at 256, the rest at 128
//! note = texcap:128 Least memory
//! patch = @texcap:128 main+0x1797bf4 0x12b00008 b:{cap128} texture cap 128 (skip 0 path)
//! patch = @texcap:128 main+0x1797c08 0x12b00008 b:{cap128} texture cap 128 (skip path)
//! patch = @texcap:256 main+0x1797bf4 0x12b00008 b:{cap256} texture cap 256 (skip 0 path)
//! patch = @texcap:256 main+0x1797c08 0x12b00008 b:{cap256} texture cap 256 (skip path)
//! patch = @texcap:512 main+0x1797bf4 0x12b00008 b:{cap512} texture cap 512 (skip 0 path)
//! patch = @texcap:512 main+0x1797c08 0x12b00008 b:{cap512} texture cap 512 (skip path)
//! patch = @texcap:256c main+0x1797bf4 0x12b00008 b:{cap256c} texture cap 256 colour (skip 0 path)
//! patch = @texcap:256c main+0x1797c08 0x12b00008 b:{cap256c} texture cap 256 colour (skip path)
//! patch = @texcap:512c main+0x1797bf4 0x12b00008 b:{cap512c} texture cap 512 colour (skip 0 path)
//! patch = @texcap:512c main+0x1797c08 0x12b00008 b:{cap512c} texture cap 512 colour (skip path)

    .text
    .global cap128
    .global cap256
    .global cap512
    .global cap256c
    .global cap512c
    .p2align 4
cap128:
    mov     w14, #7                 // log2 of the row's cap
    b       cap
cap256:
    mov     w14, #8
    b       cap
cap256c:
    mov     w14, #0x107             // 128, BC1 and BC7 one step more (bit 8)
    b       cap
cap512c:
    mov     w14, #0x108             // 256, BC1 and BC7 one step more
    b       cap
cap512:
    mov     w14, #9
cap:
    ldr     w8, [x1]                // header: levels, format, log2 size
    cbz     x4, 1f
    ldp     w9, w10, [x4, #0xc]     // extended header: width, height
    sub     w9, w9, #1              // log2 rounded up, as the loader does
    sub     w10, w10, #1
    clz     w9, w9
    clz     w10, w10
    mov     w11, #32
    sub     w9, w11, w9
    sub     w10, w11, w10
    b       2f
1:  ubfx    w9, w8, #16, #4         // log2 width
    ubfx    w10, w8, #20, #4        // log2 height
2:  ubfx    w11, w8, #8, #8         // G1T format
    tbz     w14, #8, 5f             // a colour step:
    and     w14, w14, #0xff
    mov     w12, #0x66
    cmp     w11, #0x60              // BC1
    ccmp    w11, w12, #4, ne        // or BC7
    cinc    w14, w14, eq            // one step more
5:  cmp     w11, #0x0a              // RGBA8: at least 512
    b.ne    3f
    mov     w12, #9
    cmp     w14, w12
    csel    w14, w14, w12, hs
3:  cmp     w9, w10
    csel    w11, w9, w10, hi        // longest side
    csel    w12, w10, w9, hi        // shortest side
    sub     w13, w11, w12           // log2 of the aspect
    cmp     w13, #2
    b.lo    4f                      // under 4:1
    add     w13, w14, w13           // the cap on the shortest side
    mov     w12, #10
    cmp     w13, w12
    csel    w13, w13, w12, ls       // longest side at most 1024
    cmp     w13, w14
    csel    w14, w13, w14, hi
4:  cmp     w3, w14
    csel    w3, w3, w14, lo         // the caller's cap when smaller
    b       main_1797c14
