/* The game's debug print, sent to the log, and probes (include/o2n/gamelog.h).
   Game threads: no libnx or newlib state (app/Makefile). The print hook is a
   function call for the game, so only the AAPCS64 callee-saved state must
   survive; a probe's entry (hook_asm.s) keeps every register and the flags. */
#include "o2n/gamelog.h"

#include <switch/kernel/svc.h>

#include "o2n/codec.h"
#include "o2n/gate.h"
#include "o2n/gfx.h"
#include "o2n/log.h"
#include "o2n/romfs_io.h"
#include "o2n/util.h"

static uint32_t g_count, g_peeked;
static O2nPeek g_peeks[O2N_PEEK_MAX];
static uint32_t g_npeeks;

/* Probes: where, the test (cond_of[i] < 0: none), hits and hits shown. */
static O2nPatch g_probe[O2N_PROBE_SLOTS];
static O2nPeekCond g_cond[O2N_PROBE_SLOTS];
static int8_t g_cond_of[O2N_PROBE_SLOTS];
static uint32_t g_nprobes, g_probe_hits[O2N_PROBE_SLOTS], g_probe_shown[O2N_PROBE_SLOTS];
/* probe_values: the value each probe logs (has_val[i]: one) and the
   values it has seen, under a lock per probe (probes run on any thread). */
static O2nPeek g_val[O2N_PROBE_SLOTS];
static bool g_has_val[O2N_PROBE_SLOTS];
static uint64_t g_seen[O2N_PROBE_SLOTS][O2N_PROBE_VALUES];
static uint32_t g_nseen[O2N_PROBE_SLOTS];
static bool g_seen_lock[O2N_PROBE_SLOTS];
/* The present gate's veneer (O2N_PROBE_SLOTS: none) and its register. */
static uint32_t g_gate_slot = O2N_PROBE_SLOTS, g_gate_reg;
static uint32_t g_load_slot = O2N_PROBE_SLOTS, g_load_reg;
static uint32_t g_steps_slot = O2N_PROBE_SLOTS, g_steps_reg;

uint32_t o2n_game_log_count(void)
{
    return __atomic_load_n(&g_count, __ATOMIC_RELAXED);
}

void o2n_game_log_set_peeks(const O2nPeek *p, uint32_t n)
{
    if (n > O2N_PEEK_MAX) {
        n = O2N_PEEK_MAX;
    }
    o2n_memcpy(g_peeks, p, n * sizeof(*p));
    g_npeeks = n;
}

static bool read_word(void *ctx, uint64_t addr, uint64_t *out)
{
    (void)ctx;
    if (!o2n_gate_readable(addr, 8)) {
        return false;
    }
    const volatile uint8_t *b = (const volatile uint8_t *)(uintptr_t)addr;
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) {
        v = v << 8 | b[i];
    }
    *out = v;
    return true;
}

/* Logs one peek: up to 0x40 bytes as words; a larger size also as the
   SHA-256 of its readable bytes (up to the first unreadable page). */
static void log_peek(const O2nPeek *p, uint64_t addr)
{
    MemoryInfo mi = {0};
    u32 pi = 0;
    svcQueryMemory(&mi, &pi, addr);
    O2N_INFO("game:   dump %s: 0x%lx (memory state 0x%x, attr 0x%x, perm %u)", p->text,
             (unsigned long)addr, mi.type, mi.attr, mi.perm);
    uint64_t shown = p->size < 0x40 ? p->size : 0x40;
    for (uint64_t o = 0; o < shown; o += 0x20) {
        char line[160];
        size_t len = (size_t)o2n_snprintf(line, sizeof(line), "+0x%02lx:", (unsigned long)o);
        for (uint64_t k = o; k < o + 0x20 && k < shown; k += 8) {
            uint64_t v;
            if (read_word(NULL, addr + k, &v)) {
                len += (size_t)o2n_snprintf(line + len, sizeof(line) - len, " %016lx",
                                            (unsigned long)v);
            } else {
                len += (size_t)o2n_snprintf(line + len, sizeof(line) - len, " ????????????????");
            }
            if (len >= sizeof(line)) {
                break;
            }
        }
        O2N_INFO("game:     %s", line);
    }
    if (p->size <= 0x40) {
        return;
    }
    O2nSha256 c;
    o2n_sha256_init(&c);
    uint64_t done = 0;
    while (done < p->size) {
        uint64_t page_end = ((addr + done) | 0xFFF) + 1;
        uint64_t n = page_end - (addr + done);
        if (n > p->size - done) {
            n = p->size - done;
        }
        if (!o2n_gate_readable(addr + done, n)) {
            break;
        }
        o2n_sha256_update(&c, (const void *)(uintptr_t)(addr + done), n);
        done += n;
    }
    uint8_t h[32];
    o2n_sha256_final(&c, h);
    char hex[65];
    for (int i = 0; i < 32; i++) {
        hex[2 * i] = "0123456789abcdef"[h[i] >> 4];
        hex[2 * i + 1] = "0123456789abcdef"[h[i] & 15];
    }
    hex[64] = 0;
    O2N_INFO("game:     sha256 of 0x%lx readable bytes of 0x%x: %s", (unsigned long)done, p->size,
             hex);
}

