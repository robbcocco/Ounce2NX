/*
 * ldr:ro, answered by the runtime (o2n/nro.h for the load itself, o2n/ipc.h
 * for the session). The game's requests reach serve() on the graphics
 * service thread (o2n_gfx_run), which has libnx state: the patch area's
 * memory, virtmem and the SHA-256 unit. Requests are served one at a time
 * there, so g_ro needs no lock.
 */
#include <errno.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>
#include <sys/stat.h>

#include "o2n/heapalias.h"
#include "o2n/config.h"
#include "o2n/gamelog.h"
#include "o2n/gate.h"
#include "o2n/gfx.h"
#include "o2n/ipc.h"
#include "o2n/loader.h"
#include "o2n/log.h"
#include "o2n/nro.h"
#include "o2n/util.h"

/* A load hashes, rewrites and maps tens of MiB, and may wait for memory
   reclaims (up to 2 s per range). */
#define RO_TIMEOUT_MS 30000u
#define CODE_GUARD 0x10000
#define SAVE_CHUNK (1u << 20)

static O2nRo g_ro;
static uint32_t g_plain_logged;

static uint32_t op_commit(void *ctx, uint64_t addr, uint64_t size)
{
    (void)ctx;
    return o2n_gate_commit(addr, size);
}

static void op_hold(void *ctx, uint64_t a, uint64_t a_size, uint64_t b, uint64_t b_size)
{
    (void)ctx;
    o2n_gate_hold(a, a_size, b, b_size);
}

/* Memory state Normal (5: heap and MapPhysicalMemory memory), read-write,
   no attribute: what svcMapProcessCodeMemory takes as its source (kernel
   source, KPageTableBase::MapCodeMemory). In the heap as code-memory
   aliases (o2n/heapalias.h) state 9 too: op_map maps the memory behind it. */
static bool op_plain(void *ctx, uint64_t addr, uint64_t size)
{
    (void)ctx;
    for (uint64_t at = addr; at < addr + size;) {
        MemoryInfo mi;
        u32 pi;
        if (R_FAILED(svcQueryMemory(&mi, &pi, at)) ||
            (mi.type != 0x05 &&
             !(mi.type == MemType_ModuleCodeMutable && o2n_heap_inside(at, 1))) ||
            mi.perm != Perm_Rw || mi.attr != 0) {
            if (g_plain_logged++ < 4) {
                O2N_ERR("ldr:ro: 0x%lx: memory 0x%lx..0x%lx has state 0x%x, perm %u, attr 0x%x; "
                        "a module's memory must be plain read-write (0x5, 3, 0)",
                        (unsigned long)at, (unsigned long)mi.addr,
                        (unsigned long)(mi.addr + mi.size), mi.type, mi.perm, mi.attr);
            }
            return false;
        }
        at = mi.addr + mi.size;
    }
    return true;
}

static bool op_readable(void *ctx, uint64_t addr, uint64_t size)
{
    (void)ctx;
    return o2n_gate_readable(addr, size);
}

static void op_sha256(void *ctx, const void *data, uint64_t size, uint8_t out[32])
{
    (void)ctx;
    sha256CalculateHash(out, data, size);
}

static void *op_alloc(void *ctx, uint64_t size)
{
    (void)ctx;
    void *p = memalign(0x1000, size);
    if (p) {
        memset(p, 0, size);
    } else {
        struct mallinfo mi = mallinfo();
        O2N_ERR("ldr:ro: no 0x%lx bytes in the runtime heap for a patch area (%lu KiB in use, "
                "%lu KiB free in the arena)",
                (unsigned long)size, (unsigned long)(mi.uordblks >> 10),
                (unsigned long)(mi.fordblks >> 10));
    }
    return p;
}

static void op_release(void *ctx, void *p)
{
    (void)ctx;
    free(p);
}

static void op_lock(void *ctx, bool on)
{
    (void)ctx;
    if (on) {
        virtmemLock();
    } else {
        virtmemUnlock();
    }
}

static uint64_t op_find(void *ctx, uint64_t size)
{
    (void)ctx;
    return (uint64_t)(uintptr_t)virtmemFindCodeMemory(size, CODE_GUARD);
}

