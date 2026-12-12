/* Lazy memory: set-up and self-tests on the launcher thread before game
   entry, and the status lines. See o2n/commit.h. */

#include <switch.h>

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "o2n/boot.h"
#include "o2n/commit.h"
#include "o2n/commit_boot.h"
#include "o2n/gate.h"
#include "o2n/loader.h"
#include "o2n/log.h"
#include "o2n/reclaim.h"
#include "o2n/util.h"
#include "o2n/zerofill.h"
#include "o2n/freedrop.h"

void o2n_commit_test_regs(uint64_t addr);

#define HEAP_ALIGN (2ULL << 20)
#define TIMING_FAULTS 32
/* A status line lists where the memory mapped on fault since the last one
   was touched when it was at least this much, the top pairs. */
#define LAZY_WINDOW_MIN (16ull << 20)
#define LAZY_WINDOW_SHOWN 6
#define TEST_CHUNKS (TIMING_FAULTS + 4)

static uint64_t info(uint32_t id)
{
    u64 v = 0;
    if (R_FAILED(svcGetInfo(&v, id, CUR_PROCESS_HANDLE, 0))) {
        return 0;
    }
    return v;
}

/* Mapped for the self-test: any state but free, readable and writable. The
   state the kernel gives MapPhysicalMemory memory is not measured yet, so
   the log prints it rather than the test requiring one. */
static bool mapped_rw(const MemoryInfo *mi)
{
    return mi->type != MemType_Unmapped && (mi->perm & Perm_Rw) == Perm_Rw;
}

/* The dump o2n_commit_test_regs wrote at d. Returns a description of the
   first mismatch, or NULL. */
/* Appends one mismatch to buf; counts all of them. */
static void bad_reg(char *buf, size_t bufsz, unsigned *count, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));
static void bad_reg(char *buf, size_t bufsz, unsigned *count, const char *fmt, ...)
{
    size_t len = strlen(buf);
    if ((*count)++ < 8 && len + 2 < bufsz) {
        if (len) {
            buf[len++] = ';';
            buf[len++] = ' ';
            buf[len] = 0;
        }
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(buf + len, bufsz - len, fmt, ap);
        va_end(ap);
    }
}

/* Every register the test loaded, against what came back. Returns NULL if
   all match, else buf with the first 8 mismatches and the total. */
static const char *check_regs(const uint8_t *d, uint64_t addr, char *buf, size_t bufsz)
{
    unsigned count = 0;
    buf[0] = 0;
    if (o2n_rd64(d) != addr) {
        bad_reg(buf, bufsz, &count, "x0 = 0x%lx", (unsigned long)o2n_rd64(d));
    }
    for (unsigned n = 1; n <= 30; n++) {
        uint64_t v = o2n_rd64(d + 8 * n);
        if (n != 18 && v != 0xa500u + n) {
            bad_reg(buf, bufsz, &count, "x%u = 0x%lx", n, (unsigned long)v);
        }
    }
    uint64_t nzcv = o2n_rd64(d + 0x100) & 0xF0000000u;
    if (nzcv != 0x60000000u) {
        bad_reg(buf, bufsz, &count, "NZCV = 0x%lx", (unsigned long)nzcv);
    }
    for (unsigned n = 0; n < 32; n++) {
        uint64_t lo = o2n_rd64(d + 0x200 + 16 * n), hi = o2n_rd64(d + 0x208 + 16 * n);
        if (lo != 0x5100u + n || hi != 0x5100u + n) {
            bad_reg(buf, bufsz, &count, "q%u = 0x%lx:%lx", n, (unsigned long)hi,
                    (unsigned long)lo);
        }
    }
    if (!count) {
        return NULL;
    }
    size_t len = strlen(buf);
    snprintf(buf + len, bufsz - len, " (%u wrong; expected x_n = 0xa500+n, q_n = 0x5100+n)",
             count);
    return buf;
}

static bool query(uint64_t addr, MemoryInfo *mi)
{
    u32 pi;
    if (R_FAILED(svcQueryMemory(mi, &pi, addr))) {
        memset(mi, 0, sizeof(*mi));
        return false;
    }
    return true;
}

