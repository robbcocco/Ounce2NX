// Mario Tennis Fever: a match at full game speed with fewer pictures a
// second, every picture shown. Source of patches/80-frame-steps.ini: run
// scripts/o2n_cave.py on this file after a change.
//
// The game steps its logic once per frame, a fixed 1/60 s. The present gate
// (patches/70-present-gate.ini) keeps the speed by running frames that are
// not shown: a whole frame of logic and of recorded drawing for each. Here
// a match does it the cheap way: one frame per picture, and the game's
// update runs several times inside it (include/o2n/pgate.h, frame steps).
//
// The frame end function (nro0+0x11f82a0) starts with the update: it walks
// the tree of game nodes from the root (nro0+0x1254740 updates a node, then
// its children, and returns the node after it). That call (nro0+0x11f82e4)
// comes here instead.
//
// A play frame is a frame end called by the tick function (it returns to
// nro0+0x11fa408) that the match's play loop called (the tick returns to
// nro0+0xfeb1ec), with no online session (the pointer at nro0+0x19151d8 is
// 0, or its byte +0x80 is). So is one of the end-of-match routine's waits
// (nro0+0x101e360: the play loop calls it at nro0+0xfeb510 when a match is
// over; it counts the match in the players' records, then runs "Game, Set
// and Match", the results and the menu after them, with its own waits and
// those of the functions it calls). Those frames are found up the chain of
// frame records: one of the next 16 returns to nro0+0xfeb514. The walk
// stops where a record does not lie above the one before, within 1 MiB.
// The match node runs in those frames too (the winners' poses), so it
// takes the steps; the routine itself runs once a frame, so its own counts
// of frames take longer. Menus, the pause menu, the loops before a match
// and online matches are not play frames: they keep the present gate.
//
// So do the entrance cutscenes, unless the match node is one of the root's
// children then. A cutscene's loop (nro0+0x1058680, every cutscene the
// match function plays before its play loop) runs the cutscene at its time
// t (vtable +0x18, then +0x38), calls the tick, then takes the cutscene's
// speed (+0x40) for the game's two speed words and the particle rate and
// moves t by it (rounded when the speed is whole), until t reaches the
// cutscene's length. Events in the cutscene fire at their exact t, so no
// t may be passed over. The loop's tick call (nro0+0x10588c4) comes here
// (cut_tick): its frame record keeps the cutscene, the address of t and the
// length, and the tick's frame record points to it. A frame end under it is
// a cutscene frame: each extra step runs the match node's update as in a
// play frame, then the loop's own step after a tick and the cutscene at the
// new t (cut_step). The last step, the whole tree, is the frame the loop
// called the tick for. Extra steps stop before t would reach the length
// less 1: the loop's own call runs the cutscene there (its blend loop,
// below) and ends it. The loop's pause and skip checks run once a frame,
// after the tick.
//
// The cutscene's update (nro0+0x1058f40) at the frame before its last (the
// whole part of t is the length, vtable +0x20, less 1) runs a loop of its
// own frames when the cutscene asks for it (byte +0x92): it reads
// entrance/court/<court>/dof.bin and blends the depth of field over the
// file's first int of frames, n (140 in the game; half that with byte
// +0x94). Frame i sets up a 30-frame fade at i = n - 2, sets flags on
// render items at i = 1 (one of the loop's two paths), blends the depth of
// field by i, takes 1 from a clock (a float that the frame end adds 1 to
// once a frame, nro0+0x11f8454: it stands still meanwhile) and calls the
// tick. Its two tick calls (nro0+0x105b338, 0x105b570) come here
// (dof_tick): the frame record keeps the loop's i (w19) and n (w24), and
// the loop goes on from the i the frame end leaves there. A frame end
// under it is a blend frame: each extra step runs the match node's update
// as in a play frame, then the loop's i goes up by one; the clock stays (no
// frame end runs in an extra step). No extra step runs frame 1 or n - 2:
// frame 0 and the frames from n - 3 on take one step. A blend loop takes
// steps only when the cutscene loop's own update call started it (the
// update returns to nro0+0x10588ac), as the cutscene's extra steps stop
// before it.
//
// This code asks the runtime at the frame_steps hook, a nop at nro0+0xe0
// that it calls with x9 set (include/o2n/pgate.h; without the runtime the
// nop leaves x9 as it is, which reads as one step):
//  - a play frame begins (x9 = 1): the answer is its steps k, or 0 for a
//    frame the present gate began as not shown. That frame stays the
//    gate's: one step, as any other frame;
//  - any other frame begins (x9 = 2 << 32, the low half where it comes
//    from: see one): one step;
//  - the effect step and the screen layouts' animation ask for the steps
//    of the frame in progress (x9 = 1 << 32).
// The runtime's present gate shows the frame after each play frame, so
// every play frame is shown. This code writes none of the game's option
// bits: the half-rate flag stays as patches/70-present-gate.ini has it.
//
// In a play frame the update of the match's nodes runs k - 1 times before
// the walk of the whole tree: each child of the root whose class is the
// match node's (nro0+0x174d0b8), with its children. The other nodes run
// once.
//
//  - The pads' "pressed", "released" and "repeat" words (six pads at
//    nro0+0x3ed09f0, 0x170 bytes each: +0xc, +0x10, +0x14 and +0x1c, +0x20,
//    +0x24) are zero during the extra steps and back for the walk, so a
//    press is seen once. The game reads the pads once per frame end, after
//    the update.
//  - The game's frame number (nro0+0x3ece3b4) goes up by one at the end of
//    each frame end. Its lowest bit picks one of two buffers in places, so
//    every step of a frame sees the same lowest bit and the next frame the
//    other, as at 60 frames a second. Its value is also a clock (blinking,
//    colour cycles, "every 8 frames"), so it follows the steps: between two
//    steps it stays or goes up by 2. With an even k the frame takes k + 1
//    from an even number and k - 1 from an odd one: every even number is
//    seen once.
//  - The camera notes the frame number it last ran in and starts afresh
//    when that is not the one before (nro0+0x10e87c0, the note at
//    nro0+0x3e9ee90). After each step, a note of that step becomes "the
//    number before the next step's".
//  - The frame end's clock: near its end (nro0+0x11f8454, nro0+0x11a7ccc)
//    the frame end calls nro0+0x1296a1c on an object: nro0+0x175ec98 holds
//    the address of a pointer G, and the object is **(G + 0x10). It adds 1
//    to a float at +0x7fe0 (whole
//    frames, back to the start at 2^20; scrolling textures read it) and,
//    with an option bit, moves a timed sway by its own frame counter. After
//    each extra step it runs once more (clock_step), so they keep the game's
//    speed. Not in a blend frame: there the clock stands still.
//
// The effect (particle) step runs once per frame, from a job, with the rate
// the match step left in the effect manager (float +0xea4). Its call
// (nro0+0x1189abc) comes here: the rate times the frame's steps for the
// call, then the game's value back.
//
// The screen layouts (score panels, gauges; root children of the class at
// nro0+0x1758690) run once per frame too: their update also lays the panes
// out and takes room in buffers that are made for one update a frame. Their
// animations move in it by a speed per update (nro0+0x11ce260: for each
// animation, the speed in s9, a call that asks whether the animation is
// empty, then frame += s9 * factor). That call (nro0+0x11ce348) comes here:
// s9 times the frame's steps, then the game's function.
//
// The calls come through a veneer the runtime adds (ldr:ro places nro0 far
// from the cave), so x30 is the call site's return address and nro0's base
// is x30 less that.

