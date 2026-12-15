#pragma once

/*
 * Serving the RomFS image (o2n/romfs.h) to the game.
 *
 * romfs_boot.c (launcher thread, before game entry): walks the dump's romfs
 * folder, builds the image, opens up to O2N_ROMFS_OPEN_AT_BOOT files on the
 * runtime's own fsp-srv session (it stays open after the runtime's sm
 * session closes), checks one read against stdio, then registers the image
 * with ipc.c for fsp-srv command 200. The console refuses open files past
 * about 500 (FS 2-5024), so the files past that budget are opened when
 * first read: at most
 * O2N_ROMFS_LAZY_OPEN of them at once, the least recently read one closed
 * for another.
 *
 * romfs_io.c (game threads, GAME_THREAD_OBJS): a Read of the game's IStorage
 * copies metadata and padding from memory and reads file data with raw
 * IFile::Read requests on those file objects, straight into the game's
 * buffer; a file opened when first read is opened and closed with raw
 * IFileSystem::OpenFile and domain Close requests. No libnx or libc call is
 * made there.
 */

#include <stdbool.h>
#include <stdint.h>

#include "o2n/romfs.h"

typedef struct O2nRomfsHandle {
    uint32_t session; /* the fsp-srv session the file object lives on */
    uint32_t object;  /* its domain object ID, 0 if the session is not a domain */
    /* A file stored in parts (o2n/romfs.h): nparts file objects in parts and
       their sizes; session and object are then part 0's. 0 for one file. */
    uint32_t nparts;
    const struct O2nRomfsHandle *parts;
    const uint64_t *part_sizes;
    /* Where the file's data starts in the file (or the run of parts): a
       packed RomFS (o2n/romfs.h) keeps every file in its data parts. */
    uint64_t base;
} O2nRomfsHandle;

/* Files open from boot, and files opened when first read open at once. */
#define O2N_ROMFS_OPEN_AT_BOOT 256u
#define O2N_ROMFS_LAZY_OPEN 128u

/* Per entry: whether the file is opened when first read, and then its file
   object (0 while closed), the reads using that object now, and whether it
   was read since the sweep for a file to close last passed it. */
typedef struct {
    uint32_t object;
    uint32_t refs;
    uint8_t lazy;
    uint8_t used;
} O2nRomfsLazy;

/* What the game read of one file (romfs_io.c counts, any thread reads). */
typedef struct {
    uint64_t reads, bytes;
    uint32_t seen; /* its first read was logged */
} O2nRomfsFileStat;

/* romfs_io.c. names and stats are indexed like handles (by O2nRomfsEntry):
   each file's path relative to the romfs folder, and its counters. */
void o2n_romfs_io_set(const O2nRomfsImage *img, const O2nRomfsHandle *handles,
                      const char *const *names, O2nRomfsFileStat *stats);
/* Ranges of files served from an overlay pack's file object instead
   (o2n/romfs.h): ov[n] sorted by entry, then offset, kept by the caller.
   Launcher thread, before game entry. */
void o2n_romfs_io_set_overlay(const O2nRovl *ov, uint32_t n, const O2nRomfsHandle *pack);
/* Files opened when first read: lazy[e] for every entry (NULL: none); the
   SD card's IFileSystem, domain object fs_object on session; root, the card
   path of the romfs folder, which the names given to o2n_romfs_io_set are
   relative to. Launcher thread, before game entry. */
void o2n_romfs_io_set_lazy(O2nRomfsLazy *lazy, uint32_t session, uint32_t fs_object,
                           const char *root);
/* Closes file entry's object if it is one opened when first read (its next
   read opens it again). */
void o2n_romfs_io_lazy_close(uint32_t entry);
/* Files opened at their first read so far, and closed (for others, or by
   o2n_romfs_io_lazy_close). Any thread. */
void o2n_romfs_io_lazy_counts(uint32_t *opens, uint32_t *closes);
/* size bytes of file entry's own data at off into addr (no overlay). */
uint32_t o2n_romfs_io_read_file(uint32_t entry, uint64_t off, uint64_t addr, uint64_t size);
/* One IFile::Read of size bytes at off into addr. *got is the byte count. */
uint32_t o2n_romfs_file_read(const O2nRomfsHandle *h, uint64_t off, uint64_t addr, uint64_t size,
                             uint64_t *got);
/* The O2nIpcRomStorage read: [off, off + size) of the image into addr. */
uint32_t o2n_romfs_io_read(uint64_t off, uint64_t addr, uint64_t size);
/* Reads served so far and their bytes (successful reads only). Any thread. */
void o2n_romfs_io_stats(uint64_t *reads, uint64_t *bytes);
/* Files the game has read from so far, of how many. Any thread. */
void o2n_romfs_io_files(uint32_t *read, uint32_t *total);
/* Ticks spent in o2n_romfs_io_read so far (successful reads). */
uint64_t o2n_romfs_io_ticks(void);
/* The longest read since the last call, in ticks; resets it. */
uint64_t o2n_romfs_io_take_max(void);
/* Logs each file read so far with its reads and bytes. Any thread. */
void o2n_romfs_io_report(void);
/* The last O2N_ROMFS_RECENT reads are kept (destination, image offset,
   size). Logs, newest first, at most max of those whose destination range
   overlaps [lo, hi), then the newest `latest` reads of any destination, each
   with its file and file offset. Any thread. */
#define O2N_ROMFS_RECENT 16384u
void o2n_romfs_io_log_recent(uint64_t lo, uint64_t hi, uint32_t max, uint32_t latest);

/* romfs_boot.c. dir is the dump's romfs folder ("sdmc:/..."), or empty.
   hide: nhide paths relative to it (files or directories) left out of the
   image, each logged (game.ini romfs_hide). Returns whether the RomFS is
   served; logs why not. */
bool o2n_romfs_start(const char *dir, const char *const *hide, uint32_t nhide);
/* After o2n_romfs_start: serves the overlay pack at path (o2n/romfs.h) if
   it is there; each range is checked against the file's size and original
   bytes and left out with a log line when they differ. */
void o2n_romfs_overlay_start(const char *path);