/* The tests run on [base, base + TEST_CHUNKS chunks). The register dump
   (0x400 bytes) fits the first chunk, which is at least 4 KiB. */
/* Set by the self-test: a freshly mapped chunk read all zero (o2n/zerofill.h). */
static bool g_fresh_zero;
/* Set by the self-test: o2n_safe_all_zero returns -1 for an unmapped page. */
static bool g_safe_reads;

bool o2n_commit_safe_reads(void)
{
    return g_safe_reads;
}

static bool self_test(O2nCommit *c)
{
    uint64_t chunk = 1ULL << c->shift, base = c->base;
    MemoryInfo mi;

    /* 1. svcMapPhysicalMemory itself, and what a fresh chunk holds. */
    uint32_t rc = o2n_commit_svc_map(base, chunk);
    query(base, &mi);
    uint64_t nonzero = 0;
    if (!rc && mapped_rw(&mi)) {
        const volatile uint64_t *w = (const volatile uint64_t *)(uintptr_t)base;
        for (uint64_t i = 0; i < chunk / 8; i++) {
            nonzero += w[i] != 0;
        }
        g_fresh_zero = nonzero == 0;
    }
    /* 1b. ldr:ro aliases modules out of the game's lazy memory (o2n/nro.h):
       svcMapProcessCodeMemory takes plain read-write memory as its source
       (kernel source); whether it takes this memory is only seen here.
       Logged, never fatal: only games that load modules at run time need it. */
    if (!rc && mapped_rw(&mi)) {
        uint32_t src, mrc = 0, xrc = 0;
        Handle self = o2n_loader_self(&src);
        MemoryInfo cm = {0};
        virtmemLock();
        uint64_t dst = self ? (uint64_t)(uintptr_t)virtmemFindCodeMemory(chunk, 0x10000) : 0;
        if (dst) {
            mrc = svcMapProcessCodeMemory(self, dst, base, chunk);
            if (!mrc) {
                query(dst, &cm);
                xrc = svcUnmapProcessCodeMemory(self, dst, base, chunk);
            }
        }
        virtmemUnlock();
        O2N_INFO("lazy memory self-test: a chunk aliased as code (ldr:ro's map): "
                 "MapProcessCodeMemory(0x%lx) -> 0x%x (state 0x%x, perm %u), unmap -> 0x%x%s",
                 (unsigned long)dst, mrc, cm.type, cm.perm, xrc,
                 !self ? " (no process handle)" : !dst ? " (no free code address space)" : "");
    }
    uint32_t urc = rc ? 0 : o2n_commit_svc_unmap(base, chunk);
    O2N_INFO("lazy memory self-test: MapPhysicalMemory(0x%lx, 0x%lx) -> 0x%x (state 0x%x, perm "
             "%u, attr 0x%x), %s, unmap -> 0x%x",
             (unsigned long)base, (unsigned long)chunk, rc, mi.type, mi.perm, mi.attr,
             g_fresh_zero ? "reads all zero" : "does not read all zero", urc);
    if (rc || urc || !mapped_rw(&mi)) {
        return false;
    }

    /* 2. A deliberate fault, resumed, with every register checked. */
    __atomic_store_n(&c->limit, (uint64_t)TEST_CHUNKS << c->shift, __ATOMIC_RELEASE);
    __atomic_store_n(&c->enabled, 1, __ATOMIC_RELEASE);
    O2N_INFO("lazy memory self-test: deliberate fault at 0x%lx (if the log ends here, resuming "
             "after a fault does not work)",
             (unsigned long)base);
    o2n_logfile_pump();
    o2n_summary_write("Stopped in the lazy memory self-test (a deliberate fault at boot did not "
                      "resume). See last.log.");
    o2n_commit_test_regs(base);
    char why[200]; /* a log line holds O2N_LOG_LINE_MAX */
    const char *bad = check_regs((const uint8_t *)(uintptr_t)base, base, why, sizeof(why));
    O2N_INFO("lazy memory self-test: fault resumed, %s (%lu fault, %lu repeat)",
             bad ? bad : "every register preserved", (unsigned long)c->faults,
             (unsigned long)c->repeats);
    if (bad || c->faults != 1) {
        return false;
    }

    /* 3. The cost of a fault. */
    u64 t0 = armGetSystemTick();
    for (uint64_t i = 1; i <= TIMING_FAULTS; i++) {
        *(volatile uint64_t *)(uintptr_t)(base + (i << c->shift)) = i;
    }
    u64 ns = armTicksToNs(armGetSystemTick() - t0);
    uint64_t timed = c->faults - 1;
    O2N_INFO("lazy memory self-test: %lu faults in %lu us (%lu ns each)", (unsigned long)timed,
             (unsigned long)(ns / 1000), (unsigned long)(timed ? ns / timed : 0));

    /* 4. Mapping ahead of an SVC. */
    uint64_t pre_at = base + ((uint64_t)(TIMING_FAULTS + 1) << c->shift);
    rc = o2n_commit_range(c, pre_at + 16, 2 * chunk - 32);
    query(pre_at + chunk, &mi);
    O2N_INFO("lazy memory self-test: o2n_commit_range -> 0x%x, %lu chunks (state 0x%x, perm %u)",
             rc, (unsigned long)c->pre, mi.type, mi.perm);
    if (rc || c->pre != 2 || !mapped_rw(&mi)) {
        return false;
    }

    /* Undo it all: the game starts with nothing mapped. */
    __atomic_store_n(&c->limit, 0, __ATOMIC_RELEASE);
    rc = o2n_commit_release(c, o2n_commit_svc_unmap);
    query(base, &mi);
    O2N_INFO("lazy memory self-test: released -> 0x%x (state 0x%x)", rc, mi.type);
    if (rc != 0 || mi.type != MemType_Unmapped) {
        return false;
    }

    /* 5. The fault-tolerant reader on the now unmapped base (diagnostics
       only: a failure here turns them off, not lazy memory). */
    int z = o2n_safe_all_zero((const void *)(uintptr_t)base, 64);
    g_safe_reads = z == -1;
    O2N_INFO("lazy memory self-test: a read of an unmapped page through the safe reader -> %d%s",
             z, g_safe_reads ? " (as it should)" : "; the zero-page sample is off");
    return true;
}

