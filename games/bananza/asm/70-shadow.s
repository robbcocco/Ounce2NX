// Donkey Kong Bananza: the shadow map size (the Shadow map row, as the
// other titles'). Source of patches/70-shadow.ini: run scripts/o2n_cave.py
// on this file after a change.
//
// The sun's shadow map ("shadow_map_depth") is a two-layer depth texture.
// The game sizes it each frame from the 3D size, for each view: factor =
// the view's width / 1920 or its height / 1080, the larger one; width =
// factor x a base size, at most the base, at least 32, rounded up to 8;
// height the same. The sizes go to the view's entry (+0x3d8 width, +0x3f8
// height), where the map's creation (main+0x332bf0) reads them. Two places
// do this:
//
// - main+0x8186c, the bases at +0x1868 and +0x1888 of the graphics
//   settings (both set from the quality preset's word at +0x10,
//   main+0x38e598, and read at main+0x818c8): the sun's map (made from
//   main+0x32f3b0), 1368 with a 1280-wide 3D, so the base is 2048;
// - main+0x32f4c0, once per view of each light in a list, the bases at
//   light+0x190 and +0x194 (the maps made from main+0x32f5c4; taken when
//   a flag at +0x4f0 of the settings is set, not seen in play).
//
// The labels give the sizes at a 1280x720 3D, the largest Render
// resolution: 1368, 688 and 344 (on the Switch 2's 1920x1080 the base
// itself, 2048). The map follows the Render resolution and the dynamic
// resolution below that: at the default 960x540 (which draws 931x524) the
// three choices give 1000, 496 and 248.
//
// One hook in each place, on fmul s1, s0, s2 (factor x base width,
// main+0x81918 and main+0x32f548): the factor is scaled by 1/2 or 1/4
// first, so the width and the height (the next fmul reads s0 again) both
// shrink. s1 is free there: the replaced instruction writes it.
//
// Off takes the game's own path for a shadow pass with nothing to draw.
// Each map layer (one per cascade) is a render pass of its own, pass 1 to
// 4. The view's pass setup (main+0x89210) sets up every pass of the frame
// through main+0x89940; for the cascades a loop from main+0x892c4 asks for
// passes 1 to N (N = cascades, entry+0x228), and main+0x89940 marks a pass
// as ready (its bit at +0x1140 + pass x 0xd0 of the view) only when the
// culling found draws for it, and can hand the recording of those draws to
// worker jobs. The view's frame start (main+0x85148) clears those bits
// every frame, and the pass draw (main+0xfd438) draws nothing for a pass
// whose bit is clear. Off goes from main+0x892bc (the loop's entry test)
// to main+0x892e4 (where the loop ends; x21 is set again next): passes 1
// to 4 are never set up, so no draws are recorded and none are drawn. The
// map is still made, bound and cleared as before: per cascade main+0x32f6ec
// calls main+0x32f8d8, which binds the layer and clears it to depth 1.0
// (main+0x33ebe0 with 0x100: ClearDepthStencil), then the draw callback
// (main+0xfd3b0 -> main+0xfd438), which now finds the pass empty. The maps
// of the light list (main+0x32f26c, flag +0x4f0, not seen in play) use
// the same callback and passes, so they stay empty too. The lighting still
// reads the sun map through the shadow prepass (main+0x332268, the
// screen-space shadow buffer the deferred shading reads) and the frame's
// shadow uniforms; with every texel at 1.0 every depth compare should pass
// and read as lit, as in a scene with no shadow casters. The prepass stays:
// it writes its own buffer, which nothing else would write. Off keeps the
// maps at the 344 choice's size (a quarter): the game's smallest map,
// 32x32, froze the console when the first stage loaded.

//! base = 0x600
//! option = shadow:full off Shadow map: 1368 (the game's)
//! option = shadow:half off Shadow map: 688
//! option = shadow:small off Shadow map: 344
//! option = shadow:off on Shadow map: Off
//! note = shadow:half Coarser shadows
//! note = shadow:small Even coarser shadows
//! note = shadow:off Disables shadows
//! patch = @shadow:half main+0x81918 0x1e220801 b:{half1} Shadow map: half the game's size
//! patch = @shadow:half main+0x32f548 0x1e220801 b:{half2} Shadow map: half the game's size (lights)
//! patch = @shadow:small main+0x81918 0x1e220801 b:{small1} Shadow map: a quarter of the game's size
//! patch = @shadow:small main+0x32f548 0x1e220801 b:{small2} Shadow map: a quarter of the game's size (lights)
//! patch = @shadow:off main+0x81918 0x1e220801 b:{small1} Shadow map off: a quarter of the game's size
//! patch = @shadow:off main+0x32f548 0x1e220801 b:{small2} Shadow map off: a quarter of the game's size (lights)
//! patch = @shadow:off main+0x892bc 0x5400014b b:main+0x892e4 Shadow map off: no cascade passes set up
    .text
    .p2align 4
half1:
    fmov    s1, #0.5
    b       scale1
small1:
    fmov    s1, #0.25
scale1:
    fmul    s0, s0, s1              // the factor, smaller
    fmul    s1, s0, s2              // the replaced instruction
    b       main_8191c

half2:
    fmov    s1, #0.5
    b       scale2
small2:
    fmov    s1, #0.25
scale2:
    fmul    s0, s0, s1
    fmul    s1, s0, s2
    b       main_32f54c
