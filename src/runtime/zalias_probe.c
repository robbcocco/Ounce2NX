/* The code-memory alias probe (game.ini zalias_probe = on): a boot test, on
   the launcher thread before game entry, of whether lazy heap chunks can be
   code-memory aliases of private memory, and one GPU check when the game
   makes its first deko3d device.

   RAM compression (o2n/zram.h) brings a chunk back a page at a time:
   svcMapPhysicalMemory maps the page zero-filled and read-write, then the
   data is copied in. Another thread that reads the page in between reads
   zeros. The alias design closes that: the chunk's memory B is private
   (alias region), filled out of sight, and only then shown at the game's
   address G with svcMapProcessCodeMemory (G gets no access, B is hidden)
   and svcSetProcessMemoryPermission (G read-write, state AliasCodeData). A
   thread that touches G meanwhile faults instead of reading zeros.

   The probes, each logged with "zalias probe":
   1. Hammer: a reader thread on another core reads the last 16 bytes of
      each page of G through o2n_safe_copy while this thread runs cycles of
      unalias, unmap, map, fill, alias, read-write. A read either faults or
      holds a whole pattern of the cycle shown when the read started or a
      later one; a zero, a torn or an older pattern is a failure.
   2. Control: the same reader on the plain path (map a page, copy it in) must
      see zeros at least once, or probe 1 proves nothing.
   3. What an aliased chunk allows: its state, svcSetMemoryPermission (none,
      read, read-write), the uncached attribute, svcMapMemory into the stack
      region, a transfer memory, a file read into it (an IPC buffer), and
      single pages: one page unaliased and aliased again, one page's
      permission changed.
   4. Timings: fresh alias chunks and one 64 KiB restore.
   5. System resource: chunks aliased side by side, then every other chunk
      (a fragmented heap), the kernel's system resource per chunk.
   6. GPU (o2n_zalias_probe_gpu, at the first deko3d device): a memory block
      over an aliased chunk, the GPU copying out of it and into it.
   Everything mapped is given back; the game starts as without the probe,
   except for one chunk of address space in each region kept for probe 6. */

#include <switch.h>

#include <stdio.h>
#include <string.h>

#include "o2n/boot.h"
#include "o2n/commit.h"
#include "o2n/commit_boot.h"
#include "o2n/gate.h"
#include "o2n/loader.h"
#include "o2n/log.h"
#include "o2n/zalias_probe.h"

#define ZP_PAGE 0x1000ull
#define ZP_HAMMER_CYCLES 2000u
#define ZP_TIMING_CHUNKS 32u
/* B: the private chunks (alias region); G: where they are shown (code
   region), each this many chunks (probe 5 aliases all of them). */
#define ZP_SPAN_CHUNKS 1024u

typedef struct {
    uint64_t g;              /* the page range the reader reads */
    uint32_t pages;
    volatile uint32_t cycle; /* the cycle whose pattern is (or is being) shown */
    volatile uint32_t stop;
    uint64_t reads, faults, zeros, torn, older, newer;
    uint64_t first_bad;      /* the first bad word read, 0: none */
} Hammer;

static Hammer g_h;

/* Kept for probe 6: one chunk of address space in each region, and the
   chunk size; 0 when probe 6 does not run. */
static uint64_t g_gpu_g, g_gpu_b, g_gpu_chunk;
static VirtmemReservation *g_gpu_rg, *g_gpu_rb;

static uint64_t pattern(uint32_t cycle, uint32_t page)
{
    return 0x5a00000000000000ull | (uint64_t)cycle << 16 | page;
}