bool o2n_commit_start(uint64_t heap_size, uint32_t chunk_shift)
{
    uint64_t sr_total = info(InfoType_SystemResourceSizeTotal);
    uint64_t sr_used = info(InfoType_SystemResourceSizeUsed);
    uint64_t alias = info(InfoType_AliasRegionAddress);
    uint64_t alias_size = info(InfoType_AliasRegionSize);
    O2N_INFO("lazy memory: system resource %lu KiB (%lu used), alias region 0x%lx+0x%lx; heap "
             "%lu MiB in %lu KiB chunks",
             (unsigned long)(sr_total >> 10), (unsigned long)(sr_used >> 10), (unsigned long)alias,
             (unsigned long)alias_size, (unsigned long)(heap_size >> 20),
             (unsigned long)((1ULL << chunk_shift) >> 10));
    if (!sr_total) {
        O2N_ERR("lazy memory: the title has no system resource (npdm system_resource_size), "
                "which svcMapPhysicalMemory needs");
        return false;
    }
    uint64_t alias_end = alias + alias_size;
    uint64_t base = (alias_end - O2N_ALIGN_UP(heap_size, HEAP_ALIGN)) & ~(HEAP_ALIGN - 1);
    uint64_t cap = alias_end - base;
    if (!alias_size || base < alias || cap > alias_size / 2) {
        O2N_ERR("lazy memory: a %lu MiB heap does not fit the alias region",
                (unsigned long)(heap_size >> 20));
        return false;
    }
    MemoryInfo mi;
    if (!query(base, &mi) || mi.type != MemType_Unmapped || mi.addr + mi.size < alias_end) {
        O2N_ERR("lazy memory: [0x%lx, 0x%lx) is not free (block 0x%lx+0x%lx type 0x%x)",
                (unsigned long)base, (unsigned long)alias_end, (unsigned long)mi.addr,
                (unsigned long)mi.size, mi.type);
        return false;
    }
    size_t words = o2n_commit_bitmap_words(cap, chunk_shift);
    uint64_t *bitmap = (uint64_t *)calloc(words, sizeof(uint64_t));
    if (!bitmap || !o2n_commit_init(&g_o2n_commit, base, cap, chunk_shift, bitmap,
                                    o2n_commit_svc_map)) {
        O2N_ERR("lazy memory: set-up failed (bitmap of %zu words)", words);
        free(bitmap);
        return false;
    }
    if (!self_test(&g_o2n_commit)) {
        O2N_ERR("lazy memory: self-test failed; not used");
        __atomic_store_n(&g_o2n_commit.enabled, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&g_o2n_commit.limit, 0, __ATOMIC_RELEASE);
        o2n_commit_release(&g_o2n_commit, o2n_commit_svc_unmap);
        return false;
    }

    /* Keep libnx's own address-space allocator out of the range: unmapped
       chunks look free to it. */
    virtmemLock();
    VirtmemReservation *rv = virtmemAddReservation((void *)(uintptr_t)base, cap);
    virtmemUnlock();
    if (!rv) {
        O2N_ERR("lazy memory: libnx virtmem reservation failed; not used");
        __atomic_store_n(&g_o2n_commit.enabled, 0, __ATOMIC_RELEASE);
        return false;
    }
    o2n_gate_lazy_setup(base, cap, heap_size, alias);
    /* The side range below the heap: the runtime's own mappings there are
       given back whole (svcUnmapPhysicalMemory) when it is done with them. */
    uint64_t side = base - O2N_SIDE_SIZE;
    if (side > alias && query(side, &mi) && mi.type == MemType_Unmapped &&
        mi.addr + mi.size >= base) {
        virtmemLock();
        VirtmemReservation *sv = virtmemAddReservation((void *)(uintptr_t)side, O2N_SIDE_SIZE);
        virtmemUnlock();
        if (sv) {
            g_o2n_gate.lazy_side = side;
            O2N_INFO("lazy memory: side range 0x%lx+0x%lx kept for the runtime's own mappings",
                     (unsigned long)side, (unsigned long)O2N_SIDE_SIZE);
        }
    }
    /* Reclaims give back pages that read zero, so a page mapped again must
       read zero too. */
    if (g_fresh_zero && o2n_reclaim_init()) {
        O2N_INFO("memory reclaim: on; below %u MiB free, all-zero heap pages outside the NVN pools "
                 "are given back (a fresh page reads zero)",
                 512u);
    } else if (!g_fresh_zero) {
        O2N_INFO("memory reclaim: off (a fresh chunk did not read zero)");
    }
    if (g_o2n_zero_fill.body && g_fresh_zero) {
        __atomic_store_n(&g_o2n_zero_fill.on, 1, __ATOMIC_RELEASE);
        O2N_INFO("lazy memory: zero fills of %u KiB or more leave never-mapped chunks alone "
                 "(memset hooked; a fresh chunk reads zero)",
                 O2N_ZERO_FILL_MIN >> 10);
    } else if (g_o2n_zero_fill.body) {
        O2N_INFO("lazy memory: zero fills map what they clear (a fresh chunk did not read zero)");
    }
    if (g_o2n_free_drop.body) {
        __atomic_store_n(&g_o2n_free_drop.on, 1, __ATOMIC_RELEASE);
        O2N_INFO("lazy memory: blocks of %lu KiB or more the game frees give back the chunks "
                 "wholly inside them (StandardAllocator::Free hooked)",
                 (unsigned long)((3ull << chunk_shift) >> 10));
    }
    O2N_INFO("lazy memory: heap range 0x%lx+0x%lx (%lu MiB) reserved; the game sees an alias "
             "region of 0x%lx bytes",
             (unsigned long)base, (unsigned long)cap, (unsigned long)(cap >> 20),
             (unsigned long)(base - alias));
    o2n_summary_write("Lazy memory ready; the game had not been entered yet. See last.log.");
    return true;
}

