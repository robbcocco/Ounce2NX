// Mewgenics: dynamic resolution, the render scale from the runtime's live
// scene size (o2n/livesize.h).
// Source of patches/21-dynamic-resolution.ini: run scripts/o2n_cave.py on
// this file after a change.
//
// Once a frame the video state's update (main+0xa43ab0, which also paces
// the frame) sizes the picture the game draws: its window's size (1920x1080
// to the game, +0xc10 across) times its render scale, a double at +0xc18,
// and hands that size to the render thread with the frame. The options
// menu changes the scale while the game runs (its setter, main+0xa43650,
// only stores it), so the size may change from one frame to the next.
// Five other places read the scale (main+0xa43878, +0xa4592c, +0xa486d4 and
// two in the settings code); the code stores it back, so they all see this
// frame's.
//
// With dynamic resolution on, the scale becomes the live width over the
// window's width: the render size (1280x720 by default: 0.667, near
// 20-resolution.ini's 0.6875) when the GPU keeps up, down to the floor in
// size_step steps when it does not (1024x576, 0.533, by default). The
// height follows from the window's shape, as in the game. Without dynamic
// resolution nothing here is applied and 20-resolution.ini's scale stays.
//
// The code takes the place of the scale's load (main+0xa43adc, ldr d5,
// [x0, #0xc18]); x0 is the video state and w9 its window width, loaded just
// before. x10, x11 and d7 are free there (the function uses d0..d6). The
// live scene size's address is in the two data words in front of the code.
// Unverified on the console.

//! base = 0x10
//! size_step = 32x18
//! scene_size = main+0xa43adc 0xfd460c05 b:{scale} dyn dyn-res: render scale from the live scene size
//! scene_size = cave+0x8 0x0 0x0 live.lo dyn-res: live scene size, address low half
//! scene_size = cave+0xc 0x0 0x0 live.hi dyn-res: live scene size, address high half
    .text
    .p2align 4
scale:
    ldr     x10, scale - 8          // the live scene size's address
    ldr     x10, [x10]              // width in the low half, height in the high
    mov     w10, w10                // the width
    cbz     w10, keep               // none (cannot happen): the game's scale
    cbz     w9, keep                // no window yet
    scvtf   d5, w10
    scvtf   d7, w9
    fdiv    d5, d5, d7              // live width / window width
    str     d5, [x0, #0xc18]        // for the other readers too
    b       main_a43ae0
keep:
    ldr     d5, [x0, #0xc18]
    b       main_a43ae0