static void reader_main(void *arg)
{
    (void)arg;
    Hammer *h = &g_h;
    uint64_t buf[2] __attribute__((aligned(16)));
    while (!__atomic_load_n(&h->stop, __ATOMIC_ACQUIRE)) {
        for (uint32_t p = 0; p < h->pages; p++) {
            uint32_t before = __atomic_load_n(&h->cycle, __ATOMIC_ACQUIRE);
            int r = o2n_safe_copy(buf, (const void *)(uintptr_t)(h->g + p * ZP_PAGE + ZP_PAGE - 16),
                                  16);
            uint32_t after = __atomic_load_n(&h->cycle, __ATOMIC_ACQUIRE);
            h->reads++;
            if (r < 0) {
                h->faults++;
                continue;
            }
            uint64_t w = buf[0];
            bool bad = false;
            if (!w && !buf[1]) {
                h->zeros++;
                bad = true;
            } else if (buf[1] != w || (w >> 56) != 0x5a || (w & 0xffff) != p) {
                h->torn++;
                bad = true;
            } else {
                uint32_t c = (uint32_t)(w >> 16);
                /* cycle k is stored only after cycle k-1's chunk is gone,
                   so a read that started at k never sees k-1 */
                if (c < before) {
                    h->older++;
                    bad = true;
                } else if (c > after) {
                    h->newer++;
                    bad = true;
                }
            }
            if (bad && !h->first_bad) {
                h->first_bad = w ? w : 1;
            }
        }
    }
}

static bool reader_start(Thread *t)
{
    int core = (int)svcGetCurrentProcessorNumber();
    int other = core == 0 ? 1 : 0;
    Result rc = threadCreate(t, reader_main, NULL, NULL, 0x4000, 0x2c, other);
    if (R_FAILED(rc)) {
        O2N_ERR("zalias probe: reader thread: 0x%x", rc);
        return false;
    }
    rc = threadStart(t);
    if (R_FAILED(rc)) {
        threadClose(t);
        O2N_ERR("zalias probe: reader thread start: 0x%x", rc);
        return false;
    }
    return true;
}

static void reader_stop(Thread *t)
{
    __atomic_store_n(&g_h.stop, 1, __ATOMIC_RELEASE);
    threadWaitForExit(t);
    threadClose(t);
}

static void reader_log(const char *what)
{
    O2N_INFO("zalias probe %s reader: %lu reads, %lu faulted, %lu zero, %lu torn, %lu older, "
             "%lu newer (first bad 0x%lx)",
             what, (unsigned long)g_h.reads, (unsigned long)g_h.faults, (unsigned long)g_h.zeros,
             (unsigned long)g_h.torn, (unsigned long)g_h.older, (unsigned long)g_h.newer,
             (unsigned long)g_h.first_bad);
}

static void fill_chunk(uint64_t at, uint64_t size, uint32_t cycle)
{
    for (uint64_t off = 0; off < size; off += ZP_PAGE) {
        volatile uint64_t *w = (volatile uint64_t *)(uintptr_t)(at + off + ZP_PAGE - 16);
        uint64_t v = pattern(cycle, (uint32_t)(off / ZP_PAGE));
        w[0] = v;
        w[1] = v;
    }
}

static uint64_t res_used(void)
{
    u64 v = 0;
    svcGetInfo(&v, InfoType_SystemResourceSizeUsed, CUR_PROCESS_HANDLE, 0);
    return v;
}

/* [b, b + size) mapped and filled already: shown at g, read-write. */
static uint32_t show(Handle self, uint64_t g, uint64_t b, uint64_t size)
{
    uint32_t rc = svcMapProcessCodeMemory(self, g, b, size);
    if (rc) {
        return rc;
    }
    rc = svcSetProcessMemoryPermission(self, g, size, Perm_Rw);
    if (rc) {
        svcUnmapProcessCodeMemory(self, g, b, size);
    }
    return rc;
}

/* Mapped at b and shown at g; 0 or the first failing SVC's result. */
static uint32_t make(Handle self, uint64_t g, uint64_t b, uint64_t size)
{
    uint32_t rc = o2n_commit_svc_map(b, size);
    if (rc) {
        return rc;
    }
    rc = show(self, g, b, size);
    if (rc) {
        o2n_commit_svc_unmap(b, size);
    }
    return rc;
}