/* Memory states, by svcQueryMemory type (low byte). */
static const char *const k_mem_state[] = {
    "unmapped", "io",    "static",  "code",     "code data", "heap",      "shared",   "alias",
    "module code", "module data", "ipc0", "stack", "tls", "transfer (isolated)", "transfer",
    "process", "reserved", "ipc1", "ipc3", "kernel stack", "code ro", "code rw", "coverage",
    "insecure"};
#define MEM_STATES (sizeof(k_mem_state) / sizeof(k_mem_state[0]))

/* The process's memory outside the lazy range, by state: logged when its total
   moved by 4 MiB or more since the last time (always when final). */
static void log_outside(const O2nCommit *c, bool final)
{
    static uint64_t last_total;
    uint64_t by[MEM_STATES] = {0}, other = 0, total = 0;
    uint64_t lazy_lo = c->base, lazy_hi = c->base + c->cap, addr = 0;
    MemoryInfo mi;
    for (int guard = 0; guard < 8192; guard++) {
        if (!query(addr, &mi) || !mi.size) {
            break;
        }
        uint64_t lo = mi.addr, hi = mi.addr + mi.size;
        uint32_t t = mi.type & 0xFF;
        if (t != MemType_Unmapped && t != MemType_Io && t != MemType_Reserved) {
            uint64_t n = mi.size;
            uint64_t olo = lo > lazy_lo ? lo : lazy_lo, ohi = hi < lazy_hi ? hi : lazy_hi;
            if (olo < ohi) {
                n -= ohi - olo;
            }
            if (t < MEM_STATES) {
                by[t] += n;
            } else {
                other += n;
            }
            total += n;
        }
        if (hi <= addr) {
            break;
        }
        addr = hi;
    }
    uint64_t d = total > last_total ? total - last_total : last_total - total;
    if (!final && d < (4ull << 20)) {
        return;
    }
    last_total = total;
    char line[256];
    size_t len = 0;
    for (uint32_t t = 0; t < MEM_STATES && len < sizeof(line); t++) {
        if (by[t] >= (1ull << 20)) {
            len += (size_t)snprintf(line + len, sizeof(line) - len, ", %s %lu", k_mem_state[t],
                                    (unsigned long)(by[t] >> 20));
        }
    }
    if (other >= (1ull << 20) && len < sizeof(line)) {
        snprintf(line + len, sizeof(line) - len, ", other %lu", (unsigned long)(other >> 20));
    }
    O2N_INFO("memory: outside lazy memory %lu MiB mapped (MiB by state%s; io and reserved "
             "not counted)",
             (unsigned long)(total >> 20), len ? line : ": none");
}

