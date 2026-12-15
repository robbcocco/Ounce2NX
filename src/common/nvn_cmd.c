#include "o2n/nvn_cmd.h"

#include "o2n/util.h"

#define ADDR_MASK O2N_NVN_CTL_ADDR_MASK
#define LEN_MASK O2N_NVN_CTL_LEN_MASK

static uint64_t piece_entry(const uint8_t *addr, uint64_t len)
{
    return O2N_NVN_CTL_PIECE << 62 | (len >> 3) << 44 | ((uint64_t)(uintptr_t)addr >> 3);
}

static uint64_t link_entry(const uint8_t *addr)
{
    return O2N_NVN_CTL_LINK << 62 | ((uint64_t)(uintptr_t)addr >> 3);
}

O2nNvnCbStats g_o2n_nvn_cb_stats;
uint64_t (*g_o2n_nvn_cb_clock)(void);
bool g_o2n_nvn_cmd_remember;
uint32_t g_o2n_nvn_cmd_min = O2N_NVN_CMD_MIN_DEFAULT;
bool g_o2n_nvn_cmd_spill;
bool g_o2n_nvn_cmd_spill_alt;
void *(*g_o2n_nvn_spill_alloc)(void);
void (*g_o2n_nvn_spill_free)(void *p);
bool (*g_o2n_nvn_spill_owns)(const void *p);

/* Whether b is a spill block c took (the list's pointers live in the game's
   memory). */
static bool spill_of(const O2nNvnCmd *c, const O2nNvnSpill *b)
{
    bool (*owns)(const void *) = g_o2n_nvn_spill_owns;
    return b && !((uintptr_t)b & 15u) && (!owns || owns(b)) && b->owner == c;
}

/* Leaves the spill block the command memory is in, if it is in one: its
   record bytes go to the counts. */
static void spill_leave(O2nNvnCmd *c)
{
    if (c->spill_cmd) {
        c->spill_cmd = 0;
        if (c->cur && c->end) {
            uint64_t n = (uint64_t)(c->cur - (c->end - O2N_NVN_SPILL_DATA));
            __atomic_fetch_add(&g_o2n_nvn_cb_stats.spill_bytes, n, __ATOMIC_RELAXED);
        }
    }
}

/* The data of a new spill block for c, or NULL (the game's callback then). */
static uint8_t *spill_take(O2nNvnCmd *c)
{
    if (!c->spill_ok || !__atomic_load_n(&g_o2n_nvn_cmd_spill, __ATOMIC_RELAXED)) {
        return NULL;
    }
    void *(*alloc)(void) = g_o2n_nvn_spill_alloc;
    O2nNvnSpill *b =
        alloc && c->spill_used < O2N_NVN_SPILL_MAX ? (O2nNvnSpill *)alloc() : NULL;
    if (!b) {
        __atomic_fetch_add(&g_o2n_nvn_cb_stats.spill_fails, 1, __ATOMIC_RELAXED);
        return NULL;
    }
    b->next = (O2nNvnSpill *)c->spill;
    b->owner = c;
    c->spill = b;
    c->spill_used++;
    __atomic_fetch_add(&g_o2n_nvn_cb_stats.spills, 1, __ATOMIC_RELAXED);
    return (uint8_t *)(b + 1);
}

/* Command memory ran out for a record of n bytes: on in a spill block. */
static bool spill_command(O2nNvnCmd *c, size_t n)
{
    if (n > O2N_NVN_SPILL_DATA) {
        return false;
    }
    uint8_t *d = spill_take(c);
    if (!d) {
        return false;
    }
    spill_leave(c);
    c->cur = d;
    c->end = d + O2N_NVN_SPILL_DATA;
    c->spill_cmd = 1;
    return true;
}

/* Control memory ran out: on in a spill block, a list already begun linked
   there (as o2n_nvn_cmd_add_control does). */
static bool spill_control(O2nNvnCmd *c)
{
    uint8_t *d = spill_take(c);
    if (!d) {
        return false;
    }
    if (c->recording && c->handle && c->ctl && (size_t)(c->ctl_end - c->ctl) >= 8) {
        *(uint64_t *)c->ctl = link_entry(d);
        c->ctl += 8;
    }
    c->ctl = d;
    c->ctl_end = d + O2N_NVN_SPILL_DATA;
    c->spill_ctl = 1;
    return true;
}

