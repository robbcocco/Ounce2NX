/*
 * Address spans that do not overlap, sorted, for "which span holds this
 * address" from any thread while one writer thread changes them (a sequence
 * count: a reader that sees the writer at work, or the count change under
 * it, tries again and after a few tries gives up). nvn.c keeps the GPU
 * memory blocks the runtime gave the game in one, so a buffer address the
 * game gives is found with a binary search instead of a walk over every pool
 * (nvn.c, game_buf_addr), and the replay finds the CPU address of GPU
 * memory the same way (each span keeps its block's pool offset in aux).
 * Portable: tested on the host.
 */
#ifndef O2N_SPANSET_H
#define O2N_SPANSET_H

#include <stdbool.h>
#include <stdint.h>

#define O2N_SPANSET_CAP 4096u

typedef struct {
    uint64_t lo, hi; /* [lo, hi) */
    uint32_t tag, aux; /* aux: the writer's own value for the span */
} O2nSpan;

typedef struct {
    uint32_t seq;  /* odd while the writer changes the spans */
    uint32_t n;
    uint32_t lost; /* an add found no room or overlapped a span: finds give up */
    uint32_t pad;
    O2nSpan e[O2N_SPANSET_CAP];
} O2nSpanSet;

/* The writer (one thread). Adds [lo, hi) with tag and aux; an empty span is
   left out. False when it found no room or overlaps a span: then lost is set
   and every later find gives up (the caller falls back to its own search). */
bool o2n_spanset_add(O2nSpanSet *s, uint64_t lo, uint64_t hi, uint32_t tag, uint32_t aux);
/* The writer. Takes out every span with tag; returns how many. */
uint32_t o2n_spanset_drop(O2nSpanSet *s, uint32_t tag);
/* Any thread. 1: a span holds a (*tag its tag), 0: none does, -1: no answer
   (the writer was at work for every try, or lost is set). */
int o2n_spanset_find(const O2nSpanSet *s, uint64_t a, uint32_t *tag);
/* Any thread. As o2n_spanset_find, with the whole span (lo, hi, tag, aux)
   in *out when one holds a. */
int o2n_spanset_find_span(const O2nSpanSet *s, uint64_t a, O2nSpan *out);

#endif
