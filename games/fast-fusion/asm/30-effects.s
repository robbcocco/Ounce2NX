// Fast Fusion: screen effects the player can turn off or make lighter.
// Source of patches/30-effects.ini: run scripts/o2n_cave.py on this file
// after a change.
//
// The engine draws its screen effects (C3dFx, 0x40 bytes and up: renderer
// at +0x8, priority +0x30, disable byte +0x34, type +0x38, the type's own
// settings from +0x3c) from each render queue's list (queue +0x2c8). The
// queue's draw (main+0x53260, both queue kinds) walks that list and skips
// an effect whose disable byte is set; else it calls its renderer
// (renderer vtable +0x18: renderer, effect, queue). The scripts use the same
// byte ("C3dFx.disable"). The race's effects at 640x360 (passes named by
// their shader files): GTAO (pow, gtao, two bilateral blurs, the second
// writes the occlusion into the blue channel of G-buffer target 3, channel
// mask 0x4), screen-space reflections (trace, uv resolve, six mip blurs,
// apply) and motion blur (a blur into a temporary target, then a copy back
// into the scene).
//
// Off sets the disable byte of the effects of that type at the queue's
// check, so the engine skips them as it skips any effect a script turned
// off; every later loop (the frame's end, the next frame's update) sees
// the byte too. The types (enum C3dFx::k...): GtAo 0x31,
// ScreenspaceReflections 0x1f, Motionblur 0xe.
// - Ambient occlusion Off: the G-buffer's own occlusion stays in that blue
//   channel (the material shaders write their texture's occlusion there),
//   so the lighting reads the material occlusion without the screen-space
//   part. No GTAO pass at all.
// - Screen reflections Off: no screen-space reflections; the lighting's
//   own reflections (light probes, sky) stay.
// - Motion blur Off: the scene is not blurred. The DLSS motion vectors,
//   which the motion blur shader also draws, are the DLSS effect's own
//   pass (34-dlss-motion.ini).
// What each effect's passes write is read only by its own later passes in
// that frame, besides the scene and the blue channel above, so skipping
// them leaves nothing unwritten that another pass reads.
// Volumetric fog has no row for that reason: the transparent draws read
// its 106x59x64 volume.
// The queue's check reads the effect at x1 into w8 (main+0x535dc, and
// main+0x535f4 after a new effect got its renderer); the code below is
// called there instead (bl), returns w8 and leaves every other register
// but x9 alone (x9 and x30 are free there: the loop calls the renderers).
// Each choice sets one word in front of the code; a word is 0 while its
// choice is off, so with every row at the game's choice the check is the
// game's.
//
// Screen reflections Half: the reflections renderer (main+0x2939c; x1 the
// effect) sizes its targets from C3dFxScreenspaceReflections.res (+0x3c, a
// scale of the scene: 1.0 in the race) every frame and has its own path
// for a scale below 1 (no stencil test at full size). Half caps the scale
// at 0.5 at the renderer's start: a quarter of the pixels to trace and
// blur. The renderer's first word, pacibsp, is a no-op on the Switch 1 and
// is left out.

//! base = 0x1d0
//! option = ao:game off Ambient occlusion: Game's choice
//! option = ao:off on Ambient occlusion: Off
//! note = ao:off Flatter shading, lighter
//! option = refl:game off Screen reflections: Game's choice
//! option = refl:half off Screen reflections: Half resolution
//! option = refl:off on Screen reflections: Off
//! note = refl:half Blurrier, lighter
//! note = refl:off Lightest
//! option = mblur:game on Motion blur: Game's choice
//! option = mblur:off off Motion blur: Off
//! note = mblur:off Sharper motion, lighter
//! patch = main+0x535dc 0x3940d028 bl:{fx_skip} effect loop: effects the player turned off
//! patch = main+0x535f4 0x3940d028 bl:{fx_skip} effect loop, new renderer: effects turned off
//! patch = @ao:off cave+0x1c0 0x0 0x1 effects: ambient occlusion off
//! patch = @refl:off cave+0x1c4 0x0 0x1 effects: screen reflections off
//! patch = @mblur:off cave+0x1c8 0x0 0x1 effects: motion blur off
//! patch = @refl:half main+0x2939c 0xd503237f b:{refl_half} reflections renderer: at most half size

    .text
    .global fx_skip
    .global refl_half

    .p2align 4
words_end:                          // the choices' words lie before this
fx_skip:
    ldrb    w8, [x1, #0x34]         // the game's disable byte
    cbnz    w8, 9f
    ldr     w9, [x1, #0x38]         // the effect's type
    cmp     w9, #0x31               // C3dFx::kGtAo
    b.ne    1f
    ldr     w8, words_end - 0x10    // Ambient occlusion: Off
    b       8f
1:  cmp     w9, #0x1f               // C3dFx::kScreenspaceReflections
    b.ne    2f
    ldr     w8, words_end - 0xc     // Screen reflections: Off
    b       8f
2:  cmp     w9, #0xe                // C3dFx::kMotionblur
    b.ne    9f
    ldr     w8, words_end - 0x8     // Motion blur: Off
8:  cbz     w8, 9f
    strb    w8, [x1, #0x34]         // off, as a script turns an effect off
9:  ret

refl_half:
    ldr     s16, [x1, #0x3c]        // C3dFxScreenspaceReflections.res
    fmov    s17, #0.5
    fcmp    s16, s17
    b.le    1f
    str     s17, [x1, #0x3c]
1:  b       main_293a0
