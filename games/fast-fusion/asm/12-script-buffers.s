// Fast Fusion: the buffers the scripts make. Source of
// patches/12-script-buffers.ini: run scripts/o2n_cave.py on this file
// after a change.
//
// The scripts (romfs scripts/scripts.vma) make their buffers through two
// bindings: main+0x19f9d4 hands a gfx::ColorBufferInfo to the colour
// buffer maker (main+0x1080b0), main+0x19fa24 a gfx::DepthBufferInfo to the
// depth buffer maker (main+0x108170). Each info starts with its size
// (width | height << 32), which the maker copies into the buffer
// (main+0xf5b40, main+0xf6db0). The scripts set 1920x1080, the Switch 2's
// screen, on the framebuffers they give their cameras (the main menu's and
// the race's: their DLSS output and their depth), over the default that
// 10-render-size.ini already changes. Here a size of exactly 1920x1080 or
// 3840x2160 becomes the picture's size, in the info itself, before the
// maker reads it; every other size (shadow maps, lookup tables, smaller
// effect targets) stays. The game's own code keeps its fixed sizes
// (10-render-size.ini lists them).
//
// Each binding also has a getter that hands the scripts the maker's own
// address for a direct call (main+0x19fa18, main+0x19fa68, the third
// field of the binding table's entries): it hands out the entry here
// instead, so a direct call takes the same path.
//
// The two calls branch here with bl, and a direct call comes with blr, so
// x30 is the caller's return address, and the code ends in a plain branch
// to the maker. x0 is the info and stays. The picture's size comes from
// the two scene_size words in front of the code (w9, w10); w9..w13 are
// free at a call.

//! base = 0x160
//! patch = main+0x19f9f8 0x97fda1ae bl:{colour} script colour buffer: 1920x1080 becomes the picture
//! patch = main+0x19fa48 0x97fda1ca bl:{depth} script depth buffer: 1920x1080 becomes the picture
//! patch = main+0x19fa1c 0x10b434a0 b:{get_colour} script colour buffer getter: hands out the entry here
//! patch = main+0x19fa6c 0x10b43820 b:{get_depth} script depth buffer getter: hands out the entry here
//! scene_size = cave+0x158 0x0 0x52800009 handheld.w script buffers: the picture's width in w9
//! scene_size = cave+0x15c 0x0 0x5280000a handheld.h script buffers: the picture's height in w10
    .text
    .global colour
    .global depth
    .global get_colour
    .global get_depth
    .p2align 4
size:
    // From the two words in front: w9 x w10 the picture. w13: 1 colour, 0 depth.
    ldr     x11, [x0]               // the info's size
    mov     x12, #0x780             // 1920x1080
    movk    x12, #0x438, lsl #32
    cmp     x11, x12
    b.eq    1f
    mov     x12, #0xf00             // 3840x2160
    movk    x12, #0x870, lsl #32
    cmp     x11, x12
    b.ne    2f
1:  mov     w11, w9
    orr     x11, x11, x10, lsl #32
    str     x11, [x0]
2:  cbz     w13, 3f
    b       main_1080b0             // the colour buffer maker
3:  b       main_108170             // the depth buffer maker
colour:
c_entry:
    mov     w13, #1
    b       size - 8
depth:
d_entry:
    mov     w13, #0
    b       size - 8
get_colour:
    adr     x0, c_entry         // the colour entry above
    ret
get_depth:
    adr     x0, d_entry         // the depth entry above
    ret
