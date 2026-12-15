// Fast Fusion: Level of detail. Source of patches/31-lod.ini: run
// scripts/o2n_cave.py on this file after a change.
//
// The engine picks a mesh's detail level in two ways; both rows' choices
// make it pick coarser levels sooner.
//
// 1. Pixel error (single draws and the GPU's auto-LOD culling). Each frame
//    a render queue copies its pass settings into itself (main+0x51080:
//    memcpy of 0xa8 bytes to queue +0x298 at main+0x510e0), among them the
//    script's CRenderPass.autoLodPixelError at queue +0x31c (lodBias +0x318,
//    the small-mesh limits +0x2f0/+0x2f4; the pass constructor and both
//    queue constructors hold the same defaults 0x180 apart). The CPU picker
//    (main+0x45100, for every single draw of a mesh with more than one
//    level) steps to the next level while the level's error over the
//    distance stays under that pixel error over the viewport's width
//    (camera +0x368 - +0x360); 0 means always level 0. The GPU culling of
//    auto-LOD instances (main+0x3cf00, "CullAutoLod") reads the same word.
//    The choices multiply it after the copy (main+0x510e4, x19 the queue):
//    Lower x2, Lowest x4. The copy runs again every frame, so it never
//    grows. A pixel error of 0 stays 0 (the game's "no LOD").
// 2. Distances (instances of a ComInstance in static-LOD mode, drawn by the
//    GPU's "instance_culllod" culling). ComInstance's lodMaxZ (+0xa0, four
//    distances) times its distance multiplier (at least the global one) go
//    to the instance group's four LOD distances (group +0x74) through the
//    setter main+0x3c594, from main+0x77238 and main+0x772d0 (mode 1), the
//    fourth last, by a tail call (main+0x772cc, main+0x77420). The culling
//    shader (instance_culllod, constants c3[9]) gives an instance level 0
//    nearer than the first distance, level 1 nearer than the second, and so
//    on; a distance of 0 ends the list, and past the last one it hands out
//    the next level (4 past the fourth). A level with no mesh draws
//    nothing. The group's levels come from the model's nodes named lod0 to
//    lod3 (main+0x3b680; a model without them has level 0 alone), level L's
//    first mesh at group +0x1e0 + L * 0xa0, and the four distances are set
//    whatever the count: for a model with one level the first distance is
//    where its instances end. The choices take the fourth set: they store
//    it, then scale the first three distances, each only when the level it
//    switches to has a mesh. Lower x0.5, Lowest x0.25. So instances switch
//    to coarser levels sooner and vanish no sooner. An unused distance (0,
//    or 1e10) stays unused when scaled. Near each distance the culling
//    draws both levels: within the group's fade width (+0x68, set from
//    ComInstance +0x9c just before the distances) the shader gives each
//    copy an opposite dither fade (instance +48, 2t and 2 - 2t), which DLSS
//    smooths on the Switch 2 and which shows as dots here, right beside the
//    track once the distances are scaled. The choices also set the width to
//    0.001 (the value this code uses for none), so a level switches at once.
//
// Registers: at main+0x510e4 the copy's memcpy has just returned, so s16,
// s17 and x30 are free (the code is called with bl and does the replaced
// load of x0 itself). At the fourth distance's tail call x0 is the group and
// s0 the distance; the code returns to the caller's caller, as the setter
// would, and uses only registers a call may change (x9-x11, s16, s17).
//
// 00-diagnostics.ini probes the race's mesh levels and pixel error.

//! base = 0x230
//! option = lod:game off Level of detail: Game's choice
//! option = lod:low on Level of detail: Lower
//! option = lod:lowest off Level of detail: Lowest
//! note = lod:low Simpler distant scenery, lighter
//! note = lod:lowest Simplest distant scenery, lightest
//! patch = @lod:low main+0x510e4 0xf94c2660 bl:{err_low} pass copy: pixel error x2
//! patch = @lod:lowest main+0x510e4 0xf94c2660 bl:{err_lowest} pass copy: pixel error x4
//! patch = @lod:low main+0x772cc 0x17ff14b2 b:{dist_low} LOD distances: x0.5 where a coarser level exists
//! patch = @lod:low main+0x77420 0x17ff145d b:{dist_low} LOD distances (mode 1): x0.5 where a coarser level exists
//! patch = @lod:lowest main+0x772cc 0x17ff14b2 b:{dist_lowest} LOD distances: x0.25 where a coarser level exists
//! patch = @lod:lowest main+0x77420 0x17ff145d b:{dist_lowest} LOD distances (mode 1): x0.25 where a coarser level exists

    .text
    .global err_low
    .global err_lowest
    .global dist_low
    .global dist_lowest

    .p2align 4
err_low:
    fmov    s17, #2.0
    b       err
err_lowest:
    fmov    s17, #4.0
err:
    ldr     s16, [x19, #0x31c]      // the queue's pixel error, just copied
    fmul    s16, s16, s17
    str     s16, [x19, #0x31c]
    ldr     x0, [x19, #0x1848]      // the replaced instruction
    ret

dist_low:
    fmov    s17, #0.5
    b       dist
dist_lowest:
    fmov    s17, #0.25
dist:
    str     s0, [x0, #0x80]         // the fourth distance, as the setter would
    mov     x10, #0
1:  add     x11, x0, x10, lsl #2    // distance x10 at x11 + 0x74
    mov     x9, #0xa0
    madd    x9, x10, x9, x0
    ldr     x9, [x9, #0x280]        // level x10 + 1's first mesh (0x1e0 + 0xa0)
    cbz     x9, 2f                  // none: here the instances end, kept
    ldr     s16, [x11, #0x74]
    fmul    s16, s16, s17
    str     s16, [x11, #0x74]
2:  add     x10, x10, #1
    cmp     x10, #3
    b.lt    1b
    ldr     s16, [x0, #0x68]        // the group's fade width (from ComInstance +0x9c)
    mov     w9, #0x126f
    movk    w9, #0x3a83, lsl #16    // 0.001, the game's own "none" in this code
    fmov    s17, w9
    fmin    s16, s16, s17           // a width of 0 stays 0
    str     s16, [x0, #0x68]
    ret
