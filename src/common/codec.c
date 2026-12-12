#include "o2n/codec.h"

#include "o2n/util.h"

#ifdef __SWITCH__
#include <switch.h>
#endif

static inline uint32_t rd32(const uint8_t *p)
{
    uint32_t v;
    __builtin_memcpy(&v, p, 4);
    return v;
}

/* Exact copy using unaligned 64-bit loads/stores (o2n_memcpy falls back to
   byte-by-byte whenever src or dst is not 8-byte aligned). Safe when dst > src
   and dst - src >= 8 (non-overlapping 8-byte forward steps). */
static inline void lz4_copy(uint8_t *dst, const uint8_t *src, size_t n)
{
    while (n >= 8) {
        __builtin_memcpy(dst, src, 8);
        dst += 8;
        src += 8;
        n -= 8;
    }
    if (n >= 4) {
        __builtin_memcpy(dst, src, 4);
        dst += 4;
        src += 4;
        n -= 4;
    }
    if (n >= 2) {
        __builtin_memcpy(dst, src, 2);
        dst += 2;
        src += 2;
        n -= 2;
    }
    if (n) {
        *dst = *src;
    }
}

/* Copies in 8-byte chunks until dst >= dend (up to 7 bytes past dend); caller
   guarantees at least 8 bytes of slack in both buffers. */
static inline void lz4_wild_copy8(uint8_t *dst, const uint8_t *src, const uint8_t *dend)
{
    do {
        __builtin_memcpy(dst, src, 8);
        dst += 8;
        src += 8;
    } while (dst < dend);
}

/* Fills n bytes with an 8-byte repeating pattern v, without over-writing dst + n. */
static inline void lz4_fill8(uint8_t *dst, uint64_t v, size_t n)
{
    while (n >= 8) {
        __builtin_memcpy(dst, &v, 8);
        dst += 8;
        n -= 8;
    }
    const uint8_t *p = (const uint8_t *)&v;
    for (size_t i = 0; i < n; i++) {
        dst[i] = p[i];
    }
}

long o2n_lz4_decompress(const uint8_t *src, size_t srclen, uint8_t *dst, size_t dstcap)
{
    const uint8_t *ip = src;
    const uint8_t *iend = src + srclen;
    uint8_t *op = dst;
    uint8_t *oend = dst + dstcap;

    while (ip < iend) {
        unsigned token = *ip++;
        size_t lit = token >> 4;
        if (lit == 15) {
            unsigned b;
            do {
                if (ip >= iend) {
                    return -1;
                }
                b = *ip++;
                lit += b;
            } while (b == 255);
        }
        if (lit > (size_t)(iend - ip) || lit > (size_t)(oend - op)) {
            return -1;
        }
        if (lit) {
            if (lit + 8 <= (size_t)(iend - ip) && lit + 8 <= (size_t)(oend - op)) {
                lz4_wild_copy8(op, ip, op + lit);
            } else {
                lz4_copy(op, ip, lit);
            }
            op += lit;
            ip += lit;
        }
        if (ip >= iend) {
            break; /* the last sequence has literals only */
        }
        if (iend - ip < 2) {
            return -1;
        }
        size_t off = (size_t)ip[0] | ((size_t)ip[1] << 8);
        ip += 2;
        if (off == 0 || off > (size_t)(op - dst)) {
            return -1;
        }
        size_t mlen = token & 15;
        if (mlen == 15) {
            unsigned b;
            do {
                if (ip >= iend) {
                    return -1;
                }
                b = *ip++;
                mlen += b;
            } while (b == 255);
        }
        mlen += 4;
        if (mlen > (size_t)(oend - op)) {
            return -1;
        }
        const uint8_t *m = op - off;
        if (off >= 8) {
            if (mlen + 8 <= (size_t)(oend - op)) {
                lz4_wild_copy8(op, m, op + mlen);
            } else {
                lz4_copy(op, m, mlen);
            }
        } else if (off == 1) {
            uint64_t v = (uint64_t)m[0] * 0x0101010101010101ULL;
            if (mlen + 8 <= (size_t)(oend - op)) {
                uint8_t *d = op, *dend = op + mlen;
                do {
                    __builtin_memcpy(d, &v, 8);
                    d += 8;
                } while (d < dend);
            } else {
                lz4_fill8(op, v, mlen);
            }
        } else if (off == 4) {
            uint32_t w;
            __builtin_memcpy(&w, m, 4);
            uint32_t pat[2] = {w, w};
            uint64_t v;
            __builtin_memcpy(&v, pat, 8);
            lz4_fill8(op, v, mlen);
        } else if (off == 2) {
            uint8_t pat[8] = {m[0], m[1], m[0], m[1], m[0], m[1], m[0], m[1]};
            uint64_t v;
            __builtin_memcpy(&v, pat, 8);
            lz4_fill8(op, v, mlen);
        } else {
            for (size_t i = 0; i < mlen; i++) {
                op[i] = m[i];
            }
        }
        op += mlen;
    }
    return (long)(op - dst);
}

