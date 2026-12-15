// Fast Fusion: the light probes' pass at half resolution.
// Source of patches/35-light-probes.ini: run scripts/o2n_cave.py on this
// file after a change.
//
// The light probes (C3dFxDeferredLightprobes, type 0x2d) light the scene
// from the probe atlas: the diffuse and specular light that the sun and
// lamps do not give. Their renderer (main+0x32be0, renderer vtable +0x18;
// x1 the effect) reads C3dFxDeferredLightprobes.res (+0x90, a scale of the
// scene: 1.0 in the race) every frame and has its own path for a scale
// below 1: it draws the probes (the shader's UPSCALE variants) into two
// targets of the scaled size ("lightprobeDiffuse_upscale" and
// "lightprobeSpec_upscale", from the engine's pool of temporary targets),
// then a full-size pass (UPSCALE_APPLY) adds them to the scene with the
// full-size albedo, normals and depth. The race draws the probes at full
// size in two passes split by the stencil (water pixels get one extra term,
// +0x70 into the uniform block's +0x128) with the variant USE_SPEC,
// USE_VISIBILITY (pixel shader 88669d6cc1b80e20, 560 instructions).
//
// Half caps the scale at 0.5 at the renderer's start: the probes' pass
// (UPSCALE,USE_SPEC,USE_VISIBILITY: fa3b55028964022f, 528 instructions)
// has a quarter of the pixels, and the full-size pass after it
// (UPSCALE_APPLY,USE_SPEC: 246a541d29d78c93) has 128 instructions.
// The renderer's first word, pacibsp, is a no-op on the Switch 1 and is
// left out. The scaled pass binds the full-size depth target, so a stencil
// test there would test the wrong pixels; Half takes the renderer's path
// without the water split (main+0x334f4: as for an effect without a water
// stencil) and the scaled pass draws once, without the water term: water
// gets the probes' light of any other surface. The race binds colour
// targets smaller than their depth target already (colour 640x360 with
// depth 1280x720), and deko3d sets the screen scissor to the smallest
// bound target.
//
// The shader file (/shaders/deferred_lightprobe.shdr) has every variant
// these paths ask for (UPSCALE with and without USE_SPEC, SINGLE_DITHER and
// USE_VISIBILITY; UPSCALE_APPLY with and without USE_SPEC); the shader
// pack builds them all.

//! base = 0x300
//! option = gi:game off Indirect lighting: Game's choice
//! option = gi:half on Indirect lighting: Half resolution
//! note = gi:half Blurrier, lighter
//! patch = @gi:half main+0x32be0 0xd503237f b:{probe_half} light probes renderer: at most half size
//! patch = @gi:half main+0x334f4 0x540005a0 b:main+0x335a8 light probes: one pass, no water split

    .text
    .global probe_half

    .p2align 4
probe_half:
    ldr     s16, [x1, #0x90]        // C3dFxDeferredLightprobes.res
    fmov    s17, #0.5
    fcmp    s16, s17
    b.le    1f
    str     s17, [x1, #0x90]
1:  b       main_32be4
