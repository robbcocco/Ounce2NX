/*
 * The frame rate for SaltyNX overlays (o2n/fpsblock.h). Boot: the launcher
 * thread looks for the NX-FPS block that SaltyNX's core put in a shared
 * memory page at process start. Presents: the NVN service thread updates it,
 * and as it sends the game's commands notes their render target, viewport
 * and scissor sizes for the resolution tables.
 *
 * The boot log shows three things:
 *  - the first word of libnx's svcSetHeapSize. SaltyNX's core patches the
 *    SDK's form of that wrapper (str x0, [sp, #-16]!; svc 1), which is also
 *    libnx's, with a branch to its own heap shift (ldr x4, #8);
 *  - each shared memory mapping of the process and its permission;
 *  - whether a read-write one holds an NX-FPS block, and where.
 */

#include <switch.h>

#include <stdbool.h>
#include <stdint.h>

#include "o2n/fpsblock.h"
#include "o2n/log.h"

#define WORD_UNPATCHED 0xF81F0FE0u /* str x0, [sp, #-16]! */
#define WORD_SALTYNX 0x58000044u   /* ldr x4, #8 (SaltyNX's svc patch) */
#define QUERY_MAX 4096u            /* mappings walked at most */

static uint8_t *g_block;
static O2nFpsState g_state;

void o2n_saltynx_find(void)
{
    uint32_t w = *(const volatile uint32_t *)(uintptr_t)&svcSetHeapSize;
    O2N_INFO("SaltyNX: libnx svcSetHeapSize starts with 0x%08x (%s)", w,
             w == WORD_SALTYNX     ? "patched by SaltyNX's core: SaltyNX is in this process"
             : w == WORD_UNPATCHED ? "unpatched: SaltyNX's core did not patch this process"
                                   : "unknown");
    uint64_t addr = 0;
    uint32_t shared = 0;
    for (uint32_t n = 0; n < QUERY_MAX; n++) {
        MemoryInfo mi;
        u32 pi;
        if (R_FAILED(svcQueryMemory(&mi, &pi, addr))) {
            break;
        }
        if ((mi.type & 0xff) == MemType_SharedMem) {
            shared++;
            O2N_INFO("SaltyNX: shared memory 0x%lx+0x%lx, permission %u", (unsigned long)mi.addr,
                     (unsigned long)mi.size, (unsigned)mi.perm);
            if (!g_block && (mi.perm & Perm_Rw) == Perm_Rw) {
                long off = o2n_fps_find((const uint8_t *)(uintptr_t)mi.addr, (size_t)mi.size);
                if (off >= 0) {
                    g_block = (uint8_t *)(uintptr_t)(mi.addr + (uint64_t)off);
                    O2N_INFO("SaltyNX: NX-FPS block at +0x%lx of it: overlays get the frame rate",
                             (unsigned long)off);
                }
            }
        }
        uint64_t next = mi.addr + mi.size;
        if (next <= addr) {
            break;
        }
        addr = next;
    }
    if (!g_block) {
        O2N_INFO("SaltyNX: no NX-FPS block (%u shared memory mapping(s)); overlays show no frame "
                 "rate",
                 shared);
    }
}

void o2n_saltynx_present(void)
{
    if (g_block) {
        o2n_fps_frame(g_block, &g_state, armGetSystemTick(), armGetSystemTickFreq());
    }
}

void o2n_saltynx_bind(int has_color, uint32_t depth_w, uint32_t depth_h)
{
    if (g_block) {
        o2n_fps_bind(&g_state, has_color, depth_w, depth_h);
    }
}

void o2n_saltynx_viewport(float x, float y, float w, float h)
{
    if (g_block) {
        o2n_fps_viewport(&g_state, x, y, w, h);
    }
}

void o2n_saltynx_scissor(int32_t x, int32_t y, int32_t w, int32_t h)
{
    if (g_block) {
        o2n_fps_scissor(&g_state, x, y, w, h);
    }
}
