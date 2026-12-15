// Donkey Kong Bananza: the size the 3D scene is drawn at.
// Source of patches/50-scene-rate.ini: run scripts/o2n_cave.py on this
// file after a change.
//
// The game draws its 3D scene smaller than the picture and upscales it
// with NDSR (patches/40-upscaling.ini). How much smaller is an upscale
// rate: the scene is the picture over the rate (1.5: 854x480 for
// 1280x720). The rate lives in the NDSR settings, +0xc of the object at
// controller+0xf0 -> +0x270; a rate of 1.0 or less turns NDSR off and
// draws the scene at the picture.
//
// The game's controller (main+0x38db98, run each frame from main+0x38d564
// while bit 2 of controller+0x8 is set) picks the rate. It takes it from
// a preset ("Console", "Handheld", "UltraQuality", "HighQuality", made at
// main+0x6edda4): a fixed rate (preset+0x2c: 1.5 or 1.0), or with the
// preset's dynamic byte (+0x29) a rate from its own GPU load figure, at
// most NdsrUpscaleMaxRate (1.9) and at least NdsrUpscaleMinRate (1.375).
// It then snaps the rate down to an entry of a table the game fills at
// run time (main+0x38df0c: the largest entry at or under the rate, at most
// the maximum at settings+0x8; the table at settings+0x18, at most 9
// floats, its count at +0x24) and stores it.
//
// Here the rate comes from the live scene size (the render size, or with
// dynamic resolution the size the runtime picks for this frame): the
// smallest entry of the game's table at or above the picture over the live
// size, or past the maximum the largest entry at or under it. So the scene
// is drawn at the largest of the game's own sizes that is not larger than
// the chosen size, and the game's snap keeps the entry as it is. (The
// plain picture over the live size would be snapped by the game to a
// larger entry: 1.08 to 1.29 would draw the full 1280x720.) A live size
// equal to the picture gives 1.0 (NDSR off). The game sends the same
// rate to the bloom scale (controller+0x40), so the bloom is sized as for
// the game's own rates. With the table still empty the rate is the picture
// over the live size, 4 ulps up (the game rounds the scene up: 854 for
// 1280 / 1.5). The upscale pass (Bilinear or Bilinear + sharpening: the
// swaps read their input and output rectangles from the game) takes the
// scene to the picture; text and menus stay at the picture. Two hooks:
//
// - main+0x38d558 (the bit 2 test before the controller): the controller
//   runs each frame, when the NDSR settings object exists.
// - main+0x38dbc0 (the controller, after it read the current rate into
//   s9): the rate in s8, then the game's own compare and store
//   (main+0x38de2c: nothing to do when the rate and the NDSR byte stay).
//
// With the flag word at cave+0x118 set, both keep the game's own code (its
// NDSR networks are made for the game's rates). No option sets it: the
// NDSR networks draw blocks over the picture on the Switch 1 and are too
// slow for it.
//
// Registers: x0 = x19 the controller, x20 the preset and x8 the NDSR
// settings at main+0x38dbc0 (s8 and s9 are saved by the controller; the
// code from main+0x38de2c sets x8..x13 and s0..s2 before it reads them), w8
// the controller's flags at main+0x38d558 (read again after); x9..x11, s0,
// s1 are free there.

//! base = 0x120
//! patch = main+0x38d558 0x361000a8 b:{run} NDSR rate: the controller runs each frame
//! patch = main+0x38dbc0 0x39402008 b:cave+0x11c NDSR rate: the game's entry for the live scene size
//! scene_size = cave+0x110 0x0 0x0 live.lo NDSR rate: live scene size, address low half
//! scene_size = cave+0x114 0x0 0x0 live.hi NDSR rate: live scene size, address high half
//! scene_size = cave+0x11c 0x0 0x5280000a handheld.w NDSR rate: the picture's width in w10
    .text
    .p2align 4
rate:
    // Entered at cave+0x11c, which put the picture's width into w10.
    ldr     w9, rate - 0x8          // the flag: the game's own controller
    cbnz    w9, own
    ldr     x9, rate - 0x10         // the live scene size's address
    ldr     x9, [x9]                // width in the low half, height in the high
    mov     w9, w9
    cbz     w9, own                 // none (cannot happen): the game's own
    cmp     w9, w10
    b.hs    one                     // the picture or more: 1.0
    ucvtf   s0, w10
    ucvtf   s1, w9
    fdiv    s0, s0, s1              // the rate asked for
    ldr     s1, [x8, #8]            // the maximum
    ldr     x9, [x8, #24]           // the table
    ldr     w10, [x9, #36]          // its count, at most 9
    mov     w11, #9
    cmp     w10, w11
    csel    w10, w10, w11, ls
    cbz     w10, raw
    ldr     s8, [x9], #4            // entry 0
    fcmp    s8, s0
    b.ge    store                   // at or above the rate
next:
    subs    w10, w10, #1
    b.eq    store                   // the last entry
    ldr     s2, [x9], #4
    fcmp    s2, s1
    b.gt    store                   // over the maximum: the one before
    fmov    s8, s2
    fcmp    s8, s0
    b.lt    next
store:
    b       main_38de2c
raw:
    fmov    w9, s0                  // 4 ulps up: the scene rounds up
    add     w9, w9, #4
    fmov    s8, w9
    b       main_38de2c
one:
    fmov    s8, #1.0
    b       main_38de2c
own:
    ldrb    w8, [x0, #8]            // the replaced instruction
    b       main_38dbc4

run:
    ldr     w9, rate - 0x8
    cbnz    w9, 1f
    ldr     x9, [x20, #240]         // the NDSR settings, as the controller reads them
    cbz     x9, skip
    ldr     x9, [x9, #624]
    cbz     x9, skip
    b       main_38d55c             // run the controller
1:  tbz     w8, #2, skip            // the replaced instruction
    b       main_38d55c
skip:
    b       main_38d56c