static void unmake(Handle self, uint64_t g, uint64_t b, uint64_t size)
{
    svcUnmapProcessCodeMemory(self, g, b, size);
    o2n_commit_svc_unmap(b, size);
}

/* Probe 1: the alias path under a reader. */
static bool probe_hammer(Handle self, uint64_t g, uint64_t b, uint64_t chunk)
{
    memset(&g_h, 0, sizeof(g_h));
    g_h.g = g;
    g_h.pages = (uint32_t)(chunk / ZP_PAGE);
    Thread t;
    if (!reader_start(&t)) {
        return false;
    }
    uint32_t rc = 0, cycles = 0, step = 0;
    u64 t0 = armGetSystemTick();
    for (uint32_t k = 1; k <= ZP_HAMMER_CYCLES && !rc; k++) {
        if (k > 1) {
            step = 1;
            rc = svcUnmapProcessCodeMemory(self, g, b, chunk);
            if (!rc) {
                step = 2;
                rc = o2n_commit_svc_unmap(b, chunk);
            }
            if (rc) {
                break;
            }
        }
        __atomic_store_n(&g_h.cycle, k, __ATOMIC_RELEASE);
        step = 3;
        rc = o2n_commit_svc_map(b, chunk);
        if (rc) {
            break;
        }
        fill_chunk(b, chunk, k);
        step = 4;
        rc = show(self, g, b, chunk);
        if (rc) {
            o2n_commit_svc_unmap(b, chunk);
            break;
        }
        cycles = k;
    }
    u64 ns = armTicksToNs(armGetSystemTick() - t0);
    reader_stop(&t);
    if (cycles && !rc) {
        unmake(self, g, b, chunk);
    }
    bool pass = !rc && cycles == ZP_HAMMER_CYCLES && !g_h.zeros && !g_h.torn && !g_h.older &&
                !g_h.newer && g_h.reads > g_h.faults;
    O2N_INFO("zalias probe 1 (alias path under a reader): %s: %u cycles, %lu us each%s",
             pass ? "PASS" : "FAIL", cycles, (unsigned long)(cycles ? ns / 1000 / cycles : 0),
             rc ? "; stopped by an SVC error" : "");
    reader_log("1");
    if (rc) {
        O2N_ERR("zalias probe 1: step %u (1 unalias, 2 unmap, 3 map, 4 alias + read-write) -> "
                "0x%x",
                step, rc);
    }
    return pass;
}

/* Probe 2: the plain path (map a page, copy it in) under the same reader. */
static void probe_control(uint64_t b, uint64_t chunk)
{
    memset(&g_h, 0, sizeof(g_h));
    g_h.g = b;
    g_h.pages = (uint32_t)(chunk / ZP_PAGE);
    static uint8_t page[0x1000] __attribute__((aligned(16)));
    Thread t;
    if (!reader_start(&t)) {
        return;
    }
    uint32_t rc = 0, cycles = 0;
    for (uint32_t k = 1; k <= ZP_HAMMER_CYCLES && !rc; k++) {
        if (k > 1 && (rc = o2n_commit_svc_unmap(b, chunk))) {
            break;
        }
        __atomic_store_n(&g_h.cycle, k, __ATOMIC_RELEASE);
        for (uint64_t off = 0; off < chunk && !rc; off += ZP_PAGE) {
            uint64_t v = pattern(k, (uint32_t)(off / ZP_PAGE));
            memcpy(page + ZP_PAGE - 16, &v, 8);
            memcpy(page + ZP_PAGE - 8, &v, 8);
            rc = o2n_commit_svc_map(b + off, ZP_PAGE);
            if (!rc) {
                memcpy((void *)(uintptr_t)(b + off), page, ZP_PAGE);
            }
        }
        if (rc) {
            o2n_commit_svc_unmap(b, chunk);
            break;
        }
        cycles = k;
    }
    reader_stop(&t);
    if (cycles && !rc) {
        o2n_commit_svc_unmap(b, chunk);
    }
    O2N_INFO("zalias probe 2 (today's path under the same reader, must see zeros): %s: %u "
             "cycles%s",
             g_h.zeros ? "PASS (the gap shows)" : "NOT SEEN (probe 1 proves less)", cycles,
             rc ? "; stopped by an SVC error" : "");
    reader_log("2");
}

