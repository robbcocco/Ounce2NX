// Donkey Kong Bananza: whether the game may drop from 30 to 20 fps.
// Source of patches/65-hold-30.ini: run scripts/o2n_cave.py on this
// file after a change.
//
// The game's present thread (main+0x2041bc) waits until the GPU has done
// the frame, then takes t = now - the end of the last wait for a screen
// image (+0x138). In its 30 fps mode (window +0xa9 == 2) it goes to 20 fps
// when t is over the limit at +0x140 (32.8 ms, main+0x204520); in 20 fps
// mode it goes back only when t is under it and the last image wait took
// more than the value at +0x148 (main+0x204590..0x2045b4).
//
// t holds the frame's CPU part after the image wait and its GPU time. On
// the Switch 1 it is often near or over the 33 ms of a 30 fps frame, so the
// drops to 20 fps are mostly real.
//
// With rate:hold the 30 fps mode stays: main+0x204524 (b.le, keep the
// mode) branches always, and main+0x204518 (b.ne, not in the 30 fps mode)
// goes to main+0x20444c, which sets it. (+0x1e3, the other way to set the
// mode, is only cleared in this function.) The game steps its world by the
// mode's frame time, so a frame over 33 ms is shown a refresh later and the
// game runs slower for it.
//
// The game has a second controller that sets the present interval: the
// one at main+0x204a18 (asm/60-frame-rate.s) makes it int(bias + frame
// time x 60) + 1, between its least and most, so a frame over 33 ms asks
// for 3, so the two branches above alone do not hold 30 fps. With
// rate:hold its interval is 2, or the
// least when that is more (the FPS limit 20), and at most the game's most:
//
// - main+0x204ab8 (the clamp, after the least from the FPS limit in w8 and
//   the most in w11): w10 = that interval, then on at main+0x204ac8.
//   w9 and w11 are set again before they are read.
//! base = 0x6c0
//! option = rate:game on Frame rate mode: Game's choice
//! option = rate:hold off Frame rate mode: Hold 30 fps
//! note = rate:game Drops to 20 fps after a slow frame
//! note = rate:hold Stays at 30 fps; slow scenes run slower
//! patch = @rate:hold main+0x204524 0x540001cd 0x1400000e Frame rate mode: keep 30 fps after a slow frame
//! patch = @rate:hold main+0x204518 0x540003a1 0x54fff9a1 Frame rate mode: back to 30 fps at once
//! patch = @rate:hold main+0x204ab8 0x6b0b015f b:{hold} Frame rate mode: the game's interval controller keeps 30 fps
    .text
    .p2align 4
hold:
    mov     w10, #2                 // 30 fps
    cmp     w10, w8
    csel    w10, w8, w10, lt        // at least the least (the FPS limit)
    cmp     w10, w11
    csel    w10, w11, w10, gt       // at most the game's most
    b       main_204ac8
