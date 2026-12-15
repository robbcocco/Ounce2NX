// Fast Fusion: Volumetric fog. Source of patches/32-volumetric-fog.ini:
// run scripts/o2n_cave.py on this file after a change.
//
// The race's fog effect (C3dFxVolumetricFog, type 0x26) fills a 3D volume
// each frame in a compute pass (shader volumetricfog: 14x8 groups, each
// lane walks one column of the volume) and the scene and the transparent
// draws read it. The volume is froxels across
// (C3dFxVolumetricFog.froxels, +0x3c: 106 in the race, about a sixth of
// the 640x360 render width, an eighteenth of the 1920 the game was made
// for), froxels times the target's height over its width down (59), and
// steps deep (C3dFxVolumetricFog.steps, +0x40: 64). The renderer
// (main+0x2e7c0, x1 the effect; its only caller main+0x2e6e8, the fog
// renderer's draw) makes the two volumes (this frame's and the last one,
// for reprojection) from those fields, and makes them again when froxels
// changes; nothing else reads the two fields. The scene's apply pass and
// the transparent draws take the volume's size from the volume itself, so
// they follow.
//
// Lower caps froxels at 64 and steps at 32 at the renderer's start, before
// it compares or makes anything: a volume of 64x36x32, 3.4 times fewer
// cells, each column half as long. The fog gets coarser, most of all where
// light shafts cross it. The renderer's first word, pacibsp, is a no-op on
// the Switch 1 and is left out; w9 is free at a function's start.

//! base = 0x2b0
//! option = vfog:game off Volumetric fog: Game's choice
//! option = vfog:low on Volumetric fog: Lower
//! note = vfog:low Coarser fog, lighter
//! patch = @vfog:low main+0x2e7c0 0xd503237f b:{fog_low} fog renderer: at most 64 across, 32 deep

    .text
    .global fog_low

    .p2align 4
fog_low:
    ldr     w9, [x1, #0x3c]         // C3dFxVolumetricFog.froxels
    cmp     w9, #64
    b.le    1f
    mov     w9, #64
    str     w9, [x1, #0x3c]
1:  ldr     w9, [x1, #0x40]         // C3dFxVolumetricFog.steps
    cmp     w9, #32
    b.le    2f
    mov     w9, #32
    str     w9, [x1, #0x40]
2:  b       main_2e7c4