static bool peek_is_at(const O2nPeek *p, const char *at)
{
    char want[48];
    o2n_snprintf(want, sizeof(want), "%s+0x%x", p->module, p->offset);
    return o2n_strcmp(want, at) == 0;
}

/* The peeks at `at`, from regs[r - first] for register r (registers outside
   [first, first + nregs) are not known there). near_reads: for a dump larger
   than 0x40 bytes, also the RomFS reads that wrote near it. */
static void show_peeks(const char *at, const uint64_t *regs, uint32_t first, uint32_t nregs,
                       bool near_reads)
{
    for (uint32_t i = 0; i < g_npeeks; i++) {
        const O2nPeek *p = &g_peeks[i];
        if (!peek_is_at(p, at)) {
            continue;
        }
        if (p->reg < first || p->reg >= first + nregs) {
            O2N_INFO("game:   dump %s: x%u is not known here", p->text, p->reg);
            continue;
        }
        uint64_t addr = 0;
        uint32_t failed = 0;
        if (!o2n_peek_eval(p, regs[p->reg - first], read_word, NULL, &addr, &failed)) {
            O2N_INFO("game:   dump %s: load %u failed", p->text, failed + 1);
            continue;
        }
        log_peek(p, addr);
        if (near_reads && p->size > 0x40) {
            o2n_romfs_io_log_recent(addr > 0x400000 ? addr - 0x400000 : 0, addr + 0x400000, 24,
                                    8);
        }
    }
}

static void run_peeks(const char *from, const uint64_t *cs)
{
    bool any = false;
    for (uint32_t i = 0; i < g_npeeks && !any; i++) {
        any = peek_is_at(&g_peeks[i], from);
    }
    if (!any) {
        return;
    }
    uint32_t n = __atomic_add_fetch(&g_peeked, 1, __ATOMIC_RELAXED);
    if (n > O2N_GAME_LOG_PEEKED) {
        return;
    }
    /* For a large dump (a buffer), which RomFS reads wrote near it: the
       first two such messages. */
    show_peeks(from, cs, 19, 10, n <= 2);
}

void o2n_probe_set(const O2nPatch *p, uint32_t n, const O2nPeekCond *c, uint32_t nc)
{
    if (n > O2N_PROBE_SLOTS) {
        n = O2N_PROBE_SLOTS;
    }
    for (uint32_t i = 0; i < n; i++) {
        o2n_memcpy(&g_probe[i], &p[i], sizeof(p[i]));
        g_cond_of[i] = -1;
        for (uint32_t k = 0; k < nc && k < O2N_PROBE_MAX; k++) {
            if (o2n_strcmp(c[k].at.module, p[i].module) == 0 && c[k].at.offset == p[i].offset) {
                o2n_memcpy(&g_cond[i], &c[k], sizeof(c[k]));
                g_cond_of[i] = (int8_t)k;
            }
        }
    }
    __atomic_store_n(&g_nprobes, n, __ATOMIC_RELEASE);
}

void o2n_probe_set_values(const O2nPeek *v, uint32_t nv)
{
    uint32_t n = __atomic_load_n(&g_nprobes, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < n; i++) {
        for (uint32_t k = 0; k < nv && k < O2N_PROBE_MAX; k++) {
            if (o2n_strcmp(v[k].module, g_probe[i].module) == 0 && v[k].offset == g_probe[i].offset) {
                o2n_memcpy(&g_val[i], &v[k], sizeof(v[k]));
                __atomic_store_n(&g_has_val[i], true, __ATOMIC_RELEASE);
            }
        }
    }
}

