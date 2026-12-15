// Fast Fusion: present gate, full game speed at 30 shown frames a second.
// Source of patches/40-present-gate.ini: run scripts/o2n_cave.py on this
// file after a change.
//
// The game steps its logic once per frame with a fixed 1/60 s: its frame
// timer's rate (+0x60, 60.0) never changes, and the scripts' ScaleFloat and
// ScaleInt scale by it, not by the frame time. Below 60 frames a second the
// race runs slow.
//
// The engine has its own frame skip (CGameEngine::SetFrameSkip, enum
// shn::eFrameskipType: none, odd, gpu, cpuGpu, cpuGpuDelta; the main script
// sets none at start). Each frame the frame timer (main+0xfaad0, x19 the
// timer, its flags at +0x68: bit 0 run the logic, bit 1 draw) sets bit 1 by
// the skip type: none draws every frame, odd every second one, the others
// when the frame time allows. The main loop (main+0xf05a0) runs the logic
// in every frame; only for the frames with bit 1 set it calls the engine's
// frame end (engine vtable +0x40, main+0x11ff34: the submit and present,
// main+0x1211c0, then the next frame's start with its swap interval,
// main+0x120ce0), on the same thread as the timer. The scripts ask
// CGameEngine::isFrameSkipped() (main+0xefefc: bit 1 clear), which follows
// the gate's choice; the submit (main+0x1211c0) tests bit 0, which the gate
// leaves as the game set it. The skip type (+0x64) stays none, so a script
// that asks GetFrameSkip (main+0xeff18) sees none where the engine's own
// odd mode would show odd. The frame timer's profiler (timer +0x90,
// vtable +0x98) runs in every frame, and the runtime keeps GPU timestamps
// in frames not shown.
//
// The present gate takes that bit: at the timer's store of the flags
// (main+0xfac74, w8 the flags) the game's choice goes into w9, the gate's
// instruction stores it in a spare word of the timer's own stack frame
// (sp + 40, unused by the function), the runtime sets w9 before it runs
// (1 for 1 frame in k, else 0), and the gate's choice becomes bit 1. The
// replaced instructions go on in the cave. The runtime holds each shown
// frame for the k refreshes it ends, so the logic runs 60 steps a second
// while 60 / k frames are shown. max2: the FPS limit row offers Off, 30
// and 60, as for the other game with a gate.
//
// w9 is free here: the function's last use of it is before main+0xfac70.

//! base = 0x2e0
//! patch = main+0xfac70 0xbd401e60 0x53010509 frame timer: the game's draw choice into w9
//! patch = main+0xfac74 0xb9006a68 0x3900a3e9 frame timer: the present gate's place (w9)
//! patch = main+0xfac78 0xbd001a60 0x331f0128 frame timer: the gate's choice into the draw bit
//! patch = main+0xfac7c 0x1e281800 b:{gate_rest} frame timer: the replaced instructions
//! present_gate = main+0xfac74 0x3900a3e9 w9 max2 frame timer: draw this frame (bit 1 of +0x68)

    .text
    .global gate_rest

    .p2align 4
gate_rest:
    ldr     s0, [x19, #0x1c]        // the replaced instructions:
    str     w8, [x19, #0x68]        // the flags, with the gate's draw bit
    str     s0, [x19, #0x18]
    fdiv    s0, s0, s8
    b       main_fac80
