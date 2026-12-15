// Donkey Kong Bananza: the Level of detail row (as Fast Fusion's): how near
// the voxel terrain and the models turn coarser. Source of
// patches/75-terrain-lod.ini: run scripts/o2n_cave.py on this file after
// a change.
//
// Terrain. The voxel terrain has two coarser meshes. Each chunk (16 voxels
// a side) takes the first from Lod1Dist voxels away and the second from
// Lod2Dist: a scan each frame (main+0x511660 and its twin main+0x511e00)
// measures the chunk's centre to the camera and asks for a coarser mesh to
// be built and shown. The mesh object built at main+0x172e28 keeps the
// values at +0x100 (Lod1Dist), +0x104 (Lod1Value), +0x11c (Lod2Dist) and
// +0x120 (Lod2Value): from the voxel actor's VoxelMeshLodParam file
// (Voxel/VoxelMeshLodParam/*.bgyml) when it has one, else from constants
// (200, 180, 420, 1000, the Default file's too). Island: Lod2Dist 400;
// StormLevel 150 and 300; ExtraLargeFruit 300 and 700; InvalidLod2 and
// InvalidLodAll turn the meshes off with a distance of 999999.
//
// The hook sits where the file and the constants meet, after the four
// values are stored (main+0x1730dc, ldp w8, w9, [x19, #0x58], x19 the mesh
// object), and scales both distances there.
// No s register is live there (up to the next call, which may change them
// all). A distance of 999999 stays off: halved it is still past the
// world.
//
// The scan only picks a coarser mesh while the mesh object's byte +0xe2
// (distance LOD) is set. The constructor sets +0xe0, +0xe1 and +0xe3 to
// "has a renderer and 64 chunks or more" and then clears +0xe2
// (main+0x1731d8, strb wzr, [x19, #0xe2]); the game sets it only through
// main+0x1aabf0c and main+0x1aabf20 (from one scene state, main+0x14cc298).
// In stage play it calls neither, so the terrain's distance LOD stays off
// and no distance changes anything. With Lower and Lowest that store is
// left out: +0xe2 keeps +0xe0, as main+0x1aabf20
// (back to the object's default) sets it. The coarser meshes are built on
// the game's job threads, as when the game turns it on itself.
//
// The terrain is most of a stage frame's vertex load, shadow map passes
// included. A chunk draws its one current mesh in every pass, so the
// shadow passes get the coarser meshes too.
//
// Models. A model with more than one level picks it in one of two ways.
// With a distance pick (ModelInfo LodCalcType 1, main+0x1908178) it steps
// every 50 units (the 50.0 at main+0x1908138, times the level + 1), and
// past the last step it takes its coarsest level; 25 and 12.5 halve and
// quarter the steps, and nothing is hidden sooner. The other pick compares
// the model's size on screen against thresholds made when it is set up
// (main+0x26350c, scale read at main+0x2636a4) and when the game's LOD
// scale changes (main+0x38ee8c, at main+0x38f084). It is left alone: the
// same scale also makes a last value (at +0x60 of the model's LOD set, for
// some models) whose use is not known, and a model may be hidden past it
// (docs/game-options.md, Level of detail, step 3).

// With Lower, the second scan (main+0x511e00) switches chunk levels by
// distance; the first (main+0x511660) finds no object with LOD on.
//! base = 0x680
//! option = lod:game on Level of detail: Game's choice
//! option = lod:low off Level of detail: Lower
//! option = lod:lowest off Level of detail: Lowest
//! note = lod:low Coarser terrain and models from half the distance
//! note = lod:lowest Coarser terrain and models from a quarter of the distance
//! patch = @lod:low main+0x1730dc 0x294b2668 b:{terrain_half} Terrain: coarser meshes from half the distance
//! patch = @lod:lowest main+0x1730dc 0x294b2668 b:{terrain_quarter} Terrain: coarser meshes from a quarter of the distance
//! patch = @lod:low main+0x1731d8 0x39038a7f 0xd503201f Terrain: distance LOD on (the game's default for the object)
//! patch = @lod:lowest main+0x1731d8 0x39038a7f 0xd503201f Terrain: distance LOD on (the game's default for the object)
//! patch = @lod:low main+0x1908138 0x52a84909 0x52a83909 Models: distance levels every 25 units, not 50
//! patch = @lod:lowest main+0x1908138 0x52a84909 0x52a82909 Models: distance levels every 12.5 units, not 50
    .text
    .p2align 4
terrain_half:
    fmov    s1, #0.5
    b       terrain
terrain_quarter:
    fmov    s1, #0.25
terrain:
    ldr     s0, [x19, #0x100]       // Lod1Dist
    fmul    s0, s0, s1
    str     s0, [x19, #0x100]
    ldr     s0, [x19, #0x11c]       // Lod2Dist
    fmul    s0, s0, s1
    str     s0, [x19, #0x11c]
    ldp     w8, w9, [x19, #0x58]    // the replaced instruction
    b       main_1730e0

