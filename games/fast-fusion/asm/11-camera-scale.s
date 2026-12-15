// Fast Fusion: the size each camera draws its scene at.
// Source of patches/11-camera-scale.ini: run scripts/o2n_cave.py on this
// file after a change.
//
// A camera (ComCamera) draws its scene into temporary targets of its
// framebuffer's size over its frameBufferScale (camera+0x94 across, +0x98
// down; the scene size is rounded at main+0x6ed54) and then stretches the
// scene to the framebuffer (camera+0xa0: colour at +0x0, its size at
// +0x88; depth at +0x8, its size at +0x8; none: the game's FrameBuffer,
// the picture). The scale also sets the DLSS effect's factor: camera
// +0x94 -> pass +0xd0 -> pass +0x13c -> the effect's renderer +0x2bc, and
// the effect builds its network from the scene's size to the scene's size
// times that factor (method 2 when both are the same, 1 at exactly 3, else
// 0). The runtime stands in for DLSS with a filtered copy or its own
// upscalers (scene_upscale).
//
// The game draws its race at 640x360 with a factor of 3 and its menus at
// 1:1. Here a camera with a DLSS effect that is on (an effect on one of
// its passes, camera +0x138 / +0x140 bytes, each pass's effects at +0xb8 /
// +0xc0 bytes, of type 0x23 at +0x38 with its disable byte +0x34 clear)
// and a scale above 1 (the race) draws at the live scene size (the render
// size, or with dynamic resolution the size the runtime picks for this
// frame), and the DLSS stand-in upscales it to the framebuffer. Its scale
// stays above 1 (1 plus one ulp where the framebuffer is not larger), so
// the next frame still finds it. The menus' 3D views also have a DLSS
// effect, but the game draws them 1:1 and composites them over the menu:
// they keep the game's 1:1 (drawn smaller and scaled up, the composite
// covers the menu), at their framebuffer's size, which
// 12-script-buffers.ini makes the picture's. Any other camera (text,
// layers) draws at the picture, so it stays sharp: its framebuffer's size,
// or at most the picture when its framebuffer is larger.
//
// Only a framebuffer of the size's shape takes a scale (across and down the
// same, so the DLSS factor, which is the scale across, fits both ways);
// others keep the game's own. The factor is raised by 4 ulps: the game
// truncates the scene times the factor to the network's output size, and
// 928 * (1280 / 928) can come out as 1279.9999.
//
// The code runs at the start of the camera's message handler
// (main+0x6ff80: each camera's update and draw), before any of the
// camera's code reads the scale. x0 is the camera and stays. The handler's
// first word, pacibsp, is a no-op on the Switch 1 and is left out. The
// picture's size comes from the two scene_size words in front of the code
// (w9, w10), the live scene size's address from the two data words before
// them; w9..w17 and s16, s17 are free at a call.

//! base = 0x60
//! patch = main+0x6ff80 0xd503237f b:cave+0x58 camera: scene size from the live size
//! scene_size = cave+0x50 0x0 0x0 live.lo camera: live scene size, address low half
//! scene_size = cave+0x54 0x0 0x0 live.hi camera: live scene size, address high half
//! scene_size = cave+0x58 0x0 0x52800009 handheld.w camera: the picture's width in w9
//! scene_size = cave+0x5c 0x0 0x5280000a handheld.h camera: the picture's height in w10
    .text
    .p2align 4
scale:
    // A DLSS effect that is on, on any of the camera's passes.
    ldr     x11, [x0, #0x138]       // the passes: pointers
    ldr     x12, [x0, #0x140]       // their bytes
    add     x12, x11, x12
1:  cmp     x11, x12
    b.hs    picture                 // none: the picture
    ldr     x13, [x11], #8          // a pass
    ldr     x14, [x13, #0xb8]       // its effects: pointers
    ldr     x15, [x13, #0xc0]       // their bytes
    add     x15, x14, x15
2:  cmp     x14, x15
    b.hs    1b
    ldr     x13, [x14], #8          // an effect
    ldr     w16, [x13, #0x38]       // its type
    cmp     w16, #0x23              // DLSS
    b.ne    2b
    ldrb    w16, [x13, #0x34]       // disabled
    cbnz    w16, 2b
    ldr     w16, [x0, #0x94]        // the scale across
    mov     w17, #0x3f800000        // 1.0
    cmp     w16, w17
    b.ls    keep                    // 1:1 (the menus' 3D views): the game's
    ldr     x14, scale - 0x10       // the live scene size's address
    ldr     x14, [x14]              // width in the low half, height in the high
    lsr     x15, x14, #32
    mov     w14, w14
    cbz     w14, keep               // none (cannot happen): the game's scale
    add     w17, w17, #1            // not larger: 1 plus one ulp, still above 1
    fmov    s16, w17
    b       dest
picture:
    mov     w14, w9
    mov     w15, w10
    fmov    s16, #1.0               // not larger: 1
dest:
    // The size the scene is drawn at in w14 x w15, the scale when the
    // framebuffer is not larger in s16.
    ldr     x11, [x0, #0xa0]        // the camera's own FrameBuffer
    cbz     x11, 3f                 // none: the game's FrameBuffer, the picture
    ldp     x12, x13, [x11]         // its colour and depth buffers
    cbz     x12, 4f
    ldp     w12, w13, [x12, #0x88]  // the colour buffer's width and height
    b       5f
4:  cbz     x13, keep
    ldp     w12, w13, [x13, #0x8]   // else the depth buffer's
    b       5f
3:  mov     w12, w9
    mov     w13, w10
5:  mul     w16, w12, w15
    mul     w17, w13, w14
    cmp     w16, w17
    b.ne    keep                    // another shape: the game's scale
    cmp     w12, w14
    b.ls    store                   // not larger: s16
    scvtf   s16, w12
    scvtf   s17, w14
    fdiv    s16, s16, s17
    fmov    w16, s16                // 4 ulps up: the DLSS output is truncated
    add     w16, w16, #4
    fmov    s16, w16
store:
    str     s16, [x0, #0x94]
    str     s16, [x0, #0x98]
keep:
    b       main_6ff84
