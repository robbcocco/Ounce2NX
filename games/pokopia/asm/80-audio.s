// Pokopia: faster forms of the sound engine's two float filters, which run
// on its audio thread for every voice (rain and water play many). Source of
// patches/80-audio.ini: run scripts/o2n_cave.py on this file after a change.
//
// The game's filter object: coefficients c0..c4 at +0x08..+0x18, the number
// of channel states n at +0x1c, from +0x24 the input history (x1, x2) of each
// channel, then the output history (y1, y2) of each. Per sample:
//   y = x1*c1, + x0*c0, + x2*c2, + y1*c3, + y2*c4
// summed in that order with fused multiply-adds. Both functions then clear
// the states of the channels they did not filter.
//
// The cave is read-only and both are leaf functions: no stack, no
// variables, only caller-saved registers (x4..x15, v0..v7, v16..v31).

//! base = 0x700
//! option = audio:game off Audio filters: Game's code
//! option = audio:fast on Audio filters: Faster
//! patch = @audio:fast main+0x120ec24 0xbc424d00 b:{bq_mono} one-channel filter
//! patch = @audio:fast main+0x120f264 0x91009008 b:{bq_multi} interleaved filter

    .text
    .global bq_mono
    .global bq_multi

// One sample of the one-channel filter, at [x1 + off]: the new input goes to
// x0 and the output to t. y2*c4 is added before y1*c3 (the game: after), so
// a sample waits for one multiply-add on the last output, not two and a move.
.macro MONO_STEP x0, x1, x2, t, y1, y2, off
    ldr     \x0, [x1, #\off]
    fmul    \t, \x1, s17
    fmadd   \t, \x0, s16, \t
    fmadd   \t, \x2, s18, \t
    fmadd   \t, \y2, s20, \t
    fmadd   \t, \y1, s19, \t
    str     \t, [x1, #\off]
.endm

// main+0x120ec20, entered after its first instruction: x0 the filter, x1 the
// samples (filtered in place), w2 how many. Results may differ from the
// game's in the last bit.
    .p2align 4
bq_mono:
    ldr     w10, [x0, #0x1c]
    add     x8, x0, #0x24
    add     x9, x8, w10, uxtw #3
    ldp     s0, s1, [x8]            // x1, x2
    ldp     s2, s3, [x9]            // y1, y2
    ldp     s16, s17, [x0, #0x08]   // c0, c1
    ldp     s18, s19, [x0, #0x10]   // c2, c3
    ldr     s20, [x0, #0x18]        // c4
    // Three samples a round. Inputs live in s0, s1, s4 and outputs in s2,
    // s3, s5; their roles turn each sample, so no value is moved.
    subs    w11, w2, #3
    b.lo    .Lmono_rest
.Lmono_round:
    MONO_STEP s4, s0, s1, s5, s2, s3, 0
    MONO_STEP s1, s4, s0, s3, s5, s2, 4
    MONO_STEP s0, s1, s4, s2, s3, s5, 8
    add     x1, x1, #12
    subs    w11, w11, #3
    b.hs    .Lmono_round
.Lmono_rest:
    adds    w11, w11, #3            // 0, 1 or 2 samples left
    b.eq    .Lmono_save0
    MONO_STEP s4, s0, s1, s5, s2, s3, 0
    cmp     w11, #1
    b.eq    .Lmono_save1
    MONO_STEP s1, s4, s0, s3, s5, s2, 4
    stp     s1, s4, [x8]
    stp     s3, s5, [x9]
    b       .Lmono_clear
.Lmono_save1:
    stp     s4, s0, [x8]
    stp     s5, s2, [x9]
    b       .Lmono_clear
.Lmono_save0:
    stp     s0, s1, [x8]
    stp     s2, s3, [x9]
.Lmono_clear:                       // channels 1..n-1
    cmp     w10, #2
    b.lo    .Lmono_done
    mov     w11, #1
.Lmono_clear_one:
    str     xzr, [x8, x11, lsl #3]
    str     xzr, [x9, x11, lsl #3]
    add     w11, w11, #1
    cmp     w11, w10
    b.lo    .Lmono_clear_one
.Lmono_done:
    ret

// One frame of g channels side by side: inputs from [x6], outputs to [x7],
// both then a frame on (x13 bytes). The game's operations in the game's
// order, a channel to a lane.
.macro FRAME g, x0, x1, x2, t, y1, y2
  .if \g == 1
    ld1     {\x0\().s}[0], [x6], x13
    fmul    \t\().2s, \x1\().2s, v16.s[1]
    fmla    \t\().2s, \x0\().2s, v16.s[0]
    fmla    \t\().2s, \x2\().2s, v16.s[2]
    fmla    \t\().2s, \y1\().2s, v16.s[3]
    fmla    \t\().2s, \y2\().2s, v17.s[0]
    st1     {\t\().s}[0], [x7], x13
  .elseif \g == 2
    ld1     {\x0\().2s}, [x6], x13
    fmul    \t\().2s, \x1\().2s, v16.s[1]
    fmla    \t\().2s, \x0\().2s, v16.s[0]
    fmla    \t\().2s, \x2\().2s, v16.s[2]
    fmla    \t\().2s, \y1\().2s, v16.s[3]
    fmla    \t\().2s, \y2\().2s, v17.s[0]
    st1     {\t\().2s}, [x7], x13
  .else
    ld1     {\x0\().4s}, [x6], x13
    fmul    \t\().4s, \x1\().4s, v16.s[1]
    fmla    \t\().4s, \x0\().4s, v16.s[0]
    fmla    \t\().4s, \x2\().4s, v16.s[2]
    fmla    \t\().4s, \y1\().4s, v16.s[3]
    fmla    \t\().4s, \y2\().4s, v17.s[0]
    st1     {\t\().4s}, [x7], x13
  .endif
.endm

// The histories of g channels: v0 x1, v1 x2 from [x4]; v2 y1, v3 y2 from [x5].
.macro HISTORY op, g
  .if \g == 1
    \op     {v0.s, v1.s}[0], [x4]
    \op     {v2.s, v3.s}[0], [x5]
  .elseif \g == 2
    \op     {v0.2s, v1.2s}, [x4]
    \op     {v2.2s, v3.2s}, [x5]
  .else
    \op     {v0.4s, v1.4s}, [x4]
    \op     {v2.4s, v3.4s}, [x5]
  .endif
.endm

// All frames of g channels. Three frames a round; inputs live in v0, v1, v4
// and outputs in v2, v3, v5, their roles turning each frame.
.macro GROUP g
  .if \g == 1
    movi    v0.2d, #0               // lanes 1..3 stay zero
    movi    v1.2d, #0
    movi    v2.2d, #0
    movi    v3.2d, #0
    movi    v4.2d, #0
    movi    v5.2d, #0
  .endif
    HISTORY ld2, \g
    mov     x7, x6
    subs    w10, w3, #3
    b.lo    .Lrest\@
.Lround\@:
    FRAME   \g, v4, v0, v1, v5, v2, v3
    FRAME   \g, v1, v4, v0, v3, v5, v2
    FRAME   \g, v0, v1, v4, v2, v3, v5
    subs    w10, w10, #3
    b.hs    .Lround\@
.Lrest\@:
    adds    w10, w10, #3            // 0, 1 or 2 frames left
    b.eq    .Lsave\@
    FRAME   \g, v4, v0, v1, v5, v2, v3
    cmp     w10, #1
    b.eq    .Lone\@
    FRAME   \g, v1, v4, v0, v3, v5, v2
    mov     v0.16b, v1.16b          // two left: x1 v1, x2 v4, y1 v3, y2 v5
    mov     v1.16b, v4.16b
    mov     v2.16b, v3.16b
    mov     v3.16b, v5.16b
    b       .Lsave\@
.Lone\@:
    mov     v1.16b, v0.16b          // one left: x1 v4, x2 v0, y1 v5, y2 v2
    mov     v0.16b, v4.16b
    mov     v3.16b, v2.16b
    mov     v2.16b, v5.16b
.Lsave\@:
    HISTORY st2, \g
.endm

// main+0x120f260, entered after its first instruction (w12 = n): x0 the
// filter, w1 the channels in the buffer, x2 the samples (interleaved,
// filtered in place), w3 frames. The game filters one channel after the
// other; this filters four or two at once with the game's operations, so
// the results are the game's to the bit. One channel in the buffer goes to
// the game's own path.
    .p2align 4
bq_multi:
    cmp     w1, #1
    b.ne    .Lmulti_many
    add     x8, x0, #0x24           // the instruction the patch took
    b       main_120f268
.Lmulti_many:
    ldr     w12, [x0, #0x1c]
    add     x8, x0, #0x24
    add     x9, x8, w12, uxtw #3
    cmp     w12, w1
    csel    w11, w12, w1, lo        // channels to filter: the fewer of the two
    cbz     w3, .Lmulti_clear
    cbz     w11, .Lmulti_clear
    add     x4, x0, #0x08
    ld1     {v16.4s}, [x4]          // c0..c3
    ldr     s17, [x0, #0x18]        // c4
    ubfiz   x13, x1, #2, #32        // a frame: w1 * 4 bytes
    mov     w14, #0                 // the group's first channel
.Lmulti_group:
    sub     w15, w11, w14
    add     x4, x8, x14, lsl #3
    add     x5, x9, x14, lsl #3
    add     x6, x2, x14, lsl #2
    cmp     w15, #4
    b.hs    .Lmulti_four
    cmp     w15, #2
    b.hs    .Lmulti_two
    GROUP   1
    add     w14, w14, #1
    b       .Lmulti_next
.Lmulti_two:
    GROUP   2
    add     w14, w14, #2
    b       .Lmulti_next
.Lmulti_four:
    GROUP   4
    add     w14, w14, #4
.Lmulti_next:
    cmp     w14, w11
    b.lo    .Lmulti_group
.Lmulti_clear:                      // channels w11..n-1
    cmp     w11, w12
    b.hs    .Lmulti_done
.Lmulti_clear_one:
    str     xzr, [x9, x11, lsl #3]
    str     xzr, [x8, x11, lsl #3]
    add     w11, w11, #1
    cmp     w11, w12
    b.lo    .Lmulti_clear_one
.Lmulti_done:
    ret