/* Probe 3, a file read into the chunk at g: written to the card, read back
   unbuffered (fsFileRead with g as its buffer, an IPC map-alias buffer). */
static void probe_ipc(uint64_t g)
{
    char path[160];
    snprintf(path, sizeof(path), "%s/zalias-probe.tmp", o2n_log_dir());
    static uint8_t want[0x1000];
    for (unsigned i = 0; i < sizeof(want); i++) {
        want[i] = (uint8_t)(i * 7 + 3);
    }
    FILE *f = fopen(path, "wb");
    size_t wr = f ? fwrite(want, 1, sizeof(want), f) : 0;
    if (f) {
        fclose(f);
    }
    memset((void *)(uintptr_t)g, 0, sizeof(want));
    f = fopen(path, "rb");
    size_t rd = 0;
    if (f) {
        setvbuf(f, NULL, _IONBF, 0);
        rd = fread((void *)(uintptr_t)g, 1, sizeof(want), f);
        fclose(f);
    }
    remove(path);
    bool same = rd == sizeof(want) && !memcmp((const void *)(uintptr_t)g, want, sizeof(want));
    O2N_INFO("zalias probe 3 (an aliased chunk): a file read into it: %s (wrote %zu, read %zu)",
             same ? "the data" : "FAILS", wr, rd);
}