//! base = 0x800
//! patch = nro0+0x11f82e4 0x94017117 bl:{frame_end} frame end: the update, several steps in a play frame
//! patch = nro0+0x1189abc 0x97ffe5a9 bl:{effects} effect step: the rate of a play frame's steps
//! patch = nro0+0x11ce348 0x97ba42e9 bl:{layout_anim} layout animation: the speed of a play frame's steps
//! patch = nro0+0x10588c4 0x94068687 bl:{cut_tick} cutscene loop: the tick, the cutscene kept for it
//! patch = nro0+0x105b338 0x94067bea bl:{dof_tick} blend loop: the tick, the loop's frame kept for it
//! patch = nro0+0x105b570 0x94067b5c bl:{dof_tick2} blend loop, other path: the tick, the loop's frame kept for it
//! patch = nro0+0xe4 0xd503201f 0xd65f03c0 steps hook: ret
//! frame_steps = nro0+0xe0 0xd503201f x9 max4 the steps of a play frame

    .text
    .p2align 4

// x0 = the root node, x29 = the frame end's frame record. Returns as the
// node update does (the frame end does not use it).
    .global frame_end
frame_end:
    sub     sp, sp, #0xf0           // 0x60 of registers, 0x90 of pad words
    stp     x29, x30, [sp]
    stp     x19, x20, [sp, #0x10]
    stp     x21, x22, [sp, #0x20]
    stp     x23, x24, [sp, #0x30]
    stp     x25, x26, [sp, #0x40]
    stp     x27, x28, [sp, #0x50]
    mov     x9, x29                 // the frame end's frame record
    mov     x29, sp
    mov     x19, x0                 // the root node
    movz    x16, #0x82e8            // nro0+0x11f82e8: where this returns to
    movk    x16, #0x11f, lsl #16
    sub     x20, x30, x16           // nro0
    add     x21, x20, #0xe0         // nro0+0xe0: nop (the hook), ret
    movz    x27, #0x4740            // nro0+0x1254740: update a node and its children
    movk    x27, #0x125, lsl #16
    add     x27, x20, x27
    mov     x28, #0                 // not a cutscene frame

// A play frame?
    ldr     x10, [x9, #8]           // the frame end's return address
    movz    x11, #0xa408            // nro0+0x11fa408: in the tick function
    movk    x11, #0x11f, lsl #16
    add     x11, x20, x11
    cmp     x10, x11
    b.ne    one
    ldr     x9, [x9]                // the tick function's frame record
    ldr     x10, [x9, #8]           // its return address
    adr     x11, cut_ret            // in cut_tick: a cutscene frame
    cmp     x10, x11
    b.ne    .Lblendf
    ldr     x28, [x9]               // cut_tick's frame record: the cutscene
    b       2f
.Lblendf:
    adr     x11, dof_ret            // in dof_tick: a blend frame
    cmp     x10, x11
    b.ne    .Lplay
    ldr     x28, [x9]               // dof_tick's frame record
    ldr     x10, [x28]              // the update's frame record (the loop's)
    ldr     x10, [x10, #8]          // its return address
    movz    x11, #0x88ac            // nro0+0x10588ac: in the cutscene loop
    movk    x11, #0x105, lsl #16
    add     x11, x20, x11
    cmp     x10, x11
    b.ne    one                     // started in an extra step: one step
    orr     x28, x28, #1            // the low bit: a blend frame
    b       2f
.Lplay:
    movz    x11, #0xb1ec            // nro0+0xfeb1ec: in the match's play loop
    movk    x11, #0xfe, lsl #16
    add     x11, x20, x11
    cmp     x10, x11
    b.eq    2f
    add     x11, x11, #0x328        // nro0+0xfeb514: after the end-of-match routine
    mov     w12, #16                // at most 16 frame records up
3:  ldr     x13, [x9]               // the caller's frame record
    cmp     x13, x9
    b.ls    one                     // the chain ends, or does not go up the stack
    sub     x14, x13, x9
    cmp     x14, #0x100, lsl #12
    b.hi    one                     // more than 1 MiB up: not a frame record
    mov     x9, x13
    ldr     x10, [x9, #8]
    cmp     x10, x11
    b.eq    2f
    subs    w12, w12, #1
    b.ne    3b
    b       one
2:  movz    x10, #0x51d8            // nro0+0x19151d8: the online session
    movk    x10, #0x191, lsl #16
    ldr     x10, [x20, x10]
    cbz     x10, 1f
    ldrb    w10, [x10, #0x80]
    cbnz    w10, one                // an online match
1:
    movz    x26, #0xd0b8            // nro0+0x174d0b8: the match node's class
    movk    x26, #0x174, lsl #16
    add     x26, x20, x26
    cbz     x28, .Lask
    // A cutscene or blend frame: several steps only with the match node
    // among the root's children (the extra steps run it).
    ldr     x0, [x19, #0x18]        // the root's first child
.Lfind:
    cbz     x0, one
    ldr     x10, [x0]               // its class
    cmp     x10, x26
    b.eq    .Lask
    ldr     x0, [x0, #0x10]         // the node after it
    b       .Lfind

// The steps: the runtime writes x9 at the hook.
.Lask:
    mov     x9, #1                  // a frame begins that can take several steps
    blr     x21
    and     w9, w9, #0xff
    cbz     w9, last                // a frame the present gate did not show
    mov     w10, #4
    cmp     w9, w10
    csel    w9, w9, w10, ls         // at most 4
    subs    w22, w9, #1             // the extra steps
    b.eq    last
    cbz     x28, .Lsteps
    tbnz    x28, #0, .Lblend
    // A cutscene frame: extra step j runs the cutscene at t + j * speed,
    // which must stay below its length less 1, where the loop's own call
    // runs it (j = 1 to w22).
    ldr     x0, [x28, #0x10]        // the cutscene
    ldr     x8, [x0]
    ldr     x8, [x8, #0x40]
    blr     x8                      // s0: its speed
    ldr     x10, [x28, #0x18]
    ldr     s1, [x10]               // its time t
    ldr     s2, [x28, #0x20]        // its length
    fmov    s4, #1.0
    fsub    s2, s2, s4              // less 1
.Lroom:
    ucvtf   s3, w22
    fmadd   s3, s3, s0, s1          // t + w22 * speed
    fcmp    s3, s2
    b.lt    .Lsteps
    subs    w22, w22, #1
    b.ne    .Lroom
    b       last                    // its last frames: one step

// A blend frame: extra step j runs the loop's frame i + j, which must stay
// below n - 2 (the fade's frame), and none runs frame 1 (the flags): frame
// 0 takes one step. The loop ends when i reaches n exactly.
.Lblend:
    sub     x10, x28, #1            // dof_tick's frame record
    ldp     w11, w12, [x10, #0x10]  // i, n
    cbz     w11, last               // frame 0
    sub     w12, w12, #3            // n - 3: the last frame an extra step runs
    subs    w12, w12, w11           // the room, n - 3 - i
    b.le    last
    cmp     w22, w12
    csel    w22, w22, w12, ls       // at most the room

.Lsteps:
    movz    x24, #0xe3b4            // nro0+0x3ece3b4: the frame number
    movk    x24, #0x3ec, lsl #16
    add     x24, x20, x24
    movz    x25, #0xee90            // nro0+0x3e9ee90: the camera's note of it
    movk    x25, #0x3e9, lsl #16
    add     x25, x20, x25
    // The last w23 steps of the frame come after a frame number 2 higher:
    // half the extra steps, rounded up from an even number, down from an
    // odd one.
    ldr     w10, [x24]
    mvn     w11, w10
    and     w11, w11, #1
    add     w11, w22, w11
    lsr     w23, w11, #1

    // The pads' edge words: kept, and zero for the extra steps.
    movz    x11, #0x09f0            // nro0+0x3ed09f0: the six pads
    movk    x11, #0x3ed, lsl #16
    add     x11, x20, x11
    add     x10, sp, #0x60
    mov     w12, #6
2:  ldp     w13, w14, [x11, #0xc]
    ldr     w15, [x11, #0x14]
    stp     w13, w14, [x10]
    str     w15, [x10, #8]
    ldp     w13, w14, [x11, #0x1c]
    ldr     w15, [x11, #0x24]
    stp     w13, w14, [x10, #0xc]
    str     w15, [x10, #0x14]
    str     wzr, [x11, #0xc]
    stp     wzr, wzr, [x11, #0x10]
    str     wzr, [x11, #0x1c]
    stp     wzr, wzr, [x11, #0x20]
    add     x10, x10, #0x18
    add     x11, x11, #0x170
    subs    w12, w12, #1
    b.ne    2b

// One extra step: the root's children of the match node's class, each with
// its children. w22 counts the steps still to come after it, the walk
// included.
step:
    ldr     x0, [x19, #0x18]        // the root's first child
3:  cbz     x0, 5f
    ldr     x10, [x0]               // its class
    cmp     x10, x26
    b.ne    4f
    blr     x27                     // returns the node after it
    b       3b
4:  ldr     x0, [x0, #0x10]         // the node after it
    b       3b
5:  ldr     w10, [x24]              // this step's frame number
    mov     w11, w10
    cmp     w22, w23
    b.hi    6f
    add     w11, w10, #2            // the next step's
    str     w11, [x24]
6:  ldr     w12, [x25]
    cmp     w12, w10
    b.ne    7f                      // the camera did not run in this step
    sub     w12, w11, #1
    str     w12, [x25]
7:  tbnz    x28, #0, 10f            // a blend frame: the clock stands still
    bl      clock_step              // the frame end's clock, for this step
    cbz     x28, 9f
    bl      cut_step                // a cutscene frame: the cutscene's own step
    b       9f
10: sub     x10, x28, #1            // a blend frame: the loop's next frame
    ldr     w11, [x10, #0x10]
    add     w11, w11, #1
    str     w11, [x10, #0x10]
9:  subs    w22, w22, #1
    b.ne    step

    // The pads' edge words back.
    movz    x11, #0x09f0
    movk    x11, #0x3ed, lsl #16
    add     x11, x20, x11
    add     x10, sp, #0x60
    mov     w12, #6
8:  ldp     w13, w14, [x10]
    ldr     w15, [x10, #8]
    stp     w13, w14, [x11, #0xc]
    str     w15, [x11, #0x14]
    ldp     w13, w14, [x10, #0xc]
    ldr     w15, [x10, #0x14]
    stp     w13, w14, [x11, #0x1c]
    str     w15, [x11, #0x24]
    add     x10, x10, #0x18
    add     x11, x11, #0x170
    subs    w12, w12, #1
    b.ne    8b
    b       last

// Not a play frame: one step, and the runtime is told, with where the frame
// comes from in the low half: the tick's caller when the tick called the
// frame end (for cut_tick and dof_tick, the game's call they stand for),
// else the frame end's caller (an offset in nro0). The frame pacing report
// counts these frames by it.
one:
    ldr     x10, [sp]               // the frame end's frame record
    ldr     x9, [x10, #8]           // its return address
    movz    x11, #0xa408            // nro0+0x11fa408: in the tick function
    movk    x11, #0x11f, lsl #16
    add     x11, x20, x11
    cmp     x9, x11
    b.ne    1f
    ldr     x10, [x10]              // the tick function's frame record
    ldr     x9, [x10, #8]           // its return address
    adr     x11, cut_ret
    cmp     x9, x11
    adr     x11, dof_ret
    ccmp    x9, x11, #4, ne         // cut_ret or dof_ret: a tick hook's
    b.ne    1f
    ldr     x10, [x10]              // the hook's frame record
    ldr     x9, [x10, #8]           // its return address: the game's call
1:  sub     w9, w9, w20             // an offset in nro0; the high half clear
    movk    x9, #2, lsl #32         // a frame of one step begins
    blr     x21

// The frame's own update: the whole tree.
last:
    mov     x0, x19
    blr     x27
    ldp     x19, x20, [sp, #0x10]
    ldp     x21, x22, [sp, #0x20]
    ldp     x23, x24, [sp, #0x30]
    ldp     x25, x26, [sp, #0x40]
    ldp     x27, x28, [sp, #0x50]
    ldp     x29, x30, [sp]
    add     sp, sp, #0xf0
    ret

// x0 = the effect manager. Returns as the effect step does.
    .global effects
effects:
    stp     x29, x30, [sp, #-0x30]!
    mov     x29, sp
    stp     x19, x20, [sp, #0x10]
    str     x21, [sp, #0x20]
    mov     x19, x0                 // the effect manager
    movz    x16, #0x9ac0            // nro0+0x1189ac0: where this returns to
    movk    x16, #0x118, lsl #16
    sub     x21, x30, x16           // nro0
    movz    x9, #1, lsl #32         // the steps of the frame in progress?
    add     x10, x21, #0xe0         // nro0+0xe0: the hook
    blr     x10
    movz    x10, #0x3160            // nro0+0x1183160: the effect step
    movk    x10, #0x118, lsl #16
    add     x21, x21, x10
    mov     x0, x19
    and     w9, w9, #0xff
    cmp     w9, #2
    b.lo    1f                      // one step, or not a play frame: as the game has it
    mov     w10, #4
    cmp     w9, w10
    csel    w9, w9, w10, ls         // at most 4
    ldr     w20, [x19, #0xea4]      // the rate, as the game left it
    ucvtf   s17, w9
    fmov    s16, w20
    fmul    s16, s16, s17
    str     s16, [x19, #0xea4]
    blr     x21
    str     w20, [x19, #0xea4]
    b       2f
1:  blr     x21
2:  ldr     x21, [sp, #0x20]
    ldp     x19, x20, [sp, #0x10]
    ldp     x29, x30, [sp], #0x30
    ret

// x0 = an animation, s9 = its speed for this update (the caller's, kept
// across the call: changed here on purpose). Returns as the game's function
// at nro0+0x5eeec does.
    .global layout_anim
layout_anim:
    stp     x29, x30, [sp, #-0x20]!
    mov     x29, sp
    stp     x19, x20, [sp, #0x10]
    mov     x19, x0                 // the animation
    movz    x16, #0xe34c            // nro0+0x11ce34c: where this returns to
    movk    x16, #0x11c, lsl #16
    sub     x20, x30, x16           // nro0
    movz    x9, #1, lsl #32         // the steps of the frame in progress?
    add     x10, x20, #0xe0         // nro0+0xe0: the hook
    blr     x10
    and     w9, w9, #0xff
    cmp     w9, #2
    b.lo    1f                      // one step, or not a play frame
    mov     w10, #4
    cmp     w9, w10
    csel    w9, w9, w10, ls         // at most 4
    ucvtf   s16, w9
    fmul    s9, s9, s16
1:  movz    x9, #0xeeec             // nro0+0x5eeec: is the animation empty?
    movk    x9, #0x5, lsl #16
    add     x9, x20, x9
    mov     x0, x19
    ldp     x19, x20, [sp, #0x10]
    ldp     x29, x30, [sp], #0x20
    br      x9

// The cutscene loop's step after a tick (nro0+0x10588c8..0x1058908), then
// the cutscene at the new time (nro0+0x105889c..0x10588bc). x28 = cut_tick's
// frame record, x20 = nro0; the frame end's registers stay.
cut_step:
    stp     x29, x30, [sp, #-0x10]!
    mov     x29, sp
    ldr     x0, [x28, #0x10]        // the cutscene
    ldr     x8, [x0]
    ldr     x8, [x8, #0x40]
    blr     x8                      // s0: its speed
    movz    x10, #0x99b4            // nro0+0x17999b4: a speed word of the game
    movk    x10, #0x179, lsl #16
    add     x10, x20, x10
    str     s0, [x10]
    sub     x10, x10, #0x3e0        // nro0+0x17995d4: the game's speed
    str     s0, [x10]
    movz    x10, #0x35d8            // nro0+0x3eb35d8: the effect manager
    movk    x10, #0x3eb, lsl #16
    ldr     x10, [x20, x10]
    str     s0, [x10, #0xea4]       // its particle rate
    ldr     x10, [x28, #0x18]       // the cutscene's time t
    ldr     s1, [x10]
    fadd    s1, s1, s0
    frintz  s2, s0
    fcmp    s2, s0
    b.ne    1f
    frinta  s1, s1                  // a whole speed: t rounded
1:  str     s1, [x10]
    ldr     x0, [x28, #0x10]
    fmov    s0, s1
    ldr     x8, [x0]
    ldr     x8, [x8, #0x18]
    blr     x8                      // the cutscene at t
    ldr     x0, [x28, #0x10]
    ldr     x10, [x28, #0x18]
    ldr     s0, [x10]
    ldr     x8, [x0]
    ldr     x8, [x8, #0x38]
    blr     x8
    ldp     x29, x30, [sp], #0x10
    ret

// The frame end's clock once, as at the end of the frame an extra step
// stands for: nro0+0x1296a1c on the object **(G + 0x10), G the pointer
// whose address nro0+0x175ec98 holds, as the frame end calls it. Nothing
// when a pointer on the way is 0. x20 = nro0.
clock_step:
    movz    x10, #0xec98            // nro0+0x175ec98: the address of G
    movk    x10, #0x175, lsl #16
    ldr     x10, [x20, x10]
    cbz     x10, 1f
    ldr     x10, [x10]              // G
    cbz     x10, 1f
    ldr     x10, [x10, #0x10]
    cbz     x10, 1f
    ldr     x0, [x10]               // the object
    cbz     x0, 1f
    movz    x16, #0x6a1c            // nro0+0x1296a1c: the clock's step
    movk    x16, #0x129, lsl #16
    add     x16, x20, x16
    br      x16                     // it returns to the caller
1:  ret

// The cutscene loop's call of the tick (nro0+0x10588c4, w0 = 1 already).
// This frame record keeps the loop's cutscene (x19), the address of its
// time t (the loop's sp + 0x10) and its length (s8) for the frame end; the
// tick's frame record points to it, and the tick returns to cut_ret.
    .global cut_tick
cut_tick:
    stp     x29, x30, [sp, #-0x30]!
    mov     x29, sp
    str     x19, [sp, #0x10]        // the cutscene
    add     x16, sp, #0x40          // the loop's sp + 0x10: t
    str     x16, [sp, #0x18]
    str     s8, [sp, #0x20]         // its length
    movz    x16, #0x88c8            // nro0+0x10588c8: where this returns to
    movk    x16, #0x105, lsl #16
    sub     x16, x30, x16           // nro0
    movz    x17, #0xa2e0            // nro0+0x11fa2e0: the tick
    movk    x17, #0x11f, lsl #16
    add     x16, x16, x17
    blr     x16
cut_ret:
    ldp     x29, x30, [sp], #0x30
    ret

// The blend loop's calls of the tick (nro0+0x105b338, and 0x105b570 on its
// other path; w0 = 1 already). This frame record keeps the loop's frame i
// (w19) and its count n (w24) for the frame end; the tick's frame record
// points to it, and the tick returns to dof_ret. The loop goes on from the
// i the frame end leaves here: it adds 1 and ends when that is n.
    .global dof_tick
dof_tick:
    movz    x16, #0xb33c            // nro0+0x105b33c: where this call returns to
    movk    x16, #0x105, lsl #16
    b       1f
    .global dof_tick2
dof_tick2:
    movz    x16, #0xb574            // nro0+0x105b574: the other path's
    movk    x16, #0x105, lsl #16
1:  stp     x29, x30, [sp, #-0x20]!
    mov     x29, sp
    stp     w19, w24, [sp, #0x10]   // i, n
    sub     x16, x30, x16           // nro0
    movz    x17, #0xa2e0            // nro0+0x11fa2e0: the tick
    movk    x17, #0x11f, lsl #16
    add     x16, x16, x17
    blr     x16
dof_ret:
    ldr     w19, [sp, #0x10]        // i, as the frame end left it
    ldp     x29, x30, [sp], #0x20
    ret
