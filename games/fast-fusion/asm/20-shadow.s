// Fast Fusion: Large shadow map. Source of patches/20-shadow.ini: run
// scripts/o2n_cave.py on this file after a change.
//
// The scenes ask for three 8192x8192 Z16 shadow maps (128 MiB each, 384
// MiB in all, at a race start). The size comes from scene data
// (the shadow pass's w3d::ShadowMapInfo at +0x598, which its constructor
// zeroes), so no instruction holds 8192. w3d::ShadowMap's init at
// main+0x4f528 copies that info into the map and makes the depth texture
// from it (name "ShadowMapDepth"). The code below lowers the info's width
// and height there, in place, before the game reads them: the map, its
// texture and the copy the pass keeps afterwards (+0x5c8, which it compares
// to decide when to make the map again) all get the lower size. Only a side
// above 4096 changes, so smaller shadow maps stay as they are.
//
// Off takes the game's own path for a shadow map with nothing to draw. The
// pass render (main+0x13c4e4) counts the draws it hands its renderer
// (main+0x13aa80, the layer mask at pass+8, and the list at pass+0x148),
// clears the map (main+0x4f448, every frame, before any draw), and with a
// count of 0 resets the renderer instead of drawing (main+0x13ca9c). Off
// makes the count 0 without collecting the draws, so every map stays
// cleared and empty. Every reader still finds a map in the lights' lists
// (the deferred light shadows main+0x3fff4, and main+0x40358, main+0x602a0,
// main+0x2e7c0), and an empty map reads as lit, as in a scene with no
// shadow casters. Every map is made at 64x64 (a few KiB), the menus' 4096
// maps too.
//
// Off also leaves out the deferred light's shadow passes, which then change
// nothing. The deferred light (main+0x3ed54) calls main+0x3f280 for a light
// with shadow maps: it binds G-buffer target 3 and draws one full-screen
// pass per map (deferred_shadow, main+0x3fff4; the race draws four, depth
// bounds per cascade) that writes the shadow term into the target's alpha
// with a Min blend (colour and alpha, factors One). Its pixel shader
// (e4ec7cfa85582eb7) writes a 3x3-tap PCF of shadow compares weighted to
// 1/144, plus the cube of a cascade-edge fade that is never negative, with
// the compare reference clamped below 1.0 (min(z, 1) less 9e-5). On a
// cleared map every compare passes, so each pass writes at
// least 1.0 and the Min keeps what the G-buffer wrote. Off goes from
// main+0x3f350 (the start of the map loop; x19, x20, x21, x28 and the list
// at sp+0x10 are set before it) to main+0x3f574: the end of the function
// stays, with the barrier (order fragments, invalidate textures) that the
// deferred light's reads of target 3 need after GTAO's blur wrote it, and
// the shadow reprojection (main+0x3f6ec, when the light asks for it; not in
// the race), which reads the same target 3 as after passes that change
// nothing.
//
// x0 is the map, x1 the info. The init's first word, pacibsp, is a no-op on
// the Switch 1 and is left out; its matching return is a plain ret here.
// Only w9 and w10 are used, which the init overwrites before reading.

//! base = 0x0
//! option = shadow:full off Large shadow map: 8192 (the game's)
//! option = shadow:half off Large shadow map: 4096
//! option = shadow:small off Large shadow map: 2048
//! option = shadow:eighth off Large shadow map: 1024
//! option = shadow:tiny off Large shadow map: 512
//! option = shadow:off on Large shadow map: Off
//! patch = @shadow:half main+0x4f528 0xd503237f b:{e_half} shadow map init: at most 4096
//! patch = @shadow:small main+0x4f528 0xd503237f b:{e_small} shadow map init: at most 2048
//! patch = @shadow:eighth main+0x4f528 0xd503237f b:{e_eighth} shadow map init: at most 1024
//! patch = @shadow:tiny main+0x4f528 0xd503237f b:{e_tiny} shadow map init: at most 512
//! patch = @shadow:off main+0x4f528 0xd503237f b:{e_off} shadow map init: 64x64
//! patch = @shadow:off main+0x13c9c4 0xb9400a68 0x2a1f03f5 shadow pass off: no draws counted
//! patch = @shadow:off main+0x13c9c8 0x34000628 b:main+0x13c9f4 shadow pass off: clear, then the empty-map path
//! patch = @shadow:off main+0x3f350 0xf94076a8 b:main+0x3f574 deferred light: no shadow passes, barrier kept
//! note = shadow:full Uses ~384 MiB
//! note = shadow:half Saves ~288 MiB, coarser shadows
//! note = shadow:small Saves ~360 MiB, coarser shadows
//! note = shadow:eighth Saves ~378 MiB, even coarser shadows
//! note = shadow:tiny Saves ~382 MiB, coarsest shadows
//! note = shadow:off Saves ~384 MiB, no shadows

    .text
    .global e_half
    .global e_small
    .global e_eighth
    .global e_tiny
    .global e_off

    .p2align 4
e_half:
    mov     w10, #4096
    b       lower
e_small:
    mov     w10, #2048
    b       lower
e_eighth:
    mov     w10, #1024
    b       lower
e_tiny:
    mov     w10, #512
lower:
    ldr     w9, [x1]
    cmp     w9, #4096
    b.ls    1f
    str     w10, [x1]
1:
    ldr     w9, [x1, #4]
    cmp     w9, #4096
    b.ls    2f
    str     w10, [x1, #4]
2:
    b       main_4f52c
e_off:
    mov     w10, #64
    str     w10, [x1]
    str     w10, [x1, #4]
    b       main_4f52c