/* Gives back c's spill blocks; the current memory leaves them first. */
static void spill_give_back(O2nNvnCmd *c)
{
    spill_leave(c);
    if (!c->spill) {
        return;
    }
    if (c->spill_ctl) {
        c->ctl = c->ctl_end = NULL;
        c->spill_ctl = 0;
    }
    /* A write position in a block given back is dropped. */
    O2nNvnSpill *b = (O2nNvnSpill *)c->spill;
    void (*give)(void *) = g_o2n_nvn_spill_free;
    for (uint32_t i = 0; give && i <= O2N_NVN_SPILL_MAX && spill_of(c, b); i++) {
        O2nNvnSpill *next = b->next;
        uint8_t *d = (uint8_t *)(b + 1);
        if (c->cur >= d && c->cur <= d + O2N_NVN_SPILL_DATA) {
            c->cur = c->end = c->piece = NULL;
        }
        b->owner = NULL;
        give(b);
        b = next;
    }
    c->spill = NULL;
    c->spill_used = 0;
}

void o2n_nvn_cmd_init(O2nNvnCmd *c, void *dev)
{
    uint64_t game10 = c->game10;
    uint32_t magic = c->magic;
    /* Set up before: what the last round wrote stays for the next round's
       first ask (g_o2n_nvn_cmd_remember). */
    bool before = magic == O2N_NVN_CMD_MAGIC || magic == O2N_NVN_CMD_DONE;
    uint64_t last = before ? (uint64_t)c->round + c->cmd_used : 0;
    /* Initialize without Finalize: the spill blocks stay (the recordings in
       them may still be used) until Finalize, and this round takes none. */
    void *keep = NULL;
    uint16_t kept = 0;
    if (magic == O2N_NVN_CMD_MAGIC) {
        spill_leave(c);
        keep = c->spill;
        kept = c->spill_used;
    }
    uint8_t *p = (uint8_t *)c;
    for (size_t i = 0; i < sizeof(*c); i++) {
        p[i] = 0;
    }
    c->game10 = game10;
    c->last_round = last < O2N_NVN_REMEMBER_MAX ? (uint32_t)last : O2N_NVN_REMEMBER_MAX;
    c->spill = keep;
    c->spill_used = kept;
    c->spill_ok = magic == O2N_NVN_CMD_DONE;
    c->magic = O2N_NVN_CMD_MAGIC;
    c->dev = dev;
}

void o2n_nvn_cmd_fini(O2nNvnCmd *c)
{
    if (c->magic != O2N_NVN_CMD_MAGIC) {
        return;
    }
    spill_give_back(c);
    c->recording = 0;
    c->magic = O2N_NVN_CMD_DONE;
}

void o2n_nvn_cmd_set_callback(O2nNvnCmd *c, O2nNvnMemCb cb)
{
    c->cb = cb;
}

void o2n_nvn_cmd_set_callback_data(O2nNvnCmd *c, void *data)
{
    c->cb_data = data;
}

static bool ctl_room(const O2nNvnCmd *c, size_t n)
{
    return c->ctl && (size_t)(c->ctl_end - c->ctl) >= n;
}

/* The least the Switch 2 driver asks the game's memory callback for (read in
   its code, in Donkey Kong Bananza's SDK): the bytes it needs but at least 512
   of command memory, and 256 of control memory. Games size their blocks from
   it. Mario Tennis gives the larger of twice its last block and the size
   asked, its draw jobs start again from 256 bytes at each new recording, and
   it takes a game-wide lock for each block and again to free it. Asking for
   the record's own size (and 16 bytes of control memory) gave each recording
   one block more than on a Switch 2. The command memory least is
   g_o2n_nvn_cmd_min (game.ini nvn_command_min, 512 by default). */
#define CB_MIN_CONTROL 256u

