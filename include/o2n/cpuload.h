/*
 * CPU time for the frame pacing report (nvn_dk.c): the CPU time each game
 * thread ran between two reports, and the time the presenting thread spent
 * in SVCs, by kind. The gate (gate.c) times that thread's SVCs; the service
 * thread reads the sums. Portable: tested on the host.
 */
#ifndef O2N_CPULOAD_H
#define O2N_CPULOAD_H

#include <stdint.h>

/* The kinds of SVC the presenting thread's SVC time is split into. */
enum {
    O2N_FW_CONDVAR, /* WaitProcessWideKeyAtomic */
    O2N_FW_LOCK,    /* ArbitrateLock */
    O2N_FW_SYNC,    /* WaitSynchronization */
    O2N_FW_ADDRESS, /* WaitForAddress */
    O2N_FW_SLEEP,   /* SleepThread, yields included */
    O2N_FW_IPC,     /* SendSyncRequest and its user-buffer forms */
    O2N_FW_OTHER,
    O2N_FW_KINDS
};

/* The longest call's origin: the SVC wrapper's caller, then return
   addresses from the game's frame chain. Eight reach past a game's frame
   function to the code that called it (in Mario Tennis: the wait in END,
   END, the game step, then the loop that runs the scene). */
#define O2N_FW_DEPTH 8

typedef struct {
    /* Sums since the start (the reader keeps its own last copy). */
    uint64_t ticks[O2N_FW_KINDS];
    uint64_t calls[O2N_FW_KINDS];
    /* The longest call since the reader last zeroed it, in ticks. The
       origin is written before it, so a reader sees it with this call or
       a later one (a report, not an exact record). */
    uint64_t longest;
    uint32_t longest_svc;
    uint64_t longest_at[O2N_FW_DEPTH];
    /* The same for the longest sleep (SleepThread), with the time it asked
       for in nanoseconds: one that asks for a fixed time and one that
       sleeps up to a deadline tell apart by it. */
    uint64_t sleep_longest;
    int64_t sleep_asked;
    uint64_t sleep_at[O2N_FW_DEPTH];
} O2nFrameWaits;

uint32_t o2n_fw_kind(uint32_t svc);
/* "condition variables" etc. */
const char *o2n_fw_kind_name(uint32_t kind);

/* CPU time per thread between two passes over the threads. Thread IDs are
   never reused, so an ID not in the table belongs to a thread that was not
   there at the last pass: all of its CPU time is new. Entries not seen in
   the last pass or this one are freed. */
#define O2N_CPU_SEEN 256
typedef struct {
    uint64_t tid;
    uint64_t cpu;
    uint32_t pass;
} O2nCpuSeen;
typedef struct {
    O2nCpuSeen e[O2N_CPU_SEEN];
    uint32_t pass;
    uint32_t full; /* threads not tracked because the table was full */
} O2nCpuTable;

void o2n_cpu_begin(O2nCpuTable *t);
/* The CPU time thread tid ran since the last pass; cpu is its total. */
uint64_t o2n_cpu_delta(O2nCpuTable *t, uint64_t tid, uint64_t cpu);

/* The n largest values seen, largest first. */
typedef struct {
    uint64_t id;
    uint64_t value;
    uint32_t extra;
} O2nTopItem;
void o2n_top_add(O2nTopItem *top, uint32_t n, uint32_t *have, uint64_t id, uint64_t value,
                 uint32_t extra);

#endif