/* A probe_values hit: logs the value when this probe has not seen it. */
static void probe_value(uint32_t index, const uint64_t *regs, uint32_t hit)
{
    const O2nPeek *v = &g_val[index];
    uint64_t val = 0;
    uint32_t failed = 0;
    bool ok = o2n_peek_eval(v, regs[v->reg], read_word, NULL, &val, &failed);
    if (!ok) {
        val = ~0ull; /* one entry for every failed load */
    }
    while (__atomic_test_and_set(&g_seen_lock[index], __ATOMIC_ACQUIRE)) {
    }
    uint32_t n = g_nseen[index];
    bool fresh = true;
    for (uint32_t i = 0; i < n && i < O2N_PROBE_VALUES && fresh; i++) {
        fresh = g_seen[index][i] != val;
    }
    if (fresh) {
        if (n < O2N_PROBE_VALUES) {
            g_seen[index][n] = val;
        }
        g_nseen[index] = n + 1;
    }
    __atomic_clear(&g_seen_lock[index], __ATOMIC_RELEASE);
    if (!fresh || n > O2N_PROBE_VALUES) {
        return;
    }
    const O2nPatch *p = &g_probe[index];
    char at[48];
    o2n_snprintf(at, sizeof(at), "%s+0x%x", p->module, p->offset);
    if (n == O2N_PROBE_VALUES) {
        O2N_INFO("probe %s (%s): more than %u values; later new ones are not logged", at,
                 p->note[0] ? p->note : "no note", O2N_PROBE_VALUES);
        return;
    }
    char d[48], lr[48];
    if (ok) {
        o2n_gate_describe(val, d, sizeof(d));
    } else {
        o2n_snprintf(d, sizeof(d), "unreadable (load %u)", failed + 1);
    }
    o2n_gate_describe(regs[30], lr, sizeof(lr));
    uint64_t t;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(t));
    O2N_INFO("probe %s (%s): value %u: %s = %s, hit %u, uptime %lu ms, lr %s", at,
             p->note[0] ? p->note : "no note", n + 1, v->text, d, hit,
             (unsigned long)(t / 19200u), lr);
}

void o2n_probe_set_gate(uint32_t slot, uint32_t reg)
{
    g_gate_reg = reg <= 15 ? reg : 0;
    __atomic_store_n(&g_gate_slot, slot, __ATOMIC_RELEASE);
}

void o2n_probe_set_load(uint32_t slot, uint32_t reg)
{
    g_load_reg = reg <= 15 ? reg : 0;
    __atomic_store_n(&g_load_slot, slot, __ATOMIC_RELEASE);
}

void o2n_probe_set_steps(uint32_t slot, uint32_t reg)
{
    g_steps_reg = reg <= 15 ? reg : 0;
    __atomic_store_n(&g_steps_slot, slot, __ATOMIC_RELEASE);
}

uint32_t o2n_probe_hits(uint32_t *out, uint32_t max)
{
    uint32_t n = __atomic_load_n(&g_nprobes, __ATOMIC_ACQUIRE);
    if (n > max) {
        n = max;
    }
    for (uint32_t i = 0; i < n; i++) {
        out[i] = __atomic_load_n(&g_probe_shown[i], __ATOMIC_RELAXED);
    }
    return n;
}

void o2n_probe_name(uint32_t i, char *out, size_t size)
{
    if (i >= O2N_PROBE_SLOTS) {
        o2n_snprintf(out, size, "probe %u", i);
        return;
    }
    const O2nPatch *p = &g_probe[i];
    if (p->note[0]) {
        o2n_snprintf(out, size, "%s", p->note);
    } else {
        o2n_snprintf(out, size, "%s+0x%x", p->module, p->offset);
    }
}