static void call_cb(O2nNvnCmd *c, int event, size_t min)
{
    if (!c->cb) {
        return;
    }
    size_t least = event == O2N_NVN_OUT_OF_COMMAND_MEMORY ? g_o2n_nvn_cmd_min : CB_MIN_CONTROL;
    if (min < least) {
        min = least;
    }
    /* The round's first command memory ask (o2n/nvn_cmd.h). */
    if (event == O2N_NVN_OUT_OF_COMMAND_MEMORY && c->last_round) {
        if (g_o2n_nvn_cmd_remember && min < c->last_round) {
            min = c->last_round;
            __atomic_fetch_add(&g_o2n_nvn_cb_stats.raised, 1, __ATOMIC_RELAXED);
            __atomic_fetch_add(&g_o2n_nvn_cb_stats.raised_bytes, min, __ATOMIC_RELAXED);
        }
        c->last_round = 0;
    }
    __atomic_fetch_add(&g_o2n_nvn_cb_stats.calls[event & 1], 1, __ATOMIC_RELAXED);
    uint64_t (*clock)(void) = g_o2n_nvn_cb_clock;
    uint64_t t0 = clock ? clock() : 0;
    c->cb_depth++;
    c->cb((void *)c, event, min, c->cb_data);
    c->cb_depth--;
    if (clock) {
        uint64_t d = clock() - t0;
        __atomic_fetch_add(&g_o2n_nvn_cb_stats.ticks, d, __ATOMIC_RELAXED);
        uint64_t m = __atomic_load_n(&g_o2n_nvn_cb_stats.ticks_max, __ATOMIC_RELAXED);
        while (d > m && !__atomic_compare_exchange_n(&g_o2n_nvn_cb_stats.ticks_max, &m, d, true,
                                                     __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        }
    }
}

/* Writes one entry and keeps 8 bytes after it for the link or end that
   follows. Asks the game for control memory when there is no room. */
static bool ctl_put(O2nNvnCmd *c, uint64_t e)
{
    if (!ctl_room(c, 16)) {
        if (!spill_control(c)) {
            call_cb(c, O2N_NVN_OUT_OF_CONTROL_MEMORY, 16);
        }
        if (!ctl_room(c, 16)) {
            return false;
        }
    }
    if (!c->handle) {
        c->handle = (uint64_t *)c->ctl;
    }
    *(uint64_t *)c->ctl = e;
    c->ctl += 8;
    if (!c->spill_ctl) {
        c->ctl_used += 8;
    }
    return true;
}

static void close_piece(O2nNvnCmd *c, bool defer)
{
    if (!c->piece) {
        return;
    }
    uint64_t len = (uint64_t)(c->cur - c->piece);
    uint64_t e = piece_entry(c->piece, len);
    c->piece = NULL;
    if (len == 0) {
        return;
    }
    if (defer) {
        c->pending = e;
    } else if (!ctl_put(c, e)) {
        c->drops++;
    }
}

static void flush_pending(O2nNvnCmd *c)
{
    if (c->pending) {
        uint64_t e = c->pending;
        c->pending = 0;
        if (!ctl_put(c, e)) {
            c->drops++;
        }
    }
}

void o2n_nvn_cmd_add_command(O2nNvnCmd *c, void *mem, size_t size)
{
    /* Inside a game call: the control entry of the piece this ends is
       written at the next record, not here, so that the game's
       control-memory callback never runs inside this call. */
    if (c->recording) {
        close_piece(c, true);
    }
    if (c->cmd_used) {
        __atomic_fetch_add(&g_o2n_nvn_cb_stats.bytes, c->cmd_used, __ATOMIC_RELAXED);
        uint64_t r = (uint64_t)c->round + c->cmd_used;
        c->round = r < UINT32_MAX ? (uint32_t)r : UINT32_MAX;
    }
    spill_leave(c);
    uint8_t *m = (uint8_t *)mem;
    uintptr_t a = ((uintptr_t)m + 7) & ~(uintptr_t)7;
    size_t skip = (size_t)(a - (uintptr_t)m);
    c->cur = (uint8_t *)a;
    c->end = (uint8_t *)a + (size > skip ? (size - skip) & ~(size_t)7 : 0);
    c->cmd_size = size < UINT32_MAX ? (uint32_t)size : UINT32_MAX;
    c->cmd_used = 0;
}

void o2n_nvn_cmd_add_control(O2nNvnCmd *c, void *mem, size_t size)
{
    uint8_t *m = (uint8_t *)mem;
    uintptr_t a = ((uintptr_t)m + 7) & ~(uintptr_t)7;
    size_t skip = (size_t)(a - (uintptr_t)m);
    size_t n = size > skip ? (size - skip) & ~(size_t)7 : 0;
    /* A list already in the old block goes on in the new one. */
    if (c->recording && c->handle && ctl_room(c, 8) && n >= 8) {
        *(uint64_t *)c->ctl = link_entry((uint8_t *)a);
        c->ctl += 8;
    }
    c->ctl = (uint8_t *)a;
    c->ctl_end = (uint8_t *)a + n;
    c->ctl_size = size < UINT32_MAX ? (uint32_t)size : UINT32_MAX;
    c->ctl_used = 0;
    c->spill_ctl = 0;
}

void o2n_nvn_cmd_begin(O2nNvnCmd *c)
{
    c->recording = 1;
    c->handle = NULL;
    c->piece = NULL;
    c->pending = 0;
}

uint64_t o2n_nvn_cmd_end(O2nNvnCmd *c)
{
    if (!c->recording) {
        return 0;
    }
    flush_pending(c);
    close_piece(c, false);
    c->recording = 0;
    __atomic_fetch_add(&g_o2n_nvn_cb_stats.recordings, 1, __ATOMIC_RELAXED);
    if (!ctl_room(c, 8)) {
        if (!spill_control(c)) {
            call_cb(c, O2N_NVN_OUT_OF_CONTROL_MEMORY, 8);
        }
        if (!ctl_room(c, 8)) {
            c->handle = NULL;
            return 0;
        }
    }
    if (!c->handle) {
        c->handle = (uint64_t *)c->ctl;
    }
    *(uint64_t *)c->ctl = 0;
    c->ctl += 8;
    if (!c->spill_ctl) {
        c->ctl_used += 8;
    }
    uint64_t h = (uint64_t)(uintptr_t)c->handle;
    c->handle = NULL;
    return h;
}

void *o2n_nvn_cmd_put(O2nNvnCmd *c, uint32_t op, uint32_t payload)
{
    if (!c->recording) {
        c->drops++;
        return NULL;
    }
    size_t n = ((size_t)payload + 8 + 7) & ~(size_t)7;
    if (n > O2N_NVN_REC_MAX) {
        c->drops++;
        return NULL;
    }
    flush_pending(c);
    if ((size_t)(c->end - c->cur) < n || !c->cur) {
        close_piece(c, false);
        if (!spill_command(c, n)) {
            call_cb(c, O2N_NVN_OUT_OF_COMMAND_MEMORY, n);
            flush_pending(c);
        }
        if (!c->cur || (size_t)(c->end - c->cur) < n) {
            c->drops++;
            return NULL;
        }
    }
    if (c->piece && (uint64_t)(c->cur - c->piece) + n > O2N_NVN_PIECE_MAX) {
        close_piece(c, false);
    }
    if (!c->piece) {
        c->piece = c->cur;
    }
    uint32_t *h = (uint32_t *)c->cur;
    h[0] = op;
    h[1] = (uint32_t)n;
    c->cur += n;
    if (!c->spill_cmd) {
        c->cmd_used += n;
    }
    return h + 2;
}

/* A handle that could not be called or copied is counted for the frame
   pacing report (O2nNvnCbStats call_fails, call_zero). */
static bool call_counted(bool ok, uint64_t handle)
{
    if (!ok) {
        __atomic_add_fetch(&g_o2n_nvn_cb_stats.call_fails, 1, __ATOMIC_RELAXED);
        if (!handle) {
            __atomic_add_fetch(&g_o2n_nvn_cb_stats.call_zero, 1, __ATOMIC_RELAXED);
        }
    }
    return ok;
}

static bool call_one(O2nNvnCmd *c, uint64_t handle)
{
    if (!c->recording || !handle || (handle & 7)) {
        return false;
    }
    flush_pending(c);
    close_piece(c, false);
    const uint64_t *e = (const uint64_t *)(uintptr_t)handle;
    for (uint32_t steps = 0; e && ((uintptr_t)e & 7) == 0; steps++) {
        if (steps > O2N_NVN_WALK_MAX_ENTRIES) {
            return false;
        }
        uint64_t v = *e;
        if (v == 0) {
            return true;
        }
        uint64_t kind = v >> 62;
        if (kind == O2N_NVN_CTL_LINK) {
            e = (const uint64_t *)(uintptr_t)((v & ADDR_MASK) << 3);
            continue;
        }
        if (kind != O2N_NVN_CTL_PIECE) {
            return false;
        }
        if (!ctl_put(c, v)) {
            c->drops++;
            return false;
        }
        e++;
    }
    return false;
}

void o2n_nvn_cmd_split(O2nNvnCmd *c)
{
    if (c->recording) {
        flush_pending(c);
        close_piece(c, false);
    }
}

typedef struct {
    O2nNvnCmd *c;
    bool ok;
    uint32_t head, prev;
} CopyCtx;

static void copy_rec(void *ctx, uint32_t op, const void *payload, uint32_t size)
{
    CopyCtx *k = ctx;
    if (op == k->head && k->prev != op) {
        o2n_nvn_cmd_split(k->c);
    }
    k->prev = op;
    void *p = o2n_nvn_cmd_put(k->c, op, size);
    if (!p) {
        k->ok = false;
        return;
    }
    o2n_memcpy(p, payload, size);
}

bool o2n_nvn_cmd_call(O2nNvnCmd *c, uint64_t handle)
{
    return call_counted(call_one(c, handle), handle);
}

bool o2n_nvn_cmd_copy(O2nNvnCmd *c, uint64_t handle, uint32_t head_op)
{
    bool ok = false;
    if (c->recording && handle && !(handle & 7)) {
        CopyCtx k = {c, true, head_op, ~head_op};
        O2nNvnWalk w;
        o2n_nvn_cmd_walk(handle, copy_rec, &k, &w);
        ok = k.ok && !w.bad;
    }
    return call_counted(ok, handle);
}

size_t o2n_nvn_cmd_command_free(const O2nNvnCmd *c)
{
    return c->cur && c->end > c->cur ? (size_t)(c->end - c->cur) : 0;
}

size_t o2n_nvn_cmd_control_free(const O2nNvnCmd *c)
{
    return c->ctl && c->ctl_end > c->ctl ? (size_t)(c->ctl_end - c->ctl) : 0;
}

void o2n_nvn_cmd_walk(uint64_t handle, O2nNvnRecFn fn, void *ctx, O2nNvnWalk *out)
{
    o2n_nvn_cmd_walk_inline(handle, fn, ctx, out);
}

int32_t o2n_nvn_cmd_pieces(uint64_t handle, uint32_t max)
{
    const uint64_t *e = (const uint64_t *)(uintptr_t)handle;
    int32_t n = 0;
    if (!handle) {
        return 0;
    }
    for (uint32_t steps = 0; e && !((uintptr_t)e & 7) && steps < max; steps++) {
        uint64_t v = *e;
        if (!v) {
            return n;
        }
        if (v >> 62 == O2N_NVN_CTL_LINK) {
            e = (const uint64_t *)(uintptr_t)((v & O2N_NVN_CTL_ADDR_MASK) << 3);
            continue;
        }
        if (v >> 62 != O2N_NVN_CTL_PIECE) {
            return -1;
        }
        n++;
        e++;
    }
    return -2;
}

void o2n_nvn_cmd_flatten(uint64_t handle, uint64_t *out, int32_t n)
{
    const uint64_t *e = (const uint64_t *)(uintptr_t)handle;
    for (int32_t k = 0; k < n && e && !((uintptr_t)e & 7);) {
        uint64_t v = *e;
        if (v >> 62 == O2N_NVN_CTL_LINK) {
            e = (const uint64_t *)(uintptr_t)((v & O2N_NVN_CTL_ADDR_MASK) << 3);
            continue;
        }
        if (v >> 62 != O2N_NVN_CTL_PIECE) {
            break;
        }
        *out++ = v;
        e++;
        k++;
    }
    *out = 0;
}
