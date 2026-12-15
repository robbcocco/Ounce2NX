#include "o2n/peek.h"

#include <string.h>

#include "o2n/util.h"

static const char *skip_space(const char *s)
{
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    return s;
}

/* A 0x-prefixed hex number of at most `max_digits` digits. */
static bool parse_hex(const char **s, int max_digits, uint64_t *out)
{
    const char *p = *s;
    if (p[0] != '0' || (p[1] != 'x' && p[1] != 'X')) {
        return false;
    }
    p += 2;
    uint64_t v = 0;
    int digits = 0;
    for (;; p++, digits++) {
        int d;
        if (*p >= '0' && *p <= '9') {
            d = *p - '0';
        } else if (*p >= 'a' && *p <= 'f') {
            d = *p - 'a' + 10;
        } else if (*p >= 'A' && *p <= 'F') {
            d = *p - 'A' + 10;
        } else {
            break;
        }
        if (digits >= max_digits) {
            return false;
        }
        v = v << 4 | (uint64_t)d;
    }
    if (digits == 0) {
        return false;
    }
    *out = v;
    *s = p;
    return true;
}

/* "<module>+0x<offset> <register><steps>": fills module, offset, reg and
   the steps. Returns the rest of the line (just past the steps) or NULL;
   *expr is where the register starts. */
static const char *parse_head(const char *value, O2nPeek *out, const char **expr)
{
    memset(out, 0, sizeof(*out));
    const char *s = skip_space(value);
    size_t n = 0;
    while ((s[n] >= 'a' && s[n] <= 'z') || (s[n] >= 'A' && s[n] <= 'Z') ||
           (s[n] >= '0' && s[n] <= '9')) {
        n++;
    }
    if (n == 0 || n >= sizeof(out->module) || s[n] != '+') {
        return NULL;
    }
    memcpy(out->module, s, n);
    s += n + 1;
    uint64_t v;
    if (!parse_hex(&s, 8, &v) || (v & 3) || (*s != ' ' && *s != '\t')) {
        return NULL;
    }
    out->offset = (uint32_t)v;
    s = skip_space(s);
    *expr = s;
    if (s[0] == 's' && s[1] == 'p') {
        out->reg = O2N_PEEK_REG_SP;
        s += 2;
    } else if (s[0] == 'x' && s[1] >= '0' && s[1] <= '9') {
        unsigned reg = (unsigned)(s[1] - '0');
        s += 2;
        if (*s >= '0' && *s <= '9') {
            if (reg == 0) {
                return NULL; /* x0N */
            }
            reg = reg * 10 + (unsigned)(*s - '0');
            s++;
        }
        if (reg > 30) {
            return NULL;
        }
        out->reg = (uint8_t)reg;
    } else {
        return NULL;
    }
    while (*s == '>' || *s == '+' || *s == '-') {
        if (out->nsteps >= O2N_PEEK_STEPS) {
            return NULL;
        }
        O2nPeekStep *st = &out->step[out->nsteps];
        if (*s == '>') {
            st->load = true;
            s++;
        } else {
            bool neg = *s == '-';
            s++;
            if (!parse_hex(&s, 8, &v)) {
                return NULL;
            }
            st->add = neg ? -(int64_t)v : (int64_t)v;
        }
        out->nsteps++;
    }
    return s;
}

bool o2n_peek_parse(const char *value, O2nPeek *out)
{
    const char *expr = NULL;
    const char *s = parse_head(value, out, &expr);
    uint64_t v;
    if (!s || *s != ':') {
        memset(out, 0, sizeof(*out));
        return false;
    }
    s++;
    if (!parse_hex(&s, 6, &v) || v < 8 || v > O2N_PEEK_FILE_MAX || (v & 7)) {
        return false;
    }
    out->size = (uint32_t)v;
    if (*skip_space(s)) {
        return false;
    }
    size_t len = (size_t)(s - expr);
    if (len >= sizeof(out->text)) {
        return false;
    }
    o2n_snprintf(out->text, sizeof(out->text), "%s+0x%x %.*s", out->module, out->offset,
                 (int)len, expr);
    return true;
}

bool o2n_peek_parse_value(const char *value, O2nPeek *out)
{
    const char *expr = NULL;
    const char *s = parse_head(value, out, &expr);
    if (!s || *skip_space(s)) {
        memset(out, 0, sizeof(*out));
        return false;
    }
    size_t len = (size_t)(s - expr);
    if (len >= sizeof(out->text)) {
        memset(out, 0, sizeof(*out));
        return false;
    }
    o2n_snprintf(out->text, sizeof(out->text), "%.*s", (int)len, expr);
    return true;
}

bool o2n_peek_parse_cond(const char *value, O2nPeekCond *out)
{
    memset(out, 0, sizeof(*out));
    const char *expr = NULL;
    const char *s = parse_head(value, &out->at, &expr);
    uint64_t v;
    if (!s) {
        return false;
    }
    out->mask = ~0ull;
    if (*s == '&') {
        s++;
        if (!parse_hex(&s, 16, &out->mask)) {
            return false;
        }
    }
    if (*s != ' ' && *s != '\t') {
        return false;
    }
    s = skip_space(s);
    if (s[0] == '=' && s[1] == '=') {
        out->op = O2N_PEEK_OP_EQ;
        s += 2;
    } else if (s[0] == '!' && s[1] == '=') {
        out->op = O2N_PEEK_OP_NE;
        s += 2;
    } else if (s[0] == '>' && s[1] == '=') {
        out->op = O2N_PEEK_OP_GE;
        s += 2;
    } else if (s[0] == '<' && s[1] != '=') {
        out->op = O2N_PEEK_OP_LT;
        s += 1;
    } else {
        return false;
    }
    s = skip_space(s);
    if (!parse_hex(&s, 16, &v) || *skip_space(s)) {
        return false;
    }
    out->value = v;
    size_t len = (size_t)(s - expr);
    if (len >= sizeof(out->text)) {
        return false;
    }
    o2n_snprintf(out->text, sizeof(out->text), "%.*s", (int)len, expr);
    return true;
}

bool o2n_peek_cond_eval(const O2nPeekCond *c, uint64_t reg_value, O2nPeekRead read, void *ctx,
                        bool *result)
{
    uint64_t v = 0;
    uint32_t failed = 0;
    if (!o2n_peek_eval(&c->at, reg_value, read, ctx, &v, &failed)) {
        return false;
    }
    v &= c->mask;
    switch (c->op) {
    case O2N_PEEK_OP_EQ:
        *result = v == c->value;
        break;
    case O2N_PEEK_OP_NE:
        *result = v != c->value;
        break;
    case O2N_PEEK_OP_GE:
        *result = v >= c->value;
        break;
    default:
        *result = v < c->value;
        break;
    }
    return true;
}

bool o2n_peek_eval(const O2nPeek *p, uint64_t reg_value, O2nPeekRead read, void *ctx,
                   uint64_t *addr, uint32_t *failed_step)
{
    uint64_t v = reg_value;
    for (uint32_t i = 0; i < p->nsteps; i++) {
        if (p->step[i].load) {
            if (!read(ctx, v, &v)) {
                *addr = v;
                *failed_step = i;
                return false;
            }
        } else {
            v += (uint64_t)p->step[i].add;
        }
    }
    *addr = v;
    return true;
}
