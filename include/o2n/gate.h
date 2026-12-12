#pragma once

/*
 * SVC gate: every `svc #n` in the game's modules is rewritten into a call to
 * o2n_svc_trampoline (see rewrite.h). The trampoline saves the caller's
 * registers and flags and calls o2n_gate_dispatch, which either answers the
 * call itself or issues the real SVC.
 *
 * Register contract seen by game code, matching the Horizon kernel: x0..x7
 * are the SVC's outputs, x16/x17 are clobbered, everything else (x8..x15,
 * x18..x30, SP, NZCV, all SIMD/FP state) is preserved.
 *
 * The gate runs on game threads, which have no libnx thread state. Code
 * reachable from it is built with -mgeneral-regs-only and must not call
 * newlib or libnx functions other than raw SVC wrappers.
 */

#include <stdbool.h>
#include <stdint.h>

#include "o2n/cpuload.h"

#define O2N_GATE_MAX_MODULES 16
#define O2N_GATE_MAX_HIDDEN 16 /* o2n, patch, o2n-heap and the stubs of each module */

typedef struct {
    uint64_t x[16]; /* x0..x15 */
    uint64_t num;   /* x16: SVC number put there by the stub */
    uint64_t x18;
    uint64_t lr;    /* return address into the stub */
    uint64_t nzcv;
    /* x19..x28 as the game had them at its svc. Only read (by the stall
       report, to show what a waiting thread works on); the C code preserves
       them, so the trampoline does not restore them. */
    uint64_t cs[10];
} O2nGateFrame;

_Static_assert(sizeof(O2nGateFrame) == 0xF0, "gate frame layout is shared with gate_asm.s");

typedef struct {
    char name[12];
    uint64_t start, end;
} O2nGateModule;

typedef enum {
    O2N_STOP_NONE = 0,
    O2N_STOP_EXIT,      /* svcExitProcess */
    O2N_STOP_BREAK,     /* svcBreak (abort, assert, panic) */
    O2N_STOP_CRASH,     /* CPU exception in a game thread */
    O2N_STOP_BAD_SVC,   /* SVC the game's NPDM does not permit */
    O2N_STOP_RETURNED,  /* game entry returned */
    O2N_STOP_RETRY,     /* game retries a failing IPC command (gate retry_stop) */
    O2N_STOP_UNIMPLEMENTED, /* game called a hooked function the runtime lacks */
    O2N_STOP_MEMORY,    /* lazy memory could not map a chunk the game touched */
    O2N_STOP_GPU_MEMORY, /* the GPU driver's memory for this process is used up */
} O2nStopReason;

typedef struct {
    int reason;      /* O2nStopReason */
    uint64_t code;   /* break reason, exception type, SVC number */
    uint64_t arg0;   /* break: result read from the buffer; crash: pc */
    uint64_t arg1;   /* crash: far */
    uint64_t site;   /* address of the SVC site or faulting pc */
    uint64_t thread_id;
    char what[96];   /* unimplemented: the function's name */
} O2nStopInfo;

typedef struct {
    /* What the game may call (its own NPDM). */
    uint8_t svc_allowed[0x100 / 8];
    bool scale_ticks;
    int main_core; /* the core its main thread starts on (0..2) */
    int main_prio; /* its main thread's priority (NPDM) */

    /* Layout. */
    O2nGateModule modules[O2N_GATE_MAX_MODULES];
    uint32_t module_count;
    uint64_t modules_start, modules_end; /* game images, reported as Code/CodeData */
    O2nGateModule hidden[O2N_GATE_MAX_HIDDEN];
    uint32_t hidden_count;               /* reported as Inaccessible */
    uint64_t cave_start, cave_end;       /* the profile's code cave (in "patch"), for names */

    /* Heap: the game's heap starts `heap_reserve` bytes into the real heap. */
    uint64_t heap_base;
    uint64_t heap_reserve;

    /* Lazy memory (o2n/commit.h): when set, the game's heap is
       [lazy_base, +lazy_cap) at the top of the alias region instead, and
       the alias region the game sees ends at lazy_base, or at lazy_side
       when the runtime keeps [lazy_side, lazy_base) for its own
       svcMapPhysicalMemory mappings (memory it can give back whole), or at
       lazy_zpool when the swap keeps [lazy_zpool, lazy_side) for the chunks
       it holds compressed (o2n/swap.h). */
    bool lazy;
    uint64_t lazy_base, lazy_cap;
    uint64_t lazy_side;   /* 0: no side range */
    uint64_t lazy_zpool;  /* 0: no compressed chunks' range */
    uint64_t lazy_alias;  /* alias region start */
    uint64_t lazy_heap;   /* heap size the reported memory totals allow */
    uint64_t lazy_used7;  /* UsedMemorySize when lazy memory started, + headroom */
    uint64_t lazy_used22; /* UsedNonSystemMemorySize likewise */

    int svc_trace; /* O2nTraceMode */
    int ipc_trace; /* O2nTraceMode */
    /* Stop a game thread after this many consecutive failures of one IPC
       command (a retry loop it would not leave by itself); 0 = never. */
    uint32_t retry_stop;

} O2nGateConfig;