/* A source in the aliased heap is taken back from the game's address and
   mapped from the memory behind it (o2n_heap_lend), which the kernel takes
   as plain memory; on a failure, or when the module is unmapped, it is shown
   at the game's address again. While the module is mapped the source cannot
   be touched, as on the Switch. */
static uint32_t op_map(void *ctx, uint64_t dst, uint64_t src, uint64_t size)
{
    (void)ctx;
    uint32_t rc;
    Handle self = o2n_loader_self(&rc);
    if (!self) {
        return rc;
    }
    uint64_t from = o2n_heap_lend(src, size, &rc);
    if (!from) {
        return rc;
    }
    rc = svcMapProcessCodeMemory(self, dst, from, size);
    if (rc && from != src) {
        o2n_heap_reshow(src, size);
    }
    return rc;
}

static uint32_t op_unmap(void *ctx, uint64_t dst, uint64_t src, uint64_t size)
{
    (void)ctx;
    uint32_t rc;
    Handle self = o2n_loader_self(&rc);
    if (!self) {
        return rc;
    }
    uint64_t from = o2n_heap_b(src);
    rc = svcUnmapProcessCodeMemory(self, dst, from, size);
    if (!rc && from != src) {
        /* The module is gone either way: a failed show is counted
           (o2n_heap_reshow) and healed by the next touch. */
        o2n_heap_reshow(src, size);
    }
    return rc;
}

static uint32_t op_protect(void *ctx, uint64_t addr, uint64_t size, uint32_t perm)
{
    (void)ctx;
    uint32_t rc;
    Handle self = o2n_loader_self(&rc);
    return self ? svcSetProcessMemoryPermission(self, addr, size, perm) : rc;
}

/* Keeps each module the game loads once, as the game handed it over, in
   <game folder>/modules/<build ID>.nro: the PC shader extractor reads the
   shaders and archive tables in it (docs/usage.md, "Shader pack"). A
   module already there is left alone. A failure is logged and the load
   goes on. */
static void op_save(void *ctx, const void *img, uint64_t size, const uint8_t build_id[32],
                    const char *name)
{
    (void)ctx;
    const char *game = o2n_nvn_game_dir();
    char bid[33], dir[O2N_PATH_MAX], path[O2N_PATH_MAX], part[O2N_PATH_MAX];
    o2n_build_id_hex(build_id, bid);
    struct stat st;
    if (!game[0] ||
        snprintf(dir, sizeof(dir), "%s/%s", game, O2N_MODULE_DIR) >= (int)sizeof(dir) ||
        snprintf(path, sizeof(path), "%s/%s.nro", dir, bid) >= (int)sizeof(path) ||
        snprintf(part, sizeof(part), "%s.part", path) >= (int)sizeof(part)) {
        O2N_ERR("ldr:ro: %s (build %s) is not saved: no game folder, or its path is too long",
                name, bid);
        return;
    }
    if (stat(path, &st) == 0 && (uint64_t)st.st_size == size) {
        return;
    }
    u64 t0 = armGetSystemTick();
    if (mkdir(dir, 0777) != 0 && errno != EEXIST) {
        O2N_ERR("ldr:ro: %s (build %s) is not saved: making %s failed (errno %d)", name, bid,
                dir, errno);
        return;
    }
    const uint8_t *p = img;
    uint64_t done = 0;
    int e = 0;
    FILE *f = fopen(part, "wb");
    if (f) {
        while (done < size) {
            size_t n = size - done < SAVE_CHUNK ? (size_t)(size - done) : SAVE_CHUNK;
            if (fwrite(p + done, 1, n, f) != n) {
                break;
            }
            done += n;
        }
        e = errno;
        if (fclose(f) != 0 && done == size) {
            done = 0;
            e = errno;
        }
    } else {
        e = errno;
    }
    if (done == size) {
        remove(path);
        if (rename(part, path) != 0) {
            done = 0;
            e = errno;
        }
    }
    if (done != size) {
        remove(part);
        O2N_ERR("ldr:ro: %s (build %s) is not saved: writing %s stopped after %lu of %lu bytes "
                "(errno %d); the PC shader extractor reads it (sdftp.py pull-modules)",
                name, bid, path, (unsigned long)done, (unsigned long)size, e);
        return;
    }
    unsigned long ms = (unsigned long)(armTicksToNs(armGetSystemTick() - t0) / 1000000);
    O2N_INFO("module saved: %s build %s, %lu.%lu MiB in %lu ms -> %s (sdftp.py pull-modules "
             "copies it to the PC for the shader extractor)",
             name, bid, (unsigned long)(size >> 20), (unsigned long)(((size & 0xfffff) * 10) >> 20),
             ms, path);
}