/* Probe 3: what an aliased chunk allows. */
static void probe_state(Handle self, uint64_t g, uint64_t b, uint64_t chunk)
{
    uint32_t rc = o2n_commit_svc_map(b, chunk);
    if (!rc) {
        fill_chunk(b, chunk, 7);
        rc = show(self, g, b, chunk);
        if (rc) {
            o2n_commit_svc_unmap(b, chunk);
        }
    }
    if (rc) {
        O2N_ERR("zalias probe 3: map or alias 0x%x", rc);
        return;
    }
    MemoryInfo mi = {0}, mb = {0};
    u32 pi;
    svcQueryMemory(&mi, &pi, g);
    svcQueryMemory(&mb, &pi, b);
    O2N_INFO("zalias probe 3 (an aliased chunk): state 0x%x perm %u attr 0x%x; B state 0x%x perm "
             "%u attr 0x%x",
             mi.type, mi.perm, mi.attr, mb.type, mb.perm, mb.attr);

    uint64_t buf[2] __attribute__((aligned(16)));
    const void *last = (const void *)(uintptr_t)(g + ZP_PAGE - 16);
    uint32_t p_none = svcSetMemoryPermission((void *)(uintptr_t)g, chunk, Perm_None);
    int r_none = o2n_safe_copy(buf, last, 16);
    uint32_t p_r = svcSetMemoryPermission((void *)(uintptr_t)g, chunk, Perm_R);
    int r_r = o2n_safe_copy(buf, last, 16);
    bool data_ok = r_r == 0 && buf[0] == pattern(7, 0);
    uint32_t p_rw = svcSetMemoryPermission((void *)(uintptr_t)g, chunk, Perm_Rw);
    bool write_ok = false;
    if (!p_rw) {
        *(volatile uint64_t *)(uintptr_t)g = 0x1234;
        write_ok = *(volatile uint64_t *)(uintptr_t)g == 0x1234;
    }
    O2N_INFO("zalias probe 3 (an aliased chunk): permission none -> 0x%x (a read %s), read -> "
             "0x%x (a read %s), read-write -> 0x%x (a write %s)",
             p_none, r_none < 0 ? "faults" : "WORKS", p_r, data_ok ? "gives the data" : "FAILS",
             p_rw, write_ok ? "works" : "FAILS");

    uint32_t a_set = svcSetMemoryAttribute((void *)(uintptr_t)g, chunk, 8, 8);
    uint32_t a_clr = a_set ? 0 : svcSetMemoryAttribute((void *)(uintptr_t)g, chunk, 8, 0);
    /* svcMapMemory into the stack region (thread stacks): a write through
       the stack alias shows at g after the unmap. */
    virtmemLock();
    void *st = virtmemFindStack(chunk, 0x4000);
    uint32_t m_map = st ? svcMapMemory(st, (void *)(uintptr_t)g, chunk) : 0xffff;
    bool m_ok = false;
    uint32_t m_unmap = 0xffff;
    if (!m_map) {
        *(volatile uint64_t *)st = 0xabcd;
        m_unmap = svcUnmapMemory(st, (void *)(uintptr_t)g, chunk);
        m_ok = !m_unmap && *(volatile uint64_t *)(uintptr_t)g == 0xabcd;
    }
    virtmemUnlock();
    Handle tm = 0;
    uint32_t t_make = svcCreateTransferMemory(&tm, (void *)(uintptr_t)g, chunk, Perm_None);
    uint32_t t_close = t_make ? 0 : svcCloseHandle(tm);
    O2N_INFO("zalias probe 3 (an aliased chunk): uncached -> 0x%x, back -> 0x%x; stack alias -> "
             "0x%x (%s), unmap 0x%x; transfer memory -> 0x%x, close 0x%x",
             a_set, a_clr, m_map, m_ok ? "a write through it shows" : "FAILS", m_unmap, t_make,
             t_close);

    probe_ipc(g);

    /* Single pages: the middle page unaliased, then aliased and read-write
       again; then one page's permission alone. */
    uint64_t mid = chunk / 2;
    uint32_t s_un = svcUnmapProcessCodeMemory(self, g + mid, b + mid, ZP_PAGE);
    MemoryInfo ms = {0};
    svcQueryMemory(&ms, &pi, g + mid);
    int s_read = o2n_safe_copy(buf, (const void *)(uintptr_t)(g + mid), 16);
    uint32_t s_back = s_un ? 0xffff : show(self, g + mid, b + mid, ZP_PAGE);
    bool s_ok = false;
    if (!s_un && !s_back) {
        s_ok = o2n_safe_copy(buf, (const void *)(uintptr_t)(g + mid + ZP_PAGE - 16), 16) == 0 &&
               buf[0] == pattern(7, (uint32_t)(mid / ZP_PAGE));
    }
    uint32_t s_perm = svcSetMemoryPermission((void *)(uintptr_t)(g + ZP_PAGE), ZP_PAGE, Perm_R);
    uint32_t s_perm2 = svcSetMemoryPermission((void *)(uintptr_t)(g + ZP_PAGE), ZP_PAGE, Perm_Rw);
    O2N_INFO("zalias probe 3 (single pages): unalias one page -> 0x%x (then state 0x%x, a read "
             "%s), alias it again -> 0x%x (%s); one page read-only -> 0x%x, back 0x%x",
             s_un, ms.type, s_read < 0 ? "faults" : "WORKS", s_back,
             s_ok ? "the data" : "FAILS", s_perm, s_perm2);

    svcSetMemoryPermission((void *)(uintptr_t)g, chunk, Perm_Rw);
    uint32_t u1 = svcUnmapProcessCodeMemory(self, g, b, chunk);
    if (u1) {
        /* the middle page may still be apart: give back the rest */
        svcUnmapProcessCodeMemory(self, g, b, mid);
        svcUnmapProcessCodeMemory(self, g + mid + ZP_PAGE, b + mid + ZP_PAGE,
                                  chunk - mid - ZP_PAGE);
    }
    uint32_t u2 = o2n_commit_svc_unmap(b, chunk);
    if (u1 || u2) {
        O2N_ERR("zalias probe 3: unalias 0x%x, unmap 0x%x", u1, u2);
    }
}