extern O2nGateConfig g_o2n_gate;
extern O2nStopInfo g_o2n_stop;

/* Counters, for the periodic status line. */
typedef struct {
    uint64_t svc_calls;
    uint64_t svc_by_num[0x100];
    uint64_t threads_created;
    /* The lock spin (game.ini lock_spin, o2n/lockspin.h): the lock waits it
       checked, those that found the lock freed (no kernel wait), those that
       found another owner (the kernel handed the lock to a thread that
       waited there, or a thread took it in between: the SDK's loop checks
       again), and the clock ticks spent checking on all threads together. */
    uint64_t lock_spins, lock_spin_freed, lock_spin_moved, lock_spin_ticks;
} O2nGateStats;
extern O2nGateStats g_o2n_gate_stats;

/* game.ini lock_spin (O2N_LOCK_SPIN_*), set at boot; the gate checks game
   locks while g_o2n_lock_spin_on is set (alternate flips it with each frame
   pacing summary, in nvn_dk.c). */
extern uint32_t g_o2n_lock_spin_mode;
extern bool g_o2n_lock_spin_on;

void o2n_gate_reset(void);

/* Game threads, for the stall report: the main thread and every thread the
   game created and has not closed. Safe on any thread. */
#define O2N_GATE_MAX_THREADS 128
void o2n_gate_note_thread(uint32_t handle);
/* Copies up to max handles to out; returns how many. */
uint32_t o2n_gate_threads(uint32_t *out, uint32_t max);
/* "WaitSynchronization" etc., or "?" */
const char *o2n_gate_svc_name(uint32_t n);

/* The presenting thread (its TLS pointer, tpidrro_el0), which nvn.c sets at
   each present, and the time that thread spent in SVCs, which the gate adds
   up with plain tick reads and atomics (the frame pacing report). */
extern uint64_t g_o2n_frame_tls;
extern O2nFrameWaits g_o2n_frame_waits;

/* Where the game mapped its first shared memory of O2N_HID_SHMEM_SIZE bytes,
   the size of the HID service's (the controllers' states; libnx
   HidSharedMemory), 0 before that and after it unmaps it. The gate stores it
   with an atomic; the draw dump's button trigger reads the buttons there. */
#define O2N_HID_SHMEM_SIZE 0x40000ull
extern uint64_t g_o2n_hid_shmem;

/* For a memory reclaim, with the game's threads paused: calls fn(ctx, addr,
   size) for the memory each game thread's SVC in flight may still use (its
   arguments, IPC buffers, and the 256 KiB after each heap address in a short
   message or buffer). Returns false if that is not known for every thread
   (a reclaim must not run then). */
typedef void (*O2nGateRangeFn)(void *ctx, uint64_t addr, uint64_t size);
bool o2n_gate_inflight(O2nGateRangeFn fn, void *ctx);

/* Why o2n_gate_inflight last returned false (bits). */
#define O2N_GATE_REFUSED_NO_SLOT 1u /* a thread in the gate without an in-flight slot */
#define O2N_GATE_REFUSED_THREADS 2u /* a game thread the thread list could not hold */
#define O2N_GATE_REFUSED_IPC     4u /* an IPC message in flight it could not read */
uint32_t o2n_gate_inflight_why(void);

/* Adds two ranges (sizes 0: none) to what o2n_gate_inflight reports, for a
   runtime thread that is about to hand them to the kernel; replaces the
   previous pair. One caller at a time (ldr:ro, on the graphics service
   thread). A pass that started before the call may still take pages back:
   the caller tries its map again. */
