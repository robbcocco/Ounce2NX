// Bananza: unit heaps that link their units only as they are handed out.
// Source of patches/20-unit-heap.ini: run scripts/o2n_cave.py on this file
// after a change.
//
// The game's unit heap (made by main+0x401c40, emptied again by FreeAll
// main+0x1a9d344) links every unit into its free list when it is made: a
// next pointer in each unit's first word. The voxel scene's heaps are such
// heaps (romfs System/HeapSize: raw data 300 MiB of 4 KiB units, Hermite
// data 250 MiB of 4.5 KiB, octree nodes 200 MiB of 112 bytes), so making
// them maps all of their memory at once: about 1 GiB more mapped on
// entering normal play, enough to run out of memory while loading.
//
// Here the list starts with one unit and grows as units are handed out.
// Unit 0 holds a bump pointer (the first unit never handed out) and a mark
// (its own address ^ 0xa5a5 << 48), so it is never handed out itself. A
// unit whose next is 0 continues at the bump pointer: allocation (main
// +0x13e934) takes that unit, writes its next as 0 and moves the pointer
// on. A unit given back is pushed as before; one pushed onto an empty list
// gets next 0 and so continues at the bump pointer too, which holds only
// units never handed out. Heaps of under 3 units or of units under 16
// bytes are linked the game's way, and unit 0 is left without a mark.
// The heap's lock is held at all three places.

//! base = 0x0
//! patch = main+0x401da0 0x5100056a b:{make} unit heap made: link lazily
//! patch = main+0x1a9d3d4 0x5100056a b:{free_all} unit heap emptied: link lazily
//! patch = main+0x13e934 0xf94002c8 bl:{next} unit heap alloc: continue at the bump pointer
    .text
    .global make
    .global free_all
    .global next
    .p2align 4

// x8 the first unit, x9 the unit size in words, w11 the unit count; heap
// in \heap. Sets x12 to the unit size; flags lt: the game's way.
.macro lazy_or_not
    sub     w10, w11, #1            // the replaced word
    sbfiz   x12, x9, #3, #32        // the unit size
    cmp     w11, #3
    ccmp    x12, #16, #8, ge
.endm

.macro lazy_init heap
    add     x13, x8, x12            // unit 1: handed out first
    add     x14, x13, x12           // unit 2: the bump pointer
    mov     x15, #0xa5a5000000000000
    eor     x15, x15, x8
    stp     x14, x15, [x8]          // unit 0: bump pointer, mark
    str     xzr, [x13]              // unit 1: next 0
    ldr     x15, [\heap, #224]      // free bytes: less unit 0
    sub     x15, x15, x12
    stp     x15, x13, [\heap, #224] // free bytes, list head
.endm

.macro no_mark back
    cbz     w11, 1f
    cmp     x12, #16
    b.lt    1f
    str     xzr, [x8, #8]           // unit 0 free: no stale mark
1:  b       \back
.endm

make:                               // heap x20
    lazy_or_not
    b.lt    1f
    lazy_init x20
    mov     x0, x19
    mov     x1, x20
    b       main_401e24
1:  no_mark main_401da4

free_all:                           // heap x19
    lazy_or_not
    b.lt    1f
    lazy_init x19
    b       main_1a9d408
1:  no_mark main_1a9d3d8

next:                               // heap x19, unit x22; x10..x15 free
    ldr     x8, [x22]               // the replaced word: the unit's next
    cbnz    x8, 9f
    ldr     x10, [x19, #208]        // the first unit
    ldp     x11, x12, [x10]         // bump pointer, mark
    mov     x13, #0xa5a5000000000000
    eor     x13, x13, x10
    cmp     x12, x13
    b.ne    9f                      // linked the game's way: the end
    ldr     w12, [x19, #204]        // the unit size
    ldr     x13, [x19, #216]        // the area's size
    add     x13, x10, x13
    add     x14, x11, x12
    cmp     x14, x13
    b.hi    9f                      // no unit left: the end
    str     x14, [x10]              // bump pointer: the unit after
    str     xzr, [x11]              // its next: 0
    mov     x8, x11
9:  ret
