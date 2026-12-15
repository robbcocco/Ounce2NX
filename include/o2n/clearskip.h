/* Repeated clears, for the NVN replay (nvn_dk.c, gpu_clear_skip).
 *
 * A game may clear the same target twice with nothing drawn in between,
 * such as a depth shadow map cleared whole once per cascade. The second
 * clear changes nothing: the memory already holds those values.
 *
 * The replay reports each clear it is about to send, each render-target
 * bind, and every other record. A clear is left out only when all of these
 * hold:
 *  - the same targets are bound (byte-equal records, views included);
 *  - the clear values and masks are the same;
 *  - its scissor rectangle lies inside the one the armed clear used;
 *  - since the armed clear, only records came that write no memory and
 *    change nothing a clear depends on (the replay's list: viewports,
 *    scissors, barriers, some pipeline state, binds of the same targets).
 *    Every other record disarms it (default-deny).
 * The start and the end of every submit disarm it too. Other queues, CPU
 * writes and texture uploads happen between the service thread's calls,
 * never inside the replay of one submit.
 *
 * Only one clear is armed at a time. A clear that is sent replaces it, so
 * a clear of another texture over the same memory cannot leave a stale
 * entry behind.
 *
 * Portable: it builds on the PC as is. Service thread only.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define O2N_CS_TARGETS_MAX 256u /* the bound targets, as the replay records them */
#define O2N_CS_VALUES_MAX 32u   /* the clear's kind, values and masks */

typedef struct {
    bool armed;
    uint32_t targets_size, values_size;
    uint8_t targets[O2N_CS_TARGETS_MAX];
    uint8_t values[O2N_CS_VALUES_MAX];
    uint64_t x0, y0, x1, y1; /* the armed clear's scissor; x1 and y1 exclusive */
} O2nClearSkip;

/* Nothing armed: the next clear is sent. */
void o2n_cs_reset(O2nClearSkip *s);

/* A render-target bind. The armed clear stays armed only if these targets
   are byte-equal to the ones it cleared. */
void o2n_cs_bind(O2nClearSkip *s, const void *targets, uint32_t size);

/* A clear the replay is about to send. targets: the bound targets (as for
   o2n_cs_bind). values: the clear's kind, values and masks. The scissor
   rectangle is (x, y, w, h); have_scissor false means it is unknown.
   Returns true when the clear repeats the armed one: leave it out.
   Otherwise the clear is to be sent, and it becomes the armed clear (none
   when the scissor is unknown or a size is too large). */
bool o2n_cs_clear(O2nClearSkip *s, const void *targets, uint32_t targets_size,
                  const void *values, uint32_t values_size, bool have_scissor, uint32_t x,
                  uint32_t y, uint32_t w, uint32_t h);