/* Probe 4: timings. */
static void probe_timing(Handle self, uint64_t g, uint64_t b, uint64_t chunk)
{
    uint32_t n = 0, rc = 0;
    u64 t0 = armGetSystemTick();
    for (; n < ZP_TIMING_CHUNKS; n++) {
        uint64_t off = (uint64_t)n * chunk;
        if ((rc = make(self, g + off, b + off, chunk))) {
            break;
        }
    }
    u64 fresh_ns = armTicksToNs(armGetSystemTick() - t0);
    /* One restore of chunk 0: unalias, unmap, then map, a full copy, alias. */
    static uint8_t data[0x10000] __attribute__((aligned(16)));
    u64 restore_ns = 0;
    uint32_t rrc = 0, first = 0;
    if (n && chunk <= sizeof(data)) {
        memset(data, 0x3c, sizeof(data));
        unmake(self, g, b, chunk);
        u64 t1 = armGetSystemTick();
        rrc = o2n_commit_svc_map(b, chunk);
        if (!rrc) {
            memcpy((void *)(uintptr_t)b, data, chunk);
            rrc = show(self, g, b, chunk);
            if (rrc) {
                o2n_commit_svc_unmap(b, chunk);
            }
        }
        restore_ns = armTicksToNs(armGetSystemTick() - t1);
        first = rrc ? 1 : 0; /* chunk 0 is gone */
    }
    O2N_INFO("zalias probe 4 (timings): %u fresh chunks aliased in %lu us (%lu us each, 3 SVCs); "
             "one restore (map, 64 KiB copy, alias) %lu us%s",
             n, (unsigned long)(fresh_ns / 1000), (unsigned long)(n ? fresh_ns / 1000 / n : 0),
             (unsigned long)(restore_ns / 1000), rc || rrc ? "; an SVC failed" : "");
    for (uint32_t i = first; i < n; i++) {
        uint64_t off = (uint64_t)i * chunk;
        unmake(self, g + off, b + off, chunk);
    }
}

/* Probe 5: system resource per aliased chunk, every step-th chunk of the
   span. */
static void probe_resource(Handle self, uint64_t g, uint64_t b, uint64_t chunk, uint32_t step,
                           const char *layout)
{
    uint64_t before = res_used();
    uint32_t n = 0, rc = 0, i = 0;
    for (; i < ZP_SPAN_CHUNKS; i += step) {
        uint64_t off = (uint64_t)i * chunk;
        if ((rc = make(self, g + off, b + off, chunk))) {
            break;
        }
        n++;
    }
    uint64_t after = res_used();
    u64 total = 0;
    svcGetInfo(&total, InfoType_SystemResourceSizeTotal, CUR_PROCESS_HANDLE, 0);
    O2N_INFO("zalias probe 5 (system resource, %s): %u chunks aliased: %lu KiB more used (%lu "
             "bytes a chunk), %lu of %lu KiB used%s",
             layout, n, (unsigned long)((after - before) >> 10),
             (unsigned long)(n ? (after - before) / n : 0), (unsigned long)(after >> 10),
             (unsigned long)(total >> 10), rc ? "; stopped by an SVC error" : "");
    if (rc) {
        O2N_ERR("zalias probe 5: chunk %u -> 0x%x", i, rc);
    }
    for (uint32_t k = 0; k < n; k++) {
        uint64_t off = (uint64_t)k * step * chunk;
        unmake(self, g + off, b + off, chunk);
    }
    O2N_INFO("zalias probe 5: after the clean-up %lu KiB used", (unsigned long)(res_used() >> 10));
}