static const O2nRoOps k_ops = {
    NULL,        op_commit, op_hold, op_plain, op_readable, op_sha256, op_alloc,
    op_release,  op_lock,   op_find, op_map,   op_unmap,    op_protect, op_save,
};

/* Names for addresses in the log, crash and stall reports (gate.c
   o2n_gate_describe): the module and its patch area. Entries of unloaded
   modules are reused. */
static void gate_name(const char *name, uint64_t start, uint64_t end)
{
    uint32_t n = __atomic_load_n(&g_o2n_gate.module_count, __ATOMIC_ACQUIRE);
    O2nGateModule *gm = NULL;
    for (uint32_t k = 0; k < n && !gm; k++) {
        if (!g_o2n_gate.modules[k].end) {
            gm = &g_o2n_gate.modules[k];
        }
    }
    if (!gm && n < O2N_GATE_MAX_MODULES) {
        gm = &g_o2n_gate.modules[n];
        gm->end = 0;
        __atomic_store_n(&g_o2n_gate.module_count, n + 1, __ATOMIC_RELEASE);
    }
    if (!gm) {
        O2N_INFO("ldr:ro: no room to name %s in the log (%u modules)", name,
                 O2N_GATE_MAX_MODULES);
        return;
    }
    o2n_strlcpy(gm->name, name, sizeof(gm->name));
    gm->start = start;
    __atomic_store_n(&gm->end, end, __ATOMIC_RELEASE);
}

static void gate_unname(uint64_t start, uint64_t end)
{
    uint32_t n = __atomic_load_n(&g_o2n_gate.module_count, __ATOMIC_ACQUIRE);
    for (uint32_t k = 0; k < n; k++) {
        O2nGateModule *gm = &g_o2n_gate.modules[k];
        if (gm->start >= start && gm->end <= end && gm->end) {
            __atomic_store_n(&gm->end, 0, __ATOMIC_RELEASE);
        }
    }
}

static uint32_t load(O2nIpcRoReq *q)
{
    char err[200] = "";
    O2nRoLoadInfo info;
    u64 t0 = armGetSystemTick();
    uint32_t rc = o2n_ro_map(&g_ro, &k_ops, q->arg[0], q->arg[1], q->arg[2], q->arg[3], &q->out,
                             &info, err, sizeof(err));
    unsigned long ms = (unsigned long)(armTicksToNs(armGetSystemTick() - t0) / 1000000);
    if (rc) {
        O2N_ERR("ldr:ro: loading the module at 0x%lx (0x%lx bytes, bss 0x%lx bytes at 0x%lx) "
                "failed after %lu ms: %s -> 0x%x",
                (unsigned long)q->arg[0], (unsigned long)q->arg[1], (unsigned long)q->arg[3],
                (unsigned long)q->arg[2], ms, err, rc);
        return rc;
    }
    const O2nRoModule *m = &g_ro.mod[info.slot];
    char bid[33];
    o2n_build_id_hex(m->build_id, bid);
    gate_name(m->name, m->base, m->base + m->nro_size + m->bss_size);
    char pn[12];
    o2n_snprintf(pn, sizeof(pn), "%s.patch", m->name);
    gate_name(pn, m->start, m->base);
    const O2nRewriteStats *st = &info.st;
    O2N_INFO_LONG("ldr:ro: %s build %s from 0x%lx (0x%lx bytes; text 0x%lx, ro 0x%lx, data "
                  "0x%lx; bss 0x%lx bytes from 0x%lx): its SHA-256 is in a registered NRR; "
                  "ret_pac %u nop %u rcpc %u lse %u svc %u tick %u; patch area 0x%lx bytes, %lu "
                  "words used; %d hook(s); %d game_log/probe(s); %d profile patch(es); %u map "
                  "retr%s; %lu ms",
                  m->name, bid, (unsigned long)m->nro_src, (unsigned long)m->nro_size,
                  (unsigned long)m->text_size, (unsigned long)m->ro_size,
                  (unsigned long)(m->nro_size - m->text_size - m->ro_size),
                  (unsigned long)m->bss_size, (unsigned long)m->bss_src,
                  st->sites[O2N_SITE_RET_PAC], st->sites[O2N_SITE_NOP],
                  st->sites[O2N_SITE_RCPC], st->sites[O2N_SITE_LSE], st->sites[O2N_SITE_SVC],
                  st->sites[O2N_SITE_TICK], (unsigned long)m->patch_size,
                  (unsigned long)info.patch_used, info.hooks, info.entries, info.patches,
                  info.map_retries,
                  info.map_retries == 1 ? "y" : "ies", ms);
    O2N_INFO("mapped %-8s at 0x%lx (patch area at 0x%lx)", m->name, (unsigned long)m->base,
             (unsigned long)m->start);
    return 0;
}

