#pragma once

/*
 * Diagnostic files (the screen dumps, the pass readback crops, the snapshot
 * file) written to the card by the launcher's main thread, one piece of at
 * most O2N_DIAGFILE_STEP bytes each supervisor tick (o2n_diagfile_tick). The
 * graphics service thread that made the data never waits for the SD card:
 * written there, a 2 MiB screen dump would hold the game for seconds.
 *
 * The maker fills an O2nDiagFile, posts it and keeps the memory it names
 * unchanged until o2n_diagfile_busy says the file is done. The writer only
 * reads that memory (it copies it into its own buffer before each write) and
 * never calls deko3d. One thread posts (the graphics service thread).
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define O2N_DIAGFILE_STEP (64u << 10)

typedef struct {
    const void *p;
    uint64_t size;
} O2nDiagSeg;

typedef struct O2nDiagFile O2nDiagFile;

/* Fills buf (max bytes) with the file's bytes from offset at; returns how
   many (at least 1 while at < size, 0 for an error). */
typedef size_t (*O2nDiagFill)(O2nDiagFile *d, uint64_t at, uint8_t *buf, size_t max);
/* On the writer's thread once the file is closed: the maker's log line. */
typedef void (*O2nDiagDone)(O2nDiagFile *d, bool ok);

struct O2nDiagFile {
    char path[96];
    uint64_t size;
    O2nDiagFill fill;      /* NULL: the file is segs[0..nsegs), one after another */
    const O2nDiagSeg *segs;
    uint32_t nsegs;
    O2nDiagDone done;      /* may be NULL */
    void *ctx;
    /* The writer's. */
    uint32_t state; /* atomic: 0 done (free), 1 queued or being written */
    uint32_t writes, seg;
    uint64_t at, seg_at, t_post, t_open, t_write;
    bool ok;
    void *f;
};

/* Queues d; false (and d untouched) while d is busy or the queue is full. */
bool o2n_diagfile_post(O2nDiagFile *d);
bool o2n_diagfile_busy(const O2nDiagFile *d);
/* Launcher main thread, each supervisor tick: one write of the oldest file. */
void o2n_diagfile_tick(void);
/* At the stop: the queued files, for at most budget_ns; an unfinished one is
   closed as it is and logged. */
void o2n_diagfile_finish(uint64_t budget_ns);
