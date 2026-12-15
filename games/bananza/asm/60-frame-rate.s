// Donkey Kong Bananza: the FPS limit through the game's own frame rate.
// Source of patches/60-frame-rate.ini: run scripts/o2n_cave.py on this
// file after a change.
//
// The game picks its own frame rate each frame: the controller at
// main+0x204a18 (the object at framework+0x218, run from main+0x203674
// with VRR off) takes the frame's time, makes it a present interval
// (int(bias at +0x8 + time x 60) + 1), keeps that between the least
// interval at +0x0 and the most at +0x4, steps toward it, and sets the
// window's present interval and the frame rate (60 / interval, at +0x50
// and framework+0xe0). The intervals seen are 1, 2 and 3.
//
// The runtime's FPS limit alone would hold back frames the game made for
// a faster rate. Here the least interval is raised to the one the limit
// asks for (scene_size interval: 60 / fps_limit rounded up, 1 without a
// limit), at most the game's own most, so a limit of 30 runs the game's
// own 30 fps mode. The game still goes slower by itself when its frames
// take longer. One hook:
//
// - main+0x204aa8 (the load of the least and most intervals): the least
//   is at least the word at fps - 4.
//
// Registers: x20 the controller; w8 and w11 take the least and most
// intervals; w9 and w10 are set after (main+0x204ab0, main+0x204ab4).

//! base = 0x5c0
//! patch = main+0x204aa8 0x29402e88 b:{fps} Frame rate: the least interval from the FPS limit
//! scene_size = cave+0x5bc 0x0 0x0 interval Frame rate: the least present interval the FPS limit asks for
    .text
    .p2align 4
fps:
    ldp     w8, w11, [x20]          // the replaced instruction: least, most
    ldr     w9, fps - 4             // the FPS limit's (0: none)
    cmp     w8, w9
    csel    w8, w9, w8, lt
    cmp     w8, w11
    csel    w8, w11, w8, gt         // at most the game's most
    b       main_204aac