static uint32_t serve(void *ctx)
{
    O2nIpcRoReq *q = ctx;
    char err[160] = "";
    uint32_t rc;
    switch (q->cmd) {
    case 0:
        return load(q);
    case 1: {
        int slot;
        uint64_t start = 0, end = 0;
        for (int k = 0; k < O2N_RO_MAX_NRO; k++) {
            if (g_ro.mod[k].base && g_ro.mod[k].base == q->arg[0]) {
                start = g_ro.mod[k].start;
                end = g_ro.mod[k].base + g_ro.mod[k].nro_size + g_ro.mod[k].bss_size;
            }
        }
        rc = o2n_ro_unmap(&g_ro, &k_ops, q->arg[0], &slot, err, sizeof(err));
        if (rc) {
            O2N_ERR("ldr:ro: unloading the module at 0x%lx: %s -> 0x%x", (unsigned long)q->arg[0],
                    err, rc);
        } else {
            gate_unname(start, end);
            O2N_INFO("ldr:ro: the module at 0x%lx is unloaded; its memory is the game's again",
                     (unsigned long)q->arg[0]);
        }
        return rc;
    }
    case 2:
    case 10:
        rc = o2n_ro_register(&g_ro, &k_ops, q->arg[0], q->arg[1], err, sizeof(err));
        if (rc) {
            O2N_ERR("ldr:ro: registering the NRR at 0x%lx (0x%lx bytes): %s -> 0x%x",
                    (unsigned long)q->arg[0], (unsigned long)q->arg[1], err, rc);
        } else {
            O2N_INFO("ldr:ro: NRR at 0x%lx (0x%lx bytes) registered: %s",
                     (unsigned long)q->arg[0], (unsigned long)q->arg[1], err);
        }
        return rc;
    case 3:
        rc = o2n_ro_unregister(&g_ro, q->arg[0]);
        O2N_INFO("ldr:ro: unregistering the NRR at 0x%lx -> 0x%x", (unsigned long)q->arg[0], rc);
        return rc;
    default:
        return O2N_IPC_RC_UNKNOWN_COMMAND;
    }
}

void o2n_ro_setup(const O2nRewriteOptions *opt)
{
    memset(&g_ro, 0, sizeof(g_ro));
    g_ro.opt = *opt;
    g_ro.hooks = g_o2n_gfx_hooks;
    g_ro.hook_count = g_o2n_gfx_hook_count;
    o2n_ipc_set_ro(serve, o2n_gfx_run, RO_TIMEOUT_MS);
}

void o2n_ro_set_entries(const O2nPatch *game_log, uint32_t game_log_count, const O2nPatch *probe,
                        uint32_t probe_count)
{
    g_ro.game_log = game_log;
    g_ro.game_log_count = game_log_count;
    g_ro.game_log_target = (uint64_t)(uintptr_t)o2n_game_log_entry;
    g_ro.probe = probe;
    g_ro.probe_count = probe_count;
    g_ro.probe_target = (uint64_t)(uintptr_t)o2n_probe_entry;
}

void o2n_ro_set_patches(const O2nPatch *patches, uint32_t count, O2nPatchTextFn text, void *ctx)
{
    g_ro.patches = patches;
    g_ro.patch_count = count;
    g_ro.text = text;
    g_ro.text_ctx = ctx;
}