/* A length's extra bytes after a nibble of 15. */
static uint8_t *put_len(uint8_t *op, size_t len)
{
    for (; len >= 255; len -= 255) {
        *op++ = 255;
    }
    *op++ = (uint8_t)len;
    return op;
}

#define LZ4C_HASH_BITS 12

static inline uint32_t lz4_hash(uint32_t v)
{
    return (v * 2654435761u) >> (32 - LZ4C_HASH_BITS);
}

long o2n_lz4_compress(const uint8_t *src, size_t n, uint8_t *dst, size_t cap)
{
    if (n > 65536) {
        return -1;
    }
    /* Zero-initialized 16-bit offsets (8 KiB, fits in L1D); scanning from
       ip = 1 ensures r < ip always (an untouched slot holds 0, which either
       mismatches rd32(src) or is a genuine match at offset 0). */
    uint16_t tab[1u << LZ4C_HASH_BITS];
    __builtin_memset(tab, 0, sizeof(tab));
    uint8_t *op = dst, *oend = dst + cap;
    size_t anchor = 0;
    /* A match starts at least 12 bytes before the end and ends at least 5
       before it (the format's last literals). */
    if (n >= 13) {
        size_t limit = n - 12, mlimit = n - 5;
        size_t ip = 1;
        uint32_t forwardV = rd32(src + ip);
        uint32_t forwardH = lz4_hash(forwardV);
        for (;;) {
            size_t forwardIp = ip;
            uint32_t step = 1;
            uint32_t searchMatchNb = 1u << 6;
            size_t r;
            uint32_t v;
            do {
                uint32_t h = forwardH;
                v = forwardV;
                ip = forwardIp;
                forwardIp += step;
                step = searchMatchNb++ >> 6;
                if (forwardIp > limit) {
                    goto last_literals;
                }
                r = tab[h];
                forwardV = rd32(src + forwardIp);
                forwardH = lz4_hash(forwardV);
                tab[h] = (uint16_t)ip;
            } while (rd32(src + r) != v);

            while (ip > anchor && r > 0 && src[ip - 1] == src[r - 1]) {
                ip--;
                r--;
            }
            size_t len = 4;
            while (ip + len + 8 <= mlimit) {
                uint64_t a, b;
                __builtin_memcpy(&a, src + ip + len, 8);
                __builtin_memcpy(&b, src + r + len, 8);
                if (a != b) {
                    len += (size_t)__builtin_ctzll(a ^ b) / 8; /* little-endian */
                    break;
                }
                len += 8;
            }
            while (ip + len < mlimit && src[ip + len] == src[r + len]) {
                len++;
            }
            size_t lit = ip - anchor;
            size_t ml = len - 4;
            size_t need = 3 + lit;
            if (lit >= 15) {
                need += (lit - 15) / 255 + 1;
            }
            if (ml >= 15) {
                need += (ml - 15) / 255 + 1;
            }
            if ((size_t)(oend - op) < need) {
                return -1;
            }
            uint8_t *token = op++;
            if (lit >= 15) {
                *token = 15 << 4;
                op = put_len(op, lit - 15);
            } else {
                *token = (uint8_t)(lit << 4);
            }
            if (lit) {
                if (lit + 8 <= (size_t)(oend - op) && anchor + lit + 8 <= n) {
                    lz4_wild_copy8(op, src + anchor, op + lit);
                } else {
                    lz4_copy(op, src + anchor, lit);
                }
                op += lit;
            }
            size_t off = ip - r;
            *op++ = (uint8_t)off;
            *op++ = (uint8_t)(off >> 8);
            if (ml >= 15) {
                *token |= 15;
                op = put_len(op, ml - 15);
            } else {
                *token |= (uint8_t)ml;
            }
            ip += len;
            anchor = ip;
            if (ip >= limit) {
                break;
            }
            tab[lz4_hash(rd32(src + ip - 2))] = (uint16_t)(ip - 2);
            forwardV = rd32(src + ip);
            forwardH = lz4_hash(forwardV);
        }
    }
last_literals:;
    size_t lit = n - anchor;
    size_t need = 1 + lit + (lit >= 15 ? (lit - 15) / 255 + 1 : 0);
    if ((size_t)(oend - op) < need) {
        return -1;
    }
    if (lit >= 15) {
        *op++ = 15 << 4;
        op = put_len(op, lit - 15);
    } else {
        *op++ = (uint8_t)(lit << 4);
    }
    if (lit) {
        lz4_copy(op, src + anchor, lit);
        op += lit;
    }
    return (long)(op - dst);
}

