#include <stddef.h>
#include <string.h>

#include "o2n/gsfold.h"

/* Words each step takes from the stack and leaves on it (0, 0: unknown). */
static void gsf_arity(uint8_t op, uint32_t *take, uint32_t *give)
{
    *take = 0;
    *give = 0;
    if (op == O2N_GSF_CONST) {
        *give = 1;
    } else if (op == O2N_GSF_LOAD || op == O2N_GSF_F2I || op == O2N_GSF_F2U) {
        *take = 1;
        *give = 1;
    } else if (op >= O2N_GSF_ADD && op <= O2N_GSF_XOR) {
        *take = 2;
        *give = 1;
    }
}

/* The bytes that follow a step's own byte. */
static uint32_t gsf_operand(uint8_t op)
{
    return op == O2N_GSF_CONST ? 4u : op == O2N_GSF_LOAD ? 1u : 0u;
}

static bool gsf_f2i(uint32_t bits, bool sign, uint32_t *out)
{
    float f;
    memcpy(&f, &bits, sizeof(f));
    if (sign) {
        if (!(f >= -2147483648.0f && f < 2147483648.0f)) {
            return false; /* NaN too */
        }
        *out = (uint32_t)(int32_t)f;
        return true;
    }
    if (!(f > -1.0f && f < 4294967296.0f)) {
        return false;
    }
    *out = (uint32_t)f;
    return true;
}

bool o2n_gsfold_run(const uint8_t *code, uint32_t n, O2nGsFoldRead read, void *ctx,
                    uint32_t *out)
{
    uint32_t st[O2N_GSFOLD_STACK];
    uint32_t sp = 0;
    for (uint32_t i = 0; i < n;) {
        uint8_t op = code[i++];
        uint32_t take, give;
        gsf_arity(op, &take, &give);
        if (!give || n - i < gsf_operand(op) || sp < take || sp - take + give > O2N_GSFOLD_STACK) {
            return false;
        }
        if (op == O2N_GSF_CONST) {
            st[sp++] = (uint32_t)code[i] | (uint32_t)code[i + 1] << 8 |
                       (uint32_t)code[i + 2] << 16 | (uint32_t)code[i + 3] << 24;
            i += 4;
            continue;
        }
        if (op == O2N_GSF_LOAD) {
            uint32_t bank = code[i++];
            if (bank >= O2N_GSFOLD_BANKS || !read || !read(ctx, bank, st[sp - 1], &st[sp - 1])) {
                return false;
            }
            continue;
        }
        if (op == O2N_GSF_F2I || op == O2N_GSF_F2U) {
            if (!gsf_f2i(st[sp - 1], op == O2N_GSF_F2I, &st[sp - 1])) {
                return false;
            }
            continue;
        }
        uint32_t b = st[--sp], a = st[sp - 1], v;
        switch (op) {
        case O2N_GSF_ADD:
            v = a + b;
            break;
        case O2N_GSF_SUB:
            v = a - b;
            break;
        case O2N_GSF_MUL:
            v = a * b;
            break;
        case O2N_GSF_SHL:
        case O2N_GSF_SHR:
        case O2N_GSF_SAR:
            if (b >= 32) {
                return false;
            }
            v = op == O2N_GSF_SHL   ? a << b
                : op == O2N_GSF_SHR ? a >> b
                                    : (uint32_t)((int32_t)a >> b);
            break;
        case O2N_GSF_AND:
            v = a & b;
            break;
        case O2N_GSF_OR:
            v = a | b;
            break;
        default: /* O2N_GSF_XOR */
            v = a ^ b;
            break;
        }
        st[sp - 1] = v;
    }
    if (sp != 1) {
        return false;
    }
    *out = st[0];
    return true;
}

/* A program's shape: known steps, whole operands, banks in range, the stack
   never short or past its size, one word at the end. */
static bool gsf_shape(const uint8_t *code, uint32_t n)
{
    uint32_t sp = 0;
    for (uint32_t i = 0; i < n;) {
        uint8_t op = code[i++];
        uint32_t take, give;
        gsf_arity(op, &take, &give);
        if (!give || n - i < gsf_operand(op) || sp < take || sp - take + give > O2N_GSFOLD_STACK) {
            return false;
        }
        if (op == O2N_GSF_LOAD && code[i] >= O2N_GSFOLD_BANKS) {
            return false;
        }
        i += gsf_operand(op);
        sp = sp - take + give;
    }
    return sp == 1;
}

bool o2n_gsfold_valid(const O2nGsFold *e)
{
    const uint32_t known = O2N_GSFOLD_MASK | O2N_GSFOLD_LAYER | O2N_GSFOLD_RELATIVE;
    if ((e->flags & ~known) || !(e->flags & (O2N_GSFOLD_MASK | O2N_GSFOLD_LAYER)) ||
        (uint32_t)e->nmask + e->nlayer > O2N_GSFOLD_CODE ||
        !(e->flags & O2N_GSFOLD_MASK) != !e->nmask || !(e->flags & O2N_GSFOLD_LAYER) != !e->nlayer) {
        return false;
    }
    return (!e->nmask || gsf_shape(e->code, e->nmask)) &&
           (!e->nlayer || gsf_shape(e->code + e->nmask, e->nlayer));
}

const O2nGsFold *o2n_gsfold_find(const O2nGsFold *t, uint32_t n, uint64_t key)
{
    uint32_t lo = 0, hi = n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (t[mid].key < key) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo < n && t[lo].key == key ? &t[lo] : NULL;
}

int o2n_gsfold_copies(uint32_t mask, uint32_t layer, bool relative, uint32_t usable,
                      uint32_t layers, uint8_t vp[16], uint16_t layer_of[16])
{
    mask &= 0xFFFFu; /* 16 viewports */
    if (layers > 0x10000u) {
        layers = 0x10000u; /* the layer register holds 16 bits */
    }
    if (!relative && (mask & (mask - 1u))) {
        return O2N_GSF_KEEP_SHARED;
    }
    int n = 0;
    for (uint32_t m = mask; m; m &= m - 1u) {
        const uint32_t k = (uint32_t)__builtin_ctz(m);
        if (!(usable >> k & 1u)) {
            return O2N_GSF_KEEP_VIEWPORT;
        }
        /* layer first: layer + k must not wrap round. */
        if (layer >= layers || (relative && k >= layers - layer)) {
            return O2N_GSF_KEEP_LAYERS;
        }
        vp[n] = (uint8_t)k;
        layer_of[n] = (uint16_t)(layer + (relative ? k : 0u));
        n++;
    }
    return n;
}

bool o2n_gsfold_io_ok(uint8_t before_sv, uint8_t before_clip, uint8_t gs_sv, uint8_t gs_clip,
                      bool has_ps, uint8_t ps_sv, bool points)
{
    return !(before_sv & 7u) && !(before_clip & (uint8_t)~gs_clip) &&
           (!points || !(before_sv & 8u) || (gs_sv & 8u)) && (!has_ps || !(ps_sv & 7u));
}