void o2n_gate_hold(uint64_t a, uint64_t a_size, uint64_t b, uint64_t b_size);

/* Lazy memory: maps every unmapped chunk of the range now, waiting for
   reclaims when memory runs short as the exception entry does. 0, or the
   map's result. Without lazy memory: 0. Any thread. */
uint32_t o2n_gate_commit(uint64_t addr, uint64_t size);

/* The game's own physical memory: svcMapPhysicalMemory and
   svcUnmapPhysicalMemory, which the SDK's virtual address memory uses (on
   with a system resource in the npdm: StandardAllocator::Initialize(nullptr,
   size) and nn::os::AllocateMemoryPages). The lazy heap's reclaim and
   lazy heap never sees these pages, so they are counted: bytes the kernel
   newly mapped or unmapped per call, measured with QueryMemory (both SVCs
   skip the parts already in the wanted state). A map that fails for want of
   memory waits for reclaim passes like the runtime's own maps (gate.c
   phys_call). */
typedef struct {
    uint64_t mapped, peak; /* bytes now, most at once */
    uint64_t maps, unmaps; /* calls that succeeded */
    uint64_t failed;       /* maps that failed (after their waits) */
    uint64_t oom_waited;   /* maps that succeeded after waiting for a reclaim pass */
    uint64_t oom_failed;   /* maps that still failed after those waits */
    uint32_t first_rc;     /* result of the first failed map */
    uint32_t pending;      /* a map failed and no map has succeeded since */
} O2nGatePhys;
extern O2nGatePhys g_o2n_gate_phys;
/* A status line about them (supervisor), when something changed since the
   last one or final; nothing before the game's first map. */
void o2n_gate_phys_status(bool final);

/* Switches the game's heap to lazy memory (launcher thread, before entry). */
void o2n_gate_lazy_setup(uint64_t base, uint64_t cap, uint64_t heap, uint64_t alias);

/* Records the first stop and signals the supervisor. Safe on any thread. */
void o2n_gate_stop(int reason, uint64_t code, uint64_t arg0, uint64_t arg1, uint64_t site);
/* o2n_gate_stop plus a name for the report (copied). */
void o2n_gate_stop_what(int reason, uint64_t code, uint64_t arg0, uint64_t site,
                        const char *what);
/* Never returns. */
void o2n_gate_park(void) __attribute__((noreturn));
/* Logs a frame-pointer backtrace starting at frame record fp (its return
   address first) at level (O2N_LOG_*: the level of the line it belongs to,
   so the frames of a note are not shown as errors). Safe on game threads. */
void o2n_gate_log_backtrace(int level, uint64_t fp);
/* True if every page of [addr, addr + size) is mapped readable
   (svcQueryMemory). Safe on any thread. */
bool o2n_gate_readable(uint64_t addr, uint64_t size);
/* Mapped readable and writable over the whole range. */
bool o2n_gate_writable(uint64_t addr, uint64_t size);

/* Our own NSO's range, for describing launcher addresses. */
extern uint64_t g_o2n_self_start, g_o2n_self_end;

/* Formats `addr` as "module+0xoff" when it falls inside a game module or
 * the launcher ("o2n"). */
void o2n_gate_describe(uint64_t addr, char *out, unsigned outsz);

/* asm (gate_asm.s) */
void o2n_svc_trampoline(void);
/* The trampoline's return address from o2n_gate_dispatch, and the svc
   table of o2n_svc_invoke (0x80 entries of 8 bytes, entry n issues svc n):
   for the stall report's freeze profile. */
extern const uint32_t o2n_svc_trampoline_ret[];
extern const uint32_t o2n_svc_table[];
#define O2N_SVC_TABLE_BYTES (0x80u * 8u)
/* game_fp: the game's x29 at the SVC (the entry stub does not touch it). */
void o2n_gate_dispatch(O2nGateFrame *f, uint64_t game_fp);
/* Issues `svc #num` with x0..x7 from regs and stores x0..x7 back.
 * num must be < 0x80. */
void o2n_svc_invoke(uint64_t regs[8], uint32_t num);

typedef struct {
    uint64_t entry;         /* rtld (or the first module) */
    uint64_t thread_handle; /* the game main thread's own handle */
} O2nGameBoot;
/* Thread entry for the game's main thread; arg = O2nGameBoot *. */
void o2n_game_entry(void *boot);