void o2n_probe_frame(uint32_t index, uint64_t *regs)
{
    if (index >= __atomic_load_n(&g_nprobes, __ATOMIC_ACQUIRE)) {
        return;
    }
    if (index == __atomic_load_n(&g_gate_slot, __ATOMIC_ACQUIRE)) {
        /* The veneer puts the registers back from regs before the game's
           instruction runs, so this sets what it stores. */
        o2n_nvn_present_gate(&regs[g_gate_reg]);
        return;
    }
    if (index == __atomic_load_n(&g_load_slot, __ATOMIC_ACQUIRE)) {
        o2n_nvn_scene_gpu_time(&regs[g_load_reg]);
        return;
    }
    if (index == __atomic_load_n(&g_steps_slot, __ATOMIC_ACQUIRE)) {
        o2n_nvn_frame_steps(&regs[g_steps_reg]);
        return;
    }
    uint32_t hit = __atomic_add_fetch(&g_probe_hits[index], 1, __ATOMIC_RELAXED);
    const O2nPatch *p = &g_probe[index];
    if (g_cond_of[index] >= 0) {
        const O2nPeekCond *c = &g_cond[index];
        bool yes = false;
        if (!o2n_peek_cond_eval(c, regs[c->at.reg], read_word, NULL, &yes) || !yes) {
            return;
        }
    }
    if (__atomic_load_n(&g_has_val[index], __ATOMIC_ACQUIRE)) {
        __atomic_add_fetch(&g_probe_shown[index], 1, __ATOMIC_RELAXED);
        probe_value(index, regs, hit);
        return;
    }
    uint32_t shown = __atomic_add_fetch(&g_probe_shown[index], 1, __ATOMIC_RELAXED);
    if (shown > O2N_PROBE_SHOWN) {
        return;
    }
    char at[48], lr[48];
    o2n_snprintf(at, sizeof(at), "%s+0x%x", p->module, p->offset);
    o2n_gate_describe(regs[30], lr, sizeof(lr));
    O2N_INFO("probe %s (%s): hit %u%s%s, lr %s", at, p->note[0] ? p->note : "no note", hit,
             g_cond_of[index] >= 0 ? ", where " : "",
             g_cond_of[index] >= 0 ? g_cond[index].text : "", lr);
    for (uint32_t r = 0; r < 32; r += 4) {
        static const char *const k_name[] = {"x0",  "x4",  "x8",  "x12", "x16",
                                             "x20", "x24", "x28"};
        if (r == 28) {
            O2N_INFO("probe   x28 %016lx x29 %016lx x30 %016lx sp %016lx",
                     (unsigned long)regs[28], (unsigned long)regs[29], (unsigned long)regs[30],
                     (unsigned long)regs[31]);
        } else {
            O2N_INFO("probe   %s.. %016lx %016lx %016lx %016lx", k_name[r / 4],
                     (unsigned long)regs[r], (unsigned long)regs[r + 1],
                     (unsigned long)regs[r + 2], (unsigned long)regs[r + 3]);
        }
    }
    show_peeks(at, regs, 0, 32, shown == 1);
}

/* AAPCS64 va_list as GCC lays it out. */
typedef struct {
    void *stack;
    void *gr_top;
    void *vr_top;
    int gr_offs;
    int vr_offs;
} RawVaList;
_Static_assert(sizeof(RawVaList) == sizeof(__builtin_va_list), "AAPCS64 va_list");

void o2n_game_log_frame(const char *fmt, const uint64_t *gp, const uint64_t *cs, uint64_t lr,
                        uint64_t sp)
{
    uint32_t n = __atomic_add_fetch(&g_count, 1, __ATOMIC_RELAXED);
    if (n > O2N_GAME_LOG_LINES) {
        if (n == O2N_GAME_LOG_LINES + 1) {
            O2N_INFO("game: more than %u messages; later ones are not logged",
                     O2N_GAME_LOG_LINES);
        }
        return;
    }
    char from[48];
    o2n_gate_describe(lr, from, sizeof(from));
    if (!fmt || !o2n_gate_readable((uint64_t)(uintptr_t)fmt, 1)) {
        O2N_INFO("game: (unreadable format %p) (from %s)", (const void *)fmt, from);
        return;
    }
    /* x1..x7 are at gp[0..6], the stack arguments at the caller's sp. FP
       arguments are not passed on: the formatter has no FP conversions. */
    RawVaList raw = {(void *)(uintptr_t)sp, (void *)(gp + 7), (void *)(uintptr_t)sp, -56, 0};
    __builtin_va_list ap;
    o2n_memcpy(&ap, &raw, sizeof(raw));
    char msg[400];
    o2n_vsnprintf(msg, sizeof(msg), fmt, ap);
    size_t len = o2n_strlen(msg);
    while (len && (msg[len - 1] == '\n' || msg[len - 1] == '\r')) {
        msg[--len] = 0;
    }
    O2N_INFO("game: %s (from %s)", msg, from);
    if (g_npeeks) {
        run_peeks(from, cs);
    }
}