/* Tenths of a MiB in n chunks. */
static unsigned long chunk_tenths(const O2nCommit *c, uint64_t n)
{
    return (unsigned long)(((n << c->shift) * 10) >> 20);
}

/* The faulting pc and lr pairs, one line each. */
static void log_pairs(const O2nCommit *c, const O2nCommitPc *top, uint32_t n)
{
    for (uint32_t k = 0; k < n; k++) {
        char where[48], from[48];
        o2n_gate_describe(top[k].pc, where, sizeof(where));
        o2n_gate_describe(top[k].lr, from, sizeof(from));
        unsigned long t = chunk_tenths(c, top[k].count);
        O2N_INFO("  %s (lr %s): %lu (%lu.%lu MiB)", where, from, (unsigned long)top[k].count,
                 t / 10, t % 10);
    }
}

void o2n_commit_log_status(bool final)
{
    O2nCommit *c = &g_o2n_commit;
    if (!g_o2n_gate.lazy) {
        return;
    }
    uint64_t used = info(InfoType_UsedMemorySize), total = info(InfoType_TotalMemorySize);
    O2N_INFO("lazy memory: %lu MiB mapped (%lu chunks: %lu on fault, %lu before SVCs; %lu "
             "repeats) of a %lu MiB heap; system resource %lu of %lu KiB; process %lu of %lu "
             "MiB",
             (unsigned long)(o2n_commit_bytes(c) >> 20), (unsigned long)c->chunks,
             (unsigned long)c->faults, (unsigned long)c->pre, (unsigned long)c->repeats,
             (unsigned long)(__atomic_load_n(&c->limit, __ATOMIC_RELAXED) >> 20),
             (unsigned long)(info(InfoType_SystemResourceSizeUsed) >> 10),
             (unsigned long)(info(InfoType_SystemResourceSizeTotal) >> 10),
             (unsigned long)(used >> 20), (unsigned long)(total >> 20));
    log_outside(c, final);
    uint64_t skipped = __atomic_load_n(&g_o2n_zero_fill.skipped, __ATOMIC_RELAXED);
    uint64_t dropped = __atomic_load_n(&c->dropped, __ATOMIC_RELAXED);
    if (skipped || dropped) {
        O2N_INFO("lazy memory: zero fills left %lu MiB unmapped so far; %lu MiB given back "
                 "(content no longer needed)",
                 (unsigned long)((skipped << c->shift) >> 20),
                 (unsigned long)((dropped << c->shift) >> 20));
    }
    uint64_t frees = __atomic_load_n(&g_o2n_free_drop.frees, __ATOMIC_RELAXED);
    if (frees) {
        O2N_INFO("lazy memory: %lu freed blocks gave back %lu MiB that was mapped",
                 (unsigned long)frees,
                 (unsigned long)((__atomic_load_n(&g_o2n_free_drop.chunks, __ATOMIC_RELAXED)
                                  << c->shift) >> 20));
    }
    uint64_t parked = __atomic_load_n(&g_o2n_park.parked, __ATOMIC_RELAXED);
    if (parked) {
        O2N_INFO("lazy memory: %lu frees parked a block with GPU blocks kept over it; %lu "
                 "allocations took one back, %lu parked blocks freed; %lu allocations noted "
                 "(%lu over another's live note, %lu with no entry free)",
                 (unsigned long)parked,
                 (unsigned long)__atomic_load_n(&g_o2n_park.taken, __ATOMIC_RELAXED),
                 (unsigned long)__atomic_load_n(&g_o2n_park.released, __ATOMIC_RELAXED),
                 (unsigned long)__atomic_load_n(&g_o2n_park.noted, __ATOMIC_RELAXED),
                 (unsigned long)__atomic_load_n(&g_o2n_park.evicted, __ATOMIC_RELAXED),
                 (unsigned long)__atomic_load_n(&g_o2n_park.unnoted, __ATOMIC_RELAXED));
    }
    uint64_t waits = __atomic_load_n(&c->oom_waits, __ATOMIC_RELAXED);
    if (waits) {
        O2N_INFO("lazy memory: game threads waited %lu x %lu ms for memory after a failed map "
                 "(each wait asks for a reclaim pass)",
                 (unsigned long)waits, (unsigned long)(O2N_COMMIT_OOM_WAIT_NS / 1000000ull));
    }
    if (c->fail_count) {
        O2N_ERR("lazy memory: %u map(s) failed, the first for the chunk at 0x%lx: 0x%x",
                c->fail_count, (unsigned long)c->fail_addr, c->fail_rc);
    }
    if (c->gave_up) {
        O2N_ERR("lazy memory: %u fault(s) kept repeating on a chunk marked mapped",
                c->gave_up);
    }
    if (!final) {
        /* Where the memory mapped since the last status line was first
           touched, when that was a lot: saves and loads take hundreds of
           MiB at once (free memory fell to
           282 MiB at a save), and the run's list below fills with the
           pairs of the first minutes. */
        O2nCommitPc win[LAZY_WINDOW_SHOWN];
        uint64_t other = 0;
        uint32_t n = o2n_commit_window_pcs(c, win, LAZY_WINDOW_SHOWN, &other);
        uint64_t sum = other;
        for (uint32_t k = 0; k < n; k++) {
            sum += win[k].count;
        }
        if ((sum << c->shift) >= LAZY_WINDOW_MIN) {
            unsigned long t = chunk_tenths(c, sum), o = chunk_tenths(c, other);
            O2N_INFO("lazy memory: %lu.%lu MiB mapped on fault since the last status line, "
                     "by faulting pc and lr (approximate; %lu.%lu MiB at pairs not counted):",
                     t / 10, t % 10, o / 10, o % 10);
            log_pairs(c, win, n);
        }
        return;
    }
    O2nCommitPc top[12];
    uint64_t other = 0;
    uint32_t n = o2n_commit_top_pcs(c, top, 12, &other);
    if (n) {
        O2N_INFO("lazy memory: chunks mapped on fault, by faulting pc and lr (approximate):");
    }
    log_pairs(c, top, n);
    if (other) {
        O2N_INFO("  other pairs: %lu", (unsigned long)other);
    }
}