void o2n_zalias_probe(void)
{
    const O2nCommit *c = &g_o2n_commit;
    uint64_t chunk = 1ull << c->shift;
    uint64_t span = (uint64_t)ZP_SPAN_CHUNKS * chunk;
    uint32_t src = 0;
    Handle self = o2n_loader_self(&src);
    if (!self || !c->base) {
        O2N_ERR("zalias probe: not run (%s)", !self ? "no process handle" : "no lazy memory");
        return;
    }
    /* B below the side range (or the heap): the alias region the game sees,
       free before game entry and given back after. */
    uint64_t top = g_o2n_gate.lazy_side ? g_o2n_gate.lazy_side : g_o2n_gate.lazy_b;
    uint64_t b = (top - span - (16ull << 20)) & ~(chunk - 1);
    MemoryInfo mi = {0};
    u32 pi;
    svcQueryMemory(&mi, &pi, b);
    virtmemLock();
    uint64_t g = (uint64_t)(uintptr_t)virtmemFindCodeMemory(span, 0x10000);
    VirtmemReservation *rg = g ? virtmemAddReservation((void *)(uintptr_t)g, span) : NULL;
    bool b_free = mi.type == MemType_Unmapped && mi.addr + mi.size >= b + span;
    VirtmemReservation *rb = b_free ? virtmemAddReservation((void *)(uintptr_t)b, span) : NULL;
    virtmemUnlock();
    O2N_INFO("zalias probe: B 0x%lx, G 0x%lx, %lu MiB each, chunk %lu KiB (if the log ends in a "
             "probe, that probe stopped the boot)",
             (unsigned long)b, (unsigned long)g, (unsigned long)(span >> 20),
             (unsigned long)(chunk >> 10));
    o2n_logfile_pump();
    o2n_summary_write("Stopped in the zalias probe (game.ini zalias_probe). See last.log.");
    bool hammer = false;
    if (rg && rb) {
        hammer = probe_hammer(self, g, b, chunk);
        o2n_logfile_pump();
        probe_control(b, chunk);
        o2n_logfile_pump();
        probe_state(self, g, b, chunk);
        o2n_logfile_pump();
        probe_timing(self, g, b, chunk);
        o2n_logfile_pump();
        probe_resource(self, g, b, chunk, 1, "side by side");
        o2n_logfile_pump();
        probe_resource(self, g, b, chunk, 2, "every other chunk");
    } else {
        O2N_ERR("zalias probe: not run (%s)",
                !g ? "no free code address space" : !b_free ? "B is not free" : "no reservation");
    }
    virtmemLock();
    if (rg) {
        virtmemRemoveReservation(rg);
    }
    if (rb) {
        virtmemRemoveReservation(rb);
    }
    /* Probe 6 needs one chunk in each region until the first device. */
    if (rg && rb && hammer) {
        g_gpu_rg = virtmemAddReservation((void *)(uintptr_t)g, chunk);
        g_gpu_rb = virtmemAddReservation((void *)(uintptr_t)b, chunk);
        if (g_gpu_rg && g_gpu_rb) {
            g_gpu_g = g;
            g_gpu_b = b;
            g_gpu_chunk = chunk;
        }
    }
    virtmemUnlock();
    if (!g_gpu_chunk) {
        O2N_INFO("zalias probe 6 (GPU): not run (%s)",
                 hammer ? "no reservation" : "probe 1 did not pass");
    }
    o2n_summary_write("Lazy memory ready; the game had not been entered yet. See last.log.");
    o2n_logfile_pump();
}

