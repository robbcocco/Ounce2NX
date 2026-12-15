#pragma once

/* The code-memory alias probe (src/runtime/zalias_probe.c): with the game.ini
   key zalias_probe = on, a boot test after lazy memory is set up of whether
   lazy heap chunks can be code-memory aliases of private memory (RAM
   compression without the zero-read gap). Logs a few lines per probe;
   everything it maps is given back before game entry. */

#include <deko3d.h>

void o2n_zalias_probe(void);

/* The probe's GPU part, at the first deko3d device after the boot probe
   passed: an aliased chunk as a memory block, read and written by the GPU.
   Does nothing without the boot probe, and after its first call. */
void o2n_zalias_probe_gpu(DkDevice dev);
