/*
 * Lazy memory: the exception entry and its self-test. See o2n/commit.h.
 *
 * For a user exception the kernel enters the process entry point, and
 * libnx's crt0 branches to __libnx_exception_entry with x0 = the exception
 * type and x1 = the kernel's frame (ThreadExceptionFrameA64: x0..x8 at 0x00,
 * lr 0x48, sp 0x50, pc 0x58, pstate 0x60, afsr0/afsr1, esr 0x6c, far 0x70).
 * The link wraps that symbol (-Wl,--wrap), so this entry runs first:
 *
 *  - a data abort with a translation fault inside the lazy heap maps the
 *    chunk (svcMapPhysicalMemory) and calls svcReturnFromException(0). The
 *    kernel then resumes the faulting instruction with x0..x8, lr, sp, pc
 *    and pstate from the frame and every other register as it was at the
 *    svcReturnFromException (mesosphere: CallReturnFromException64 saves
 *    x12..x29, the SVC entry x9..x11 and x18; SIMD/FP state is restored in
 *    full while in a user exception);
 *  - a translation fault in a chunk already marked mapped maps the chunk
 *    again (pages a reclaim unmapped) and resumes, waiting before later
 *    retries; a permission fault inside the heap (a reclaim's read-only
 *    moment) is retried the same way, unless the chunk is clean (read back
 *    by the swap, which keeps its copy): its bit is cleared, the chunk made
 *    writable and the write resumed;
 *  - a translation fault in a chunk the runtime gave back from a GPU-only
 *    pool (o2n/giveback.h, g_o2n_gb) maps that chunk again, clears its bit
 *    and resumes: the game's CPU should never touch such a pool, but if it
 *    does it gets fresh zero pages instead of a crash. Out of memory, it
 *    waits for a reclaim pass as the lazy heap does. While reclaims give
 *    back the game's own memory too (g_o2n_gb.own), a permission fault in
 *    that range (a reclaim's read-only moment) and a translation fault in a
 *    chunk whose bit is clear (mapped again by another thread meanwhile)
 *    are retried like the lazy heap's repeats;
 *  - a translation fault in a chunk marked swapped (o2n/swap.h) asks the
 *    swap thread to read it back (swap_fault, swap_bell, svcSignalToAddress)
 *    and waits on swap_done (svcWaitForAddress, 1 ms at a time, asking again
 *    after each timeout) until the chunk is marked mapped (then resumes) or is
 *    no longer swapped (then maps a fresh one as below); after 30 s it goes to
 *    the crash path. The swap thread never faults on game
 *    memory, so waiting here, in the one user exception slot, is safe;
 *  - a data abort at o2n_safe_all_zero's load resumes at its fix-up, which
 *    returns -1 (diagnostics read memory the game owns: a buffer in an IPC
 *    request is NotMapped until the reply, kern_k_page_table_base.cpp);
 *  - anything else goes to libnx's entry (__real___libnx_exception_entry)
 *    with x0, x1, x9..x30 and sp as the kernel left them, so crash reports
 *    are unchanged.
 *
 * An ordinary SVC return clears x8..x17 (mesosphere SvcHandler64; run 15's
 * self-test saw x9 come back 0), so x9..x17 are saved around the map. Only
 * x0..x8 are used (the frame holds them). The stack is the kernel's: 0x140
 * bytes in the process-local region (this entry uses up to 0x80, libnx's 0x90).
 * The kernel lets one thread at a time into a user exception
 * (KProcess::EnterUserException waits), so the shared frame and stack are
 * safe. No locks and no logging: the faulting thread may hold any of the
 * runtime's locks.
 */

#define F_LR  0x48
#define F_PC  0x58
#define F_ESR 0x6c
#define F_FAR 0x70

#define C_BASE       0x00
#define C_LIMIT      0x08
#define C_BITMAP     0x10
#define C_SHIFT      0x18
#define C_ENABLED    0x1c
#define C_CHUNKS     0x20
#define C_FAULTS     0x28
#define C_REPEATS    0x30
#define C_FAIL_RC    0x38
#define C_FAIL_COUNT 0x3c
#define C_FAIL_ADDR  0x40
#define C_PC_OTHER   0x48
#define C_REP_FAR    0x50
#define C_REP_RUN    0x58
#define C_GAVE_UP    0x5c
#define C_PCS        0x60
#define C_OOM_WANT   0x860
#define C_OOM_WAITS  0x868
#define C_SWAPPED    0x870
#define C_SWAP_FAULT 0x878
#define C_SWAP_BELL  0x880
#define C_SWAP_DONE  0x884
#define C_CLEAN      0x888
#define SWAP_WAIT_NS 1000000         /* 1 ms max wait per WaitForAddress */
#define OOM_TRIES    400             /* O2N_COMMIT_OOM_TRIES */
#define RC_NOMEM     0xd001          /* O2N_COMMIT_RC_NOMEM; RC_LIMIT is 0x10801 */
#define REPEAT_FAST  8               /* resumed at once */
#define REPEAT_MAX   520             /* then 1 ms waits: about half a second */
#define PC_PROBES    4