void o2n_zalias_probe_gpu(DkDevice dev)
{
    uint64_t g = g_gpu_g, b = g_gpu_b, chunk = g_gpu_chunk;
    if (!chunk || !dev) {
        return;
    }
    g_gpu_chunk = 0;
    uint32_t src = 0;
    Handle self = o2n_loader_self(&src);
    uint32_t rc = self ? make(self, g, b, chunk) : 0xffff;
    const char *bad = NULL;
    bool out_ok = false, in_ok = false;
    if (!rc) {
        /* first half: a pattern the GPU copies out; second half: zero, which
           the GPU fills from its own block */
        uint64_t half = chunk / 2;
        for (uint64_t i = 0; i < half / 8; i++) {
            ((volatile uint64_t *)(uintptr_t)g)[i] = 0x6a00000000000000ull | i;
        }
        memset((void *)(uintptr_t)(g + half), 0, half);
        armDCacheFlush((void *)(uintptr_t)g, chunk);

        DkMemBlockMaker mm;
        dkMemBlockMakerDefaults(&mm, dev, (uint32_t)chunk);
        mm.flags = DkMemBlockFlags_CpuCached | DkMemBlockFlags_GpuCached;
        mm.storage = (void *)(uintptr_t)g;
        DkMemBlock gb = dkMemBlockCreate(&mm);
        dkMemBlockMakerDefaults(&mm, dev, (uint32_t)chunk);
        DkMemBlock own = dkMemBlockCreate(&mm);
        dkMemBlockMakerDefaults(&mm, dev, 0x10000);
        DkMemBlock cmd = dkMemBlockCreate(&mm);
        DkCmdBufMaker cm;
        dkCmdBufMakerDefaults(&cm, dev);
        DkCmdBuf cb = gb && own && cmd ? dkCmdBufCreate(&cm) : NULL;
        DkQueueMaker qm;
        dkQueueMakerDefaults(&qm, dev);
        qm.flags = DkQueueFlags_Graphics | DkQueueFlags_Compute | DkQueueFlags_DisableZcull;
        DkQueue q = cb ? dkQueueCreate(&qm) : NULL;
        bad = !gb ? "no memory block over it" : !q ? "no deko3d queue or buffers" : NULL;
        if (q) {
            uint64_t *o = (uint64_t *)dkMemBlockGetCpuAddr(own);
            for (uint64_t i = 0; i < half / 8; i++) {
                o[half / 8 + i] = 0x6b00000000000000ull | i;
                o[i] = 0;
            }
            dkCmdBufAddMemory(cb, cmd, 0, 0x10000);
            DkGpuAddr ga = dkMemBlockGetGpuAddr(gb), oa = dkMemBlockGetGpuAddr(own);
            dkCmdBufCopyBuffer(cb, ga, oa, (uint32_t)half);
            dkCmdBufCopyBuffer(cb, oa + half, ga + half, (uint32_t)half);
            dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_L2Cache);
            dkQueueSubmitCommands(q, dkCmdBufFinishList(cb));
            dkQueueWaitIdle(q);
            armDCacheFlush((void *)(uintptr_t)g, chunk);
            out_ok = in_ok = true;
            for (uint64_t i = 0; i < half / 8; i++) {
                out_ok &= o[i] == (0x6a00000000000000ull | i);
                in_ok &= ((volatile uint64_t *)(uintptr_t)(g + half))[i] ==
                         (0x6b00000000000000ull | i);
            }
            dkQueueDestroy(q);
        }
        if (cb) {
            dkCmdBufDestroy(cb);
        }
        if (cmd) {
            dkMemBlockDestroy(cmd);
        }
        if (own) {
            dkMemBlockDestroy(own);
        }
        if (gb) {
            dkMemBlockDestroy(gb);
        }
        unmake(self, g, b, chunk);
    }
    if (rc) {
        O2N_INFO("zalias probe 6 (GPU): the alias failed: 0x%x", rc);
    } else {
        O2N_INFO("zalias probe 6 (GPU, an aliased chunk as a deko3d memory block): %s; the GPU "
                 "reads it: %s, writes it: %s",
                 bad ? bad : "made", out_ok ? "yes" : "NO", in_ok ? "yes" : "NO");
    }
    virtmemLock();
    virtmemRemoveReservation(g_gpu_rg);
    virtmemRemoveReservation(g_gpu_rb);
    virtmemUnlock();
    g_gpu_rg = g_gpu_rb = NULL;
}