/* --- SHA-256 (FIPS 180-4) ------------------------------------------------ */

#ifdef __SWITCH__
/* libnx's context uses the A57's SHA-256 instructions: several times the
   speed of the portable code below, which hashed every new shader program
   (nvn.c shader_key) for seconds at a game's start. */
_Static_assert(sizeof(Sha256Context) <= sizeof(((O2nSha256 *)0)->room), "SHA-256 context room");

void o2n_sha256_init(O2nSha256 *c)
{
    sha256ContextCreate((Sha256Context *)c->room);
}

void o2n_sha256_update(O2nSha256 *c, const void *data, size_t len)
{
    sha256ContextUpdate((Sha256Context *)c->room, data, len);
}

void o2n_sha256_final(O2nSha256 *c, uint8_t out[32])
{
    sha256ContextGetHash((Sha256Context *)c->room, out);
}
#else

static const uint32_t k_sha_k[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4,
    0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe,
    0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f,
    0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
    0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc,
    0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
    0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116,
    0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
    0xc67178f2,
};

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha_block(O2nSha256 *c, const uint8_t *p)
{
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
               ((uint32_t)p[i * 4 + 2] << 8) | p[i * 4 + 3];
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3];
    uint32_t e = c->h[4], f = c->h[5], g = c->h[6], h = c->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t s1 = ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + s1 + ch + k_sha_k[i] + w[i];
        uint32_t s0 = ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22);
        uint32_t mj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t t2 = s0 + mj;
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = cc;
        cc = b;
        b = a;
        a = t1 + t2;
    }
    c->h[0] += a;
    c->h[1] += b;
    c->h[2] += cc;
    c->h[3] += d;
    c->h[4] += e;
    c->h[5] += f;
    c->h[6] += g;
    c->h[7] += h;
}

void o2n_sha256_init(O2nSha256 *c)
{
    static const uint32_t iv[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                   0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    o2n_memcpy(c->h, iv, sizeof(iv));
    c->total = 0;
    c->fill = 0;
}

void o2n_sha256_update(O2nSha256 *c, const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    c->total += len;
    if (c->fill) {
        size_t take = 64 - c->fill < len ? 64 - c->fill : len;
        o2n_memcpy(c->buf + c->fill, p, take);
        c->fill += take;
        p += take;
        len -= take;
        if (c->fill == 64) {
            sha_block(c, c->buf);
            c->fill = 0;
        }
    }
    while (len >= 64) {
        sha_block(c, p);
        p += 64;
        len -= 64;
    }
    if (len) {
        o2n_memcpy(c->buf, p, len);
        c->fill = len;
    }
}

void o2n_sha256_final(O2nSha256 *c, uint8_t out[32])
{
    uint64_t bits = c->total * 8;
    uint8_t pad = 0x80;
    o2n_sha256_update(c, &pad, 1);
    uint8_t zero = 0;
    while (c->fill != 56) {
        o2n_sha256_update(c, &zero, 1);
    }
    uint8_t len[8];
    for (int i = 0; i < 8; i++) {
        len[i] = (uint8_t)(bits >> (56 - 8 * i));
    }
    o2n_sha256_update(c, len, 8);
    for (int i = 0; i < 8; i++) {
        out[i * 4] = (uint8_t)(c->h[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(c->h[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(c->h[i] >> 8);
        out[i * 4 + 3] = (uint8_t)c->h[i];
    }
}

#endif

void o2n_sha256(const void *data, size_t len, uint8_t out[32])
{
#ifdef __SWITCH__
    sha256CalculateHash(out, data, len);
#else
    O2nSha256 c;
    o2n_sha256_init(&c);
    o2n_sha256_update(&c, data, len);
    o2n_sha256_final(&c, out);
#endif
}