/* O2nGiveback (o2n/giveback.h; offsets asserted there). */
#define GB_BASE   0x00
#define GB_SIZE   0x08
#define GB_BITS   0x10
#define GB_OUT    0x18
#define GB_TAKEN  0x30
#define GB_FAULTS 0x38
#define GB_OWN    0x40

    .macro load_state reg
    adrp    \reg, g_o2n_commit
    add     \reg, \reg, :lo12:g_o2n_commit
    .endm

    /* *(u64 *)addr += 1, atomically. Clobbers x6, w7. */
    .macro atomic_inc addr
1:  ldxr    x6, [\addr]
    add     x6, x6, #1
    stxr    w7, x6, [\addr]
    cbnz    w7, 1b
    .endm

    /* Wake the swap thread on OOM if swap is active. Expects x4 = &g_o2n_commit.
       Clobbers x0..x3, w6, w7, x8..x17 (caller already saved them before SleepThread). */
    .macro ring_swap_bell
    ldr     x6, [x4, #C_SWAPPED]
    cbz     x6, .Lring_done_\@
    add     x0, x4, #C_SWAP_BELL
.Lring_loop_\@:
    ldaxr   w6, [x0]
    add     w6, w6, #1
    stlxr   w7, w6, [x0]
    cbnz    w7, .Lring_loop_\@
    mov     w1, #0                  /* SignalType_Signal */
    mov     w2, #0
    mov     w3, #1                  /* the swap thread */
    svc     #0x35                   /* SignalToAddress: clears x8..x17 */
.Lring_done_\@:
    .endm

    .section .text.o2n_commit_entry, "ax", %progbits
    .global __wrap___libnx_exception_entry
    .type   __wrap___libnx_exception_entry, %function
    .balign 4
__wrap___libnx_exception_entry:
    cbz     x1, 90f
    ldr     w2, [x1, #F_ESR]
    lsr     w3, w2, #26
    cmp     w3, #0x24               /* data abort from EL0 */
    b.ne    90f
    ldr     x5, [x1, #F_PC]
    adr     x6, o2n_safe_all_zero_load
    cmp     x5, x6
    b.ne    2f
    adr     x6, o2n_safe_all_zero_fix
    str     x6, [x1, #F_PC]         /* the kernel takes the frame's pc back */
    mov     w0, #0
    svc     #0x28                   /* ReturnFromException(0) */
    brk     #0
2:  and     w3, w2, #0x3c           /* DFSC[5:2] == 0b0001: translation fault, any level */
    cmp     w3, #0x04
    b.eq    3f
    cmp     w3, #0x0c               /* 0b0011: permission fault, any level */
    b.ne    90f

    /* A permission fault inside the lazy heap: a reclaim (o2n_commit_reclaim)
       has the page read-only while it checks that it is all zero, which
       takes microseconds; then the page is writable again or unmapped (the
       retry then maps a fresh one). Retried like a repeat below, so a write
       to memory that stays read-only still reaches the crash path, about
       half a second later. */
    load_state x4
    ldr     w3, [x4, #C_ENABLED]
    cbz     w3, 90f
    ldr     x2, [x1, #F_FAR]
    ldr     x3, [x4, #C_BASE]
    ldr     x5, [x4, #C_LIMIT]
    sub     x6, x2, x3
    cmp     x6, x5
    b.hs    90f

    /* Or a clean chunk (o2n/commit.h): read back by the swap, read-only
       while the swap keeps its copy. Its bit is cleared first (the copy is
       then not used again), then the chunk is made writable and the write
       resumed; if that fails, the bit is set again and the fault counts as
       a repeat, which tries again. A clear bit is a reclaim's moment, as
       above. */
    ldr     x5, [x4, #C_CLEAN]
    cbz     x5, 4f
    ldr     w7, [x4, #C_SHIFT]
    lsr     x8, x6, x7              /* chunk index */
    lsr     x3, x8, #6
    add     x5, x5, x3, lsl #3
    mov     x3, #1
    lsl     x3, x3, x8              /* 1 << (idx % 64) */
46: ldaxr   x6, [x5]
    tst     x6, x3
    b.eq    47f
    bic     x6, x6, x3
    stlxr   w7, x6, [x5]
    cbnz    w7, 46b
    ldr     x3, [x4, #C_BASE]
    ldr     w7, [x4, #C_SHIFT]
    lsl     x6, x8, x7
    add     x6, x3, x6              /* chunk address */
    mov     x5, #1
    lsl     x5, x5, x7              /* chunk size */
    sub     sp, sp, #0x70           /* x0..x2, x8 (the crash path and the repeats want
                                       them), x9..x17 (an SVC return clears x8..x17) */
    stp     x0, x1, [sp, #0x00]
    stp     x2, x8, [sp, #0x10]
    stp     x9, x10, [sp, #0x20]
    stp     x11, x12, [sp, #0x30]
    stp     x13, x14, [sp, #0x40]
    stp     x15, x16, [sp, #0x50]
    str     x17, [sp, #0x60]
    mov     x0, x6
    mov     x1, x5
    mov     w2, #3                  /* Perm_Rw */
    svc     #0x02                   /* SetMemoryPermission */
    mov     w6, w0
    ldp     x0, x1, [sp, #0x00]
    ldp     x2, x8, [sp, #0x10]
    ldp     x9, x10, [sp, #0x20]
    ldp     x11, x12, [sp, #0x30]
    ldp     x13, x14, [sp, #0x40]
    ldp     x15, x16, [sp, #0x50]
    ldr     x17, [sp, #0x60]
    add     sp, sp, #0x70
    cbz     w6, 7f                  /* resume */
    load_state x4                   /* still read-only: clean again if still mapped */
    ldr     x5, [x4, #C_BITMAP]     /* (dropped meanwhile, it is not), then a repeat */
    lsr     x3, x8, #6
    ldr     x6, [x5, x3, lsl #3]
    lsr     x6, x6, x8
    tbz     x6, #0, 4f
    ldr     x5, [x4, #C_CLEAN]
    add     x5, x5, x3, lsl #3
    mov     x3, #1
    lsl     x3, x3, x8
48: ldaxr   x6, [x5]
    orr     x6, x6, x3
    stlxr   w7, x6, [x5]
    cbnz    w7, 48b
    b       4f
47: clrex
    b       4f

3:  load_state x4
    ldr     w3, [x4, #C_ENABLED]
    cbz     w3, 90f
    ldr     x2, [x1, #F_FAR]
    ldr     x3, [x4, #C_BASE]
    ldr     x5, [x4, #C_LIMIT]
    sub     x6, x2, x3
    cmp     x6, x5
    b.hs    90f                     /* outside [base, base + limit) */
    ldr     w7, [x4, #C_SHIFT]
    lsr     x8, x6, x7              /* chunk index */

    /* Already marked mapped: another thread mapped it while this one waited
       to enter, or the kernel has the page unmapped for a moment: a cache
       attribute change maps the range invalid while it flushes
       (kern_k_page_table.cpp ChangePermissions with refresh; GPU blocks over
       CPU-uncached pools), and a buffer in an IPC request is NotMapped until
       the reply. Resume at once a few times, then wait (QueryMemory takes
       the page table lock such a change holds; then 1 ms) before each
       retry, and give up after about half a second for one address. */
    ldr     x5, [x4, #C_BITMAP]
    lsr     x6, x8, #6
    ldr     x5, [x5, x6, lsl #3]
    lsr     x5, x5, x8
    tbz     x5, #0, 10f

    /* Marked mapped, but a reclaim may have unmapped pages in it (a hole):
       MapPhysicalMemory maps only the unmapped pages of the chunk and does
       nothing when there are none (kern_k_page_table_base.cpp counts every
       block that is not free as mapped). Its result is not checked: if the
       page stays unmapped the retries below end in the crash path. */
    lsl     x6, x8, x7
    add     x6, x3, x6              /* chunk address */
    mov     x5, #1
    lsl     x5, x5, x7              /* chunk size */
    sub     sp, sp, #0x80           /* x0 (the exception type, for the crash path), x1, x2,
                                       x9..x17, the chunk, its size, failed maps so far */
    stp     x0, x1, [sp, #0x00]
    stp     x2, x9, [sp, #0x10]
    stp     x10, x11, [sp, #0x20]
    stp     x12, x13, [sp, #0x30]
    stp     x14, x15, [sp, #0x40]
    stp     x16, x17, [sp, #0x50]
    stp     x6, x5, [sp, #0x60]
    str     xzr, [sp, #0x70]
17: ldp     x0, x1, [sp, #0x60]
    svc     #0x2C                   /* MapPhysicalMemory(chunk, size) */
    cbz     w0, 19f
    /* Out of memory (as at 30 below; a page given back by a reclaim and
       written again lands here): ask for a reclaim pass, wait 5 ms and map
       again, up to OOM_TRIES times. Then record it and go to the crash
       path at once (the repeats below would wait again for every retry). */
    mov     w6, #0x0801
    movk    w6, #0x1, lsl #16       /* RC_LIMIT */
    cmp     w0, w6
    b.eq    18f
    mov     w6, #RC_NOMEM
    cmp     w0, w6
    b.ne    19f
18: ldr     x6, [sp, #0x70]
    cmp     x6, #OOM_TRIES
    b.hs    34f
    add     x6, x6, #1
    str     x6, [sp, #0x70]
    load_state x4
    mov     w6, #1
    str     w6, [x4, #C_OOM_WANT]
    add     x5, x4, #C_OOM_WAITS
    atomic_inc x5
    ring_swap_bell
    movz    x0, #0x4b40
    movk    x0, #0x4c, lsl #16      /* 5000000 ns */
    svc     #0x0B                   /* SleepThread: clears x8..x17 */
    b       17b
34: load_state x4
    ldr     w6, [x4, #C_FAIL_RC]
    cbnz    w6, 35f
    str     w0, [x4, #C_FAIL_RC]
    ldr     x6, [sp, #0x60]
    str     x6, [x4, #C_FAIL_ADDR]
35: ldr     w6, [x4, #C_FAIL_COUNT]
    add     w6, w6, #1
    str     w6, [x4, #C_FAIL_COUNT]
    mov     w6, #1                  /* restored below, then to the crash path */
    b       36f
19: mov     w6, #0
36: ldp     x0, x1, [sp, #0x00]     /* the SVC return cleared x8..x17 */
    ldp     x2, x9, [sp, #0x10]
    ldp     x10, x11, [sp, #0x20]
    ldp     x12, x13, [sp, #0x30]
    ldp     x14, x15, [sp, #0x40]
    ldp     x16, x17, [sp, #0x50]
    add     sp, sp, #0x80
    cbnz    w6, 90f
    load_state x4

4:  ldr     x5, [x4, #C_REP_FAR]
    cmp     x5, x2
    b.eq    5f
    str     x2, [x4, #C_REP_FAR]
    str     wzr, [x4, #C_REP_RUN]
5:  ldr     w5, [x4, #C_REP_RUN]
    add     w5, w5, #1
    str     w5, [x4, #C_REP_RUN]
    cmp     w5, #REPEAT_MAX
    b.hi    6f
    mov     w8, w5
    add     x5, x4, #C_REPEATS
    atomic_inc x5
    cmp     w8, #REPEAT_FAST
    b.ls    7f
    sub     sp, sp, #0x80           /* x9..x17 (an SVC return clears x8..x17), MemoryInfo */
    stp     x9, x10, [sp, #0x00]
    stp     x11, x12, [sp, #0x10]
    stp     x13, x14, [sp, #0x20]
    stp     x15, x16, [sp, #0x30]
    str     x17, [sp, #0x40]
    add     x0, sp, #0x50           /* MemoryInfo (0x28 bytes); x2 = the address */
    svc     #0x06                   /* QueryMemory: waits for the page table lock */
    movz    x0, #0x4240
    movk    x0, #0xf, lsl #16       /* 1000000 ns */
    svc     #0x0B                   /* SleepThread */
    ldp     x9, x10, [sp, #0x00]
    ldp     x11, x12, [sp, #0x10]
    ldp     x13, x14, [sp, #0x20]
    ldp     x15, x16, [sp, #0x30]
    ldr     x17, [sp, #0x40]
    add     sp, sp, #0x80
7:  mov     w0, #0
    svc     #0x28                   /* ReturnFromException(0): resume */
    brk     #0
6:  ldr     w5, [x4, #C_GAVE_UP]
    add     w5, w5, #1
    str     w5, [x4, #C_GAVE_UP]
    b       99f                     /* given up (the give-back path below retries here too) */

10: ldr     x5, [x4, #C_SWAPPED]
    cbz     x5, 50f
    lsr     x6, x8, #6
    ldr     x5, [x5, x6, lsl #3]
    lsr     x5, x5, x8
    tbz     x5, #0, 50f
    sub     sp, sp, #0x70           /* x0, x1, x9..x17, the chunk index, waits */
    stp     x0, x1, [sp, #0x00]
    stp     x9, x10, [sp, #0x10]
    stp     x11, x12, [sp, #0x20]
    stp     x13, x14, [sp, #0x30]
    stp     x15, x16, [sp, #0x40]
    stp     x17, x8, [sp, #0x50]
    str     xzr, [sp, #0x60]
51: ldr     x6, [sp, #0x08]         /* exception frame */
    ldr     w6, [x6, #F_ESR]
    ubfx    x6, x6, #6, #1          /* ESR.WnR: 1 if write fault */
    add     x5, x8, #1
    orr     x5, x5, x6, lsl #63     /* bit 63: O2N_COMMIT_SWAP_WRITE */
    add     x6, x4, #C_SWAP_FAULT
    stlr    x5, [x6]
    add     x0, x4, #C_SWAP_BELL
52: ldaxr   w6, [x0]
    add     w6, w6, #1
    stlxr   w7, w6, [x0]
    cbnz    w7, 52b
    mov     w1, #0                  /* SignalType_Signal */
    mov     w2, #0
    mov     w3, #1                  /* the swap thread */
    svc     #0x35                   /* SignalToAddress: clears x8..x17 */
53: load_state x4
    add     x0, x4, #C_SWAP_DONE
    ldar    w2, [x0]                /* snapshot swap_done before checking bitmap/swapped */
    ldr     x8, [sp, #0x58]
    lsr     x6, x8, #6
    ldr     x5, [x4, #C_BITMAP]
    ldr     x5, [x5, x6, lsl #3]
    lsr     x5, x5, x8
    tbnz    x5, #0, 55f             /* read back and mapped: resume */
    ldr     x5, [x4, #C_SWAPPED]
    ldr     x5, [x5, x6, lsl #3]
    lsr     x5, x5, x8
    tbz     x5, #0, 56f             /* no longer swapped (a zero fill): map a fresh one */
    ldr     x6, [sp, #0x60]
    movz    x7, #(30000 & 0xffff)   /* 30 s at 1 ms per wait */
    movk    x7, #(30000 >> 16), lsl #16
    cmp     x6, x7
    b.hs    57f
    add     x6, x6, #1
    str     x6, [sp, #0x60]
    mov     w1, #2                  /* ArbitrationType_WaitIfEqual */
    movz    x3, #(SWAP_WAIT_NS & 0xffff)
    movk    x3, #(SWAP_WAIT_NS >> 16), lsl #16
    svc     #0x34                   /* WaitForAddress(&swap_done, WaitIfEqual, w2, 1 ms) */
    movz    w6, #0xea01             /* KERNELRESULT(TimedOut): re-ring swap_fault */
    cmp     w0, w6
    b.ne    53b
    load_state x4
    ldr     x8, [sp, #0x58]
    b       51b
55: mov     w6, #0
    b       58f
56: mov     w6, #1
    b       58f
57: mov     w6, #2
58: ldp     x0, x1, [sp, #0x00]     /* the SVC returns cleared x8..x17 */
    ldp     x9, x10, [sp, #0x10]
    ldp     x11, x12, [sp, #0x20]
    ldp     x13, x14, [sp, #0x30]
    ldp     x15, x16, [sp, #0x40]
    ldp     x17, x8, [sp, #0x50]
    add     sp, sp, #0x70
    cbz     w6, 7b                  /* resume */
    cmp     w6, #2
    b.eq    99f
    load_state x4
    ldr     x3, [x4, #C_BASE]
    ldr     w7, [x4, #C_SHIFT]
50: lsl     x6, x8, x7
    add     x2, x3, x6              /* chunk address */
    mov     x3, #1
    lsl     x3, x3, x7              /* chunk size */
    stp     x0, x1, [sp, #-0x70]!
    stp     x16, x17, [sp, #0x10]
    stp     x2, x8, [sp, #0x20]
    stp     x9, x10, [sp, #0x30]
    stp     x11, x12, [sp, #0x40]
    stp     x13, x14, [sp, #0x50]
    stp     x15, xzr, [sp, #0x60]   /* 0x68: failed maps of this fault so far */
    mov     x0, x2
    mov     x1, x3
16: svc     #0x2C                   /* MapPhysicalMemory(chunk, size) */
    ldp     x9, x10, [sp, #0x30]    /* the SVC return cleared x8..x17 */
    ldp     x11, x12, [sp, #0x40]
    ldp     x13, x14, [sp, #0x50]
    ldr     x15, [sp, #0x60]
    ldp     x2, x8, [sp, #0x20]
    load_state x4
    cbnz    w0, 30f

    /* Mark it: bitmap[idx / 64] |= 1 << (idx % 64). */
    ldr     x5, [x4, #C_BITMAP]
    lsr     x6, x8, #6
    add     x5, x5, x6, lsl #3
    and     x6, x8, #63
    mov     x3, #1
    lsl     x3, x3, x6
11: ldaxr   x6, [x5]
    orr     x7, x6, x3
    stlxr   w1, x7, [x5]
    cbnz    w1, 11b
    tst     x6, x3
    b.ne    20f                     /* set meanwhile by o2n_commit_range */
    add     x5, x4, #C_CHUNKS
    atomic_inc x5
    add     x5, x4, #C_FAULTS
    atomic_inc x5

    /* Count the faulting pc and lr pair: a small open-addressed table of
       32-byte entries {pc, count, lr, seen} (diagnostics). x0 is restored
       from the stack below. */
    ldr     x1, [sp, #8]            /* the frame */
    ldr     x2, [x1, #F_PC]
    ldr     x0, [x1, #F_LR]
    eor     x3, x2, x0
    ubfx    x3, x3, #2, #6
    mov     w8, #PC_PROBES
12: add     x5, x4, #C_PCS
    add     x5, x5, x3, lsl #5
    ldr     x7, [x5]
    cbz     x7, 13f
    cmp     x7, x2
    b.ne    15f
    ldr     x7, [x5, #16]
    cmp     x7, x0
    b.eq    14f
15: add     x3, x3, #1
    and     x3, x3, #63
    subs    w8, w8, #1
    b.ne    12b
    add     x5, x4, #C_PC_OTHER
    atomic_inc x5
    b       20f
13: str     x0, [x5, #16]           /* lr first: a pair is matched by its pc */
    str     x2, [x5]
14: add     x5, x5, #8
    atomic_inc x5

20: str     xzr, [x4, #C_REP_FAR]
    ldp     x16, x17, [sp, #0x10]
    ldp     x0, x1, [sp], #0x70
    mov     w0, #0
    svc     #0x28                   /* ReturnFromException(0): resume */
    brk     #0

    /* The map failed (w0). Out of memory (LimitReached or OutOfMemory, see
       o2n_commit_rc_waits): ask the supervisor for a reclaim pass
       (oom_want), wait 5 ms and try again, up to OOM_TRIES times (2 s).
       Other faulting threads wait to enter meanwhile; the supervisor's
       prescan reads only what QueryMemory shows readable, so it never
       waits here (reclaim.c). Then, or for any other result, record it and
       let the crash path report it. */
30: mov     w6, #0x0801
    movk    w6, #0x1, lsl #16       /* RC_LIMIT */
    cmp     w0, w6
    b.eq    32f
    mov     w6, #RC_NOMEM
    cmp     w0, w6
    b.ne    33f
32: ldr     x6, [sp, #0x68]
    cmp     x6, #OOM_TRIES
    b.hs    33f
    add     x6, x6, #1
    str     x6, [sp, #0x68]
    mov     w6, #1
    str     w6, [x4, #C_OOM_WANT]
    add     x5, x4, #C_OOM_WAITS
    atomic_inc x5
    ring_swap_bell
    movz    x0, #0x4b40
    movk    x0, #0x4c, lsl #16      /* 5000000 ns */
    svc     #0x0B                   /* SleepThread: clears x8..x17 */
    ldp     x2, x8, [sp, #0x20]
    load_state x4
    ldr     w7, [x4, #C_SHIFT]
    mov     x1, #1
    lsl     x1, x1, x7              /* chunk size */
    mov     x0, x2
    b       16b
33: ldr     w6, [x4, #C_FAIL_RC]
    cbnz    w6, 31f
    str     w0, [x4, #C_FAIL_RC]
    str     x2, [x4, #C_FAIL_ADDR]
31: ldr     w6, [x4, #C_FAIL_COUNT]
    add     w6, w6, #1
    str     w6, [x4, #C_FAIL_COUNT]
    ldp     x16, x17, [sp, #0x10]
    ldp     x0, x1, [sp], #0x70

    /* Not lazy memory's. A fault in the range the give-back covers
       (o2n/giveback.h): a translation fault in a chunk given back maps it
       again (64 KiB), clears its bit and resumes; out of memory, it asks for
       a reclaim pass and waits 5 ms between maps, up to OOM_TRIES times.
       With `own` set, a permission fault there and a translation fault in a
       chunk whose bit is clear go to the repeats above (x4 the lazy state,
       x2 the address), which resume until the access goes through and give
       up to the crash path after about half a second. Anything else goes to
       the crash path, with x0, x1, x9..x30 and sp as the kernel left them. */
90: cbz     x1, 99f
    ldr     w2, [x1, #F_ESR]
    lsr     w3, w2, #26
    cmp     w3, #0x24               /* data abort from EL0 */
    b.ne    99f
    and     w3, w2, #0x3c           /* DFSC[5:2]: 0b0001 translation, 0b0011 permission */
    adrp    x4, g_o2n_gb
    add     x4, x4, :lo12:g_o2n_gb
    ldr     x5, [x4, #GB_BITS]
    cbz     x5, 99f
    ldr     x2, [x1, #F_FAR]
    ldr     x6, [x4, #GB_BASE]
    ldr     x7, [x4, #GB_SIZE]
    sub     x6, x2, x6
    cmp     x6, x7
    b.hs    99f
    lsr     x8, x6, #16             /* chunk index (O2N_GB_SHIFT) */
    cmp     w3, #0x04
    b.eq    91f
    cmp     w3, #0x0c
    b.ne    99f
    ldr     w6, [x4, #GB_OWN]       /* a permission fault: a reclaim's read-only moment */
    cbz     w6, 99f
    load_state x4
    b       4b
91: lsr     x6, x8, #6
    ldr     x6, [x5, x6, lsl #3]
    lsr     x6, x6, x8
    tbnz    x6, #0, 92f
    ldr     w6, [x4, #GB_OWN]       /* bit clear: mapped again meanwhile, or a fault of its own */
    cbz     w6, 99f
    load_state x4
    b       4b
92: and     x2, x2, #0xffffffffffff0000
    sub     sp, sp, #0x70           /* x0, x1, x9..x17, the chunk index, the chunk, waits */
    stp     x0, x1, [sp, #0x00]
    stp     x9, x10, [sp, #0x10]
    stp     x11, x12, [sp, #0x20]
    stp     x13, x14, [sp, #0x30]
    stp     x15, x16, [sp, #0x40]
    stp     x17, x8, [sp, #0x50]
    stp     x2, xzr, [sp, #0x60]
93: ldr     x0, [sp, #0x60]
    mov     x1, #0x10000
    svc     #0x2C                   /* MapPhysicalMemory(chunk, 64 KiB): clears x8..x17 */
    cbz     w0, 95f
    mov     w6, #0x0801
    movk    w6, #0x1, lsl #16       /* RC_LIMIT */
    cmp     w0, w6
    b.eq    94f
    mov     w6, #RC_NOMEM
    cmp     w0, w6
    b.ne    95f
94: ldr     x6, [sp, #0x68]
    cmp     x6, #OOM_TRIES
    b.hs    95f
    add     x6, x6, #1
    str     x6, [sp, #0x68]
    load_state x4
    mov     w6, #1
    str     w6, [x4, #C_OOM_WANT]
    add     x5, x4, #C_OOM_WAITS
    atomic_inc x5
    ring_swap_bell
    movz    x0, #0x4b40
    movk    x0, #0x4c, lsl #16      /* 5000000 ns */
    svc     #0x0B                   /* SleepThread: clears x8..x17 */
    b       93b
95: mov     w6, w0
    ldp     x9, x10, [sp, #0x10]    /* the SVC return cleared x8..x17 */
    ldp     x11, x12, [sp, #0x20]
    ldp     x13, x14, [sp, #0x30]
    ldp     x15, x16, [sp, #0x40]
    ldp     x17, x8, [sp, #0x50]
    ldp     x0, x1, [sp, #0x00]
    add     sp, sp, #0x70
    cbnz    w6, 99f
    adrp    x4, g_o2n_gb
    add     x4, x4, :lo12:g_o2n_gb
    ldr     x5, [x4, #GB_BITS]
    lsr     x6, x8, #6
    add     x5, x5, x6, lsl #3
    and     x6, x8, #63
    mov     x3, #1
    lsl     x3, x3, x6
41: ldaxr   x6, [x5]                /* bits[idx / 64] &= ~(1 << (idx % 64)) */
    bic     x7, x6, x3
    stlxr   w2, x7, [x5]
    cbnz    w2, 41b
    tst     x6, x3
    b.eq    43f                     /* cleared meanwhile: counted there */
    add     x5, x4, #GB_OUT
42: ldxr    x6, [x5]
    mov     x7, #0x10000
    cmp     x6, x7
    csel    x7, x7, x6, hs
    sub     x6, x6, x7
    stxr    w2, x6, [x5]
    cbnz    w2, 42b
    add     x5, x4, #GB_TAKEN
44: ldxr    x6, [x5]
    add     x6, x6, #0x10000
    stxr    w2, x6, [x5]
    cbnz    w2, 44b
    add     x5, x4, #GB_FAULTS
    atomic_inc x5
43: mov     w0, #0
    svc     #0x28                   /* ReturnFromException(0): resume */
    brk     #0

99: b       __real___libnx_exception_entry
    .size   __wrap___libnx_exception_entry, . - __wrap___libnx_exception_entry

    /* int o2n_safe_all_zero(const void *p, size_t n): 1 if the n bytes at p
       (8-byte aligned, n a multiple of 8) are all zero, 0 if not, -1 if a
       read faulted (the entry above resumes at the fix-up). */
    .global o2n_safe_all_zero
    .type   o2n_safe_all_zero, %function
    .balign 4
o2n_safe_all_zero:
    add     x2, x0, x1
1:  cmp     x0, x2
    b.hs    3f
o2n_safe_all_zero_load:
    ldr     x3, [x0], #8
    cbz     x3, 1b
    mov     w0, #0
    ret
3:  mov     w0, #1
    ret
o2n_safe_all_zero_fix:
    mov     w0, #-1
    ret
    .size   o2n_safe_all_zero, . - o2n_safe_all_zero

/* uint32_t o2n_commit_svc_map(uint64_t addr, uint64_t size) and the unmap:
   raw SVCs, safe on game threads. */
    .section .text.o2n_commit_svc, "ax", %progbits
    .global o2n_commit_svc_map
    .type   o2n_commit_svc_map, %function
    .balign 4
o2n_commit_svc_map:
    svc     #0x2C
    ret
    .size   o2n_commit_svc_map, . - o2n_commit_svc_map

    .global o2n_commit_svc_unmap
    .type   o2n_commit_svc_unmap, %function
    .balign 4
o2n_commit_svc_unmap:
    svc     #0x2D
    ret
    .size   o2n_commit_svc_unmap, . - o2n_commit_svc_unmap

/*
 * void o2n_commit_test_regs(uint64_t addr): the boot self-test of resuming.
 * Loads known values into x1..x30 (not x18), v0..v31 and NZCV, stores to
 * addr (unmapped: the entry above must map it and resume), then dumps them
 * at addr: x0 at +0, x_n at +8n, NZCV at +0x100, q_n at +0x200 + 16n.
 */
    .section .text.o2n_commit_test_regs, "ax", %progbits
    .global o2n_commit_test_regs
    .type   o2n_commit_test_regs, %function
    .balign 4
o2n_commit_test_regs:
    stp     x29, x30, [sp, #-0xa0]!
    stp     x19, x20, [sp, #0x10]
    stp     x21, x22, [sp, #0x20]
    stp     x23, x24, [sp, #0x30]
    stp     x25, x26, [sp, #0x40]
    stp     x27, x28, [sp, #0x50]
    stp     d8, d9, [sp, #0x60]
    stp     d10, d11, [sp, #0x70]
    stp     d12, d13, [sp, #0x80]
    stp     d14, d15, [sp, #0x90]

    .irp n, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    mov     x1, #(0x5100 + \n)
    dup     v\n\().2d, x1
    .endr
    mov     x1, #0x60000000         /* Z and C set */
    msr     nzcv, x1
    .irp n, 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,19,20,21,22,23,24,25,26,27,28,29,30
    mov     x\n, #(0xa500 + \n)
    .endr

    str     xzr, [x0]               /* first touch */

    str     x0, [x0]
    stp     x1, x2, [x0, #0x08]
    stp     x3, x4, [x0, #0x18]
    stp     x5, x6, [x0, #0x28]
    stp     x7, x8, [x0, #0x38]
    stp     x9, x10, [x0, #0x48]
    stp     x11, x12, [x0, #0x58]
    stp     x13, x14, [x0, #0x68]
    stp     x15, x16, [x0, #0x78]
    str     x17, [x0, #0x88]
    str     x19, [x0, #0x98]
    stp     x20, x21, [x0, #0xa0]
    stp     x22, x23, [x0, #0xb0]
    stp     x24, x25, [x0, #0xc0]
    stp     x26, x27, [x0, #0xd0]
    stp     x28, x29, [x0, #0xe0]
    str     x30, [x0, #0xf0]
    mrs     x1, nzcv
    str     x1, [x0, #0x100]
    add     x1, x0, #0x200
    stp     q0, q1, [x1, #0x000]
    stp     q2, q3, [x1, #0x020]
    stp     q4, q5, [x1, #0x040]
    stp     q6, q7, [x1, #0x060]
    stp     q8, q9, [x1, #0x080]
    stp     q10, q11, [x1, #0x0a0]
    stp     q12, q13, [x1, #0x0c0]
    stp     q14, q15, [x1, #0x0e0]
    stp     q16, q17, [x1, #0x100]
    stp     q18, q19, [x1, #0x120]
    stp     q20, q21, [x1, #0x140]
    stp     q22, q23, [x1, #0x160]
    stp     q24, q25, [x1, #0x180]
    stp     q26, q27, [x1, #0x1a0]
    stp     q28, q29, [x1, #0x1c0]
    stp     q30, q31, [x1, #0x1e0]

    ldp     d8, d9, [sp, #0x60]
    ldp     d10, d11, [sp, #0x70]
    ldp     d12, d13, [sp, #0x80]
    ldp     d14, d15, [sp, #0x90]
    ldp     x19, x20, [sp, #0x10]
    ldp     x21, x22, [sp, #0x20]
    ldp     x23, x24, [sp, #0x30]
    ldp     x25, x26, [sp, #0x40]
    ldp     x27, x28, [sp, #0x50]
    ldp     x29, x30, [sp], #0xa0
    ret
    .size   o2n_commit_test_regs, . - o2n_commit_test_regs
