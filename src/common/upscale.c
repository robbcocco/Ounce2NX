#include "o2n/upscale.h"

#include <string.h>

static const char *const k_name[O2N_UP_COUNT] = {"", "sharp", "fsr1"};
static const char *const k_label[O2N_UP_COUNT] = {"None", "Bilinear + sharpening", "FSR 1"};

const char *o2n_up_name(uint32_t mode)
{
    return mode < O2N_UP_COUNT ? k_name[mode] : "";
}

const char *o2n_up_label(uint32_t mode)
{
    return mode < O2N_UP_COUNT ? k_label[mode] : k_label[0];
}

const char *o2n_up_passes(uint32_t mode, bool fxaa)
{
    static const char *const k_fxaa[O2N_UP_COUNT] = {"FXAA + Bilinear",
                                                      "FXAA + Bilinear + sharpening", "FXAA + FSR 1"};
    if (!fxaa) {
        return o2n_up_label(mode);
    }
    return mode < O2N_UP_COUNT ? k_fxaa[mode] : k_fxaa[0];
}

uint32_t o2n_up_from_name(const char *name)
{
    for (uint32_t m = 1; name && m < O2N_UP_COUNT; m++) {
        if (strcmp(name, k_name[m]) == 0) {
            return m;
        }
    }
    return O2N_UP_NONE;
}

void o2n_up_uniforms(O2nUpUniforms *u, O2nUpRect src, uint32_t tex_w, uint32_t tex_h,
                     O2nUpRect dst, uint32_t target_h, bool flip_frag, float strength)
{
    memset(u, 0, sizeof(*u));
    /* The row in memory: gl_FragCoord.y, or target_h - gl_FragCoord.y when
       it counts from the last row; then relative to dst. */
    u->frag[0] = -(float)dst.x;
    u->frag[1] = flip_frag ? -1.0f : 1.0f;
    u->frag[2] = flip_frag ? (float)target_h - (float)dst.y : -(float)dst.y;
    u->map[0] = dst.w ? (float)src.w / (float)dst.w : 1.0f;
    u->map[1] = dst.h ? (float)src.h / (float)dst.h : 1.0f;
    u->map[2] = (float)src.x;
    u->map[3] = (float)src.y;
    u->lim[0] = (float)src.x + 0.5f;
    u->lim[1] = (float)src.y + 0.5f;
    u->lim[2] = (float)(src.x + src.w) - 0.5f;
    u->lim[3] = (float)(src.y + src.h) - 0.5f;
    u->misc[0] = tex_w ? 1.0f / (float)tex_w : 0.0f;
    u->misc[1] = tex_h ? 1.0f / (float)tex_h : 0.0f;
    u->misc[2] = strength;
    u->box[0] = (int32_t)src.x;
    u->box[1] = (int32_t)src.y;
    u->box[2] = (int32_t)(src.x + (src.w ? src.w : 1u)) - 1;
    u->box[3] = (int32_t)(src.y + (src.h ? src.h : 1u)) - 1;
}

O2nUpRect o2n_up_window_rect(O2nUpRect dst, uint32_t target_h, bool flip_window)
{
    if (flip_window) {
        dst.y = dst.y + dst.h <= target_h ? target_h - dst.y - dst.h : 0;
    }
    return dst;
}

#define RED 0xFF0000FFu
#define GREEN 0xFF00FF00u
#define BLUE 0xFFFF0000u
#define WHITE 0xFFFFFFFFu
#define MAGENTA 0xFFFF00FFu

/* The quadrant colours: first row left, right; second row left, right. */
static const uint32_t k_quad[4] = {RED, GREEN, BLUE, WHITE};

void o2n_up_test_source(uint32_t *texels)
{
    const uint32_t c0 = O2N_UP_TEST_CROP_X, r0 = O2N_UP_TEST_CROP_Y, n = O2N_UP_TEST_CROP;
    for (uint32_t y = 0; y < O2N_UP_TEST_SRC; y++) {
        for (uint32_t x = 0; x < O2N_UP_TEST_SRC; x++) {
            bool in = x >= c0 && x < c0 + n && y >= r0 && y < r0 + n;
            uint32_t q = (x >= c0 + n / 2 ? 1u : 0u) + (y >= r0 + n / 2 ? 2u : 0u);
            texels[y * O2N_UP_TEST_SRC + x] = in ? k_quad[q] : MAGENTA;
        }
    }
}

static bool near(uint32_t a, uint32_t b)
{
    for (uint32_t s = 0; s < 32; s += 8) {
        int d = (int)((a >> s) & 0xFFu) - (int)((b >> s) & 0xFFu);
        if (d < -(int)O2N_UP_TEST_TOL || d > (int)O2N_UP_TEST_TOL) {
            return false;
        }
    }
    return true;
}

uint32_t o2n_up_test_check(const uint32_t *texels, uint32_t *first)
{
    const uint32_t n = O2N_UP_TEST_RECT, edge = n / 3; /* the corners' 4x4 blocks */
    uint32_t bad = 0;
    *first = 0;
    for (uint32_t y = 0; y < O2N_UP_TEST_DST; y++) {
        for (uint32_t x = 0; x < O2N_UP_TEST_DST; x++) {
            uint32_t v = texels[y * O2N_UP_TEST_DST + x];
            bool ok;
            if (x >= n || y >= n) {
                ok = v == O2N_UP_TEST_MARKER; /* outside: untouched */
            } else if ((x < edge || x >= n - edge) && (y < edge || y >= n - edge)) {
                ok = near(v, k_quad[(x >= n - edge ? 1u : 0u) + (y >= n - edge ? 2u : 0u)]);
            } else {
                ok = v != O2N_UP_TEST_MARKER; /* written */
            }
            if (!ok && !bad++) {
                *first = y * O2N_UP_TEST_DST + x;
            }
        }
    }
    return bad;
}

/* --- the float check ------------------------------------------------------------ */

uint16_t o2n_up_half(float f)
{
    uint32_t b;
    memcpy(&b, &f, 4);
    uint32_t sign = (b >> 16) & 0x8000u;
    int32_t e = (int32_t)((b >> 23) & 0xFFu) - 127 + 15;
    uint32_t m = b & 0x7FFFFFu;
    if (((b >> 23) & 0xFFu) == 0xFFu) {
        return (uint16_t)(sign | 0x7C00u | (m ? 0x200u : 0u)); /* inf, NaN */
    }
    if (e >= 31) {
        return (uint16_t)(sign | 0x7C00u);
    }
    if (e <= 0) {
        if (e < -10) {
            return (uint16_t)sign;
        }
        m |= 0x800000u; /* subnormal: the implicit 1 joins the fraction */
        uint32_t shift = (uint32_t)(14 - e);
        uint32_t h = m >> shift, rest = m & ((1u << shift) - 1u), half = 1u << (shift - 1u);
        h += rest > half || (rest == half && (h & 1u));
        return (uint16_t)(sign | h);
    }
    uint32_t h = (uint32_t)e << 10 | m >> 13, rest = m & 0x1FFFu;
    h += rest > 0x1000u || (rest == 0x1000u && (h & 1u)); /* a carry raises the exponent */
    return (uint16_t)(sign | h);
}

float o2n_up_float(uint16_t h)
{
    uint32_t sign = (uint32_t)(h & 0x8000u) << 16, e = (h >> 10) & 0x1Fu, m = h & 0x3FFu, b;
    if (e == 0x1F) {
        b = sign | 0x7F800000u | m << 13;
    } else if (e) {
        b = sign | (e - 15u + 127u) << 23 | m << 13;
    } else if (m) {
        /* subnormal: normalise */
        e = 127u - 15u + 1u;
        while (!(m & 0x400u)) {
            m <<= 1;
            e--;
        }
        b = sign | e << 23 | (m & 0x3FFu) << 13;
    } else {
        b = sign;
    }
    float f;
    memcpy(&f, &b, 4);
    return f;
}

/* Linear light: each quadrant has a channel above 1 and an alpha of its
   own; the border is brighter still. */
static const float k_hdr_quad[4][4] = {
    {4.0f, 0.25f, 0.0f, 1.0f},  /* first row's left */
    {0.0f, 2.0f, 0.5f, 0.5f},   /* first row's right */
    {0.5f, 0.0f, 6.0f, 0.25f},  /* last row's left */
    {1.5f, 1.5f, 1.5f, 0.75f},  /* last row's right */
};
static const float k_hdr_border[4] = {8.0f, 0.0f, 8.0f, 1.0f};

void o2n_up_hdr_source(uint16_t *texels)
{
    const uint32_t c0 = O2N_UP_TEST_CROP_X, r0 = O2N_UP_TEST_CROP_Y, n = O2N_UP_TEST_CROP;
    for (uint32_t y = 0; y < O2N_UP_TEST_SRC; y++) {
        for (uint32_t x = 0; x < O2N_UP_TEST_SRC; x++) {
            bool in = x >= c0 && x < c0 + n && y >= r0 && y < r0 + n;
            uint32_t q = (x >= c0 + n / 2 ? 1u : 0u) + (y >= r0 + n / 2 ? 2u : 0u);
            const float *v = in ? k_hdr_quad[q] : k_hdr_border;
            for (uint32_t c = 0; c < 4; c++) {
                texels[(y * O2N_UP_TEST_SRC + x) * 4u + c] = o2n_up_half(v[c]);
            }
        }
    }
}

uint32_t o2n_up_hdr_check(const uint16_t *texels, uint32_t *first)
{
    const uint32_t n = O2N_UP_TEST_RECT, edge = n / 3;
    uint32_t bad = 0;
    *first = 0;
    for (uint32_t y = 0; y < O2N_UP_TEST_DST; y++) {
        for (uint32_t x = 0; x < O2N_UP_TEST_DST; x++) {
            const uint16_t *t = &texels[(y * O2N_UP_TEST_DST + x) * 4u];
            bool ok = true;
            if (x >= n || y >= n) {
                for (uint32_t c = 0; c < 4; c++) {
                    ok = ok && t[c] == O2N_UP_HDR_MARKER; /* outside: untouched */
                }
            } else if ((x < edge || x >= n - edge) && (y < edge || y >= n - edge)) {
                const float *v = k_hdr_quad[(x >= n - edge ? 1u : 0u) + (y >= n - edge ? 2u : 0u)];
                for (uint32_t c = 0; c < 4; c++) {
                    float g = o2n_up_float(t[c]), d = g - v[c];
                    /* half precision, and the tone map's round trip */
                    ok = ok && g == g && d <= v[c] * 0.03f + 0.01f && -d <= v[c] * 0.03f + 0.01f;
                }
            } else {
                for (uint32_t c = 0; c < 3; c++) {
                    float g = o2n_up_float(t[c]);
                    ok = ok && g == g && g >= 0.0f && g <= 8.5f; /* written, no NaN */
                }
            }
            if (!ok && !bad++) {
                *first = y * O2N_UP_TEST_DST + x;
            }
        }
    }
    return bad;
}

/* --- the FXAA check -------------------------------------------------------------- */

/* Light above an edge that drops a row every three columns, dark below. */
static bool fxaa_light(int x, int y)
{
    return 3 * y < x + 12;
}

static const float k_fxaa_light[4] = {0.9f, 0.8f, 0.7f, 1.0f};
static const float k_fxaa_dark[4] = {0.1f, 0.15f, 0.2f, 1.0f};
/* Linear light, a channel above 1, alpha differing too. */
static const float k_fxaa_hdr_light[4] = {6.0f, 4.0f, 2.0f, 0.5f};
static const float k_fxaa_hdr_dark[4] = {0.05f, 0.1f, 0.2f, 1.0f};

static uint32_t fxaa_byte(float v)
{
    return (uint32_t)(v * 255.0f + 0.5f);
}

void o2n_up_fxaa_source(uint32_t *texels)
{
    const int n = (int)O2N_UP_FXAA_N;
    for (int y = 0; y < n; y++) {
        for (int x = 0; x < n; x++) {
            const float *v = fxaa_light(x, y) ? k_fxaa_light : k_fxaa_dark;
            texels[y * n + x] = fxaa_byte(v[3]) << 24 | fxaa_byte(v[2]) << 16 |
                                fxaa_byte(v[1]) << 8 | fxaa_byte(v[0]);
        }
    }
}

void o2n_up_fxaa_hdr_source(uint16_t *texels)
{
    const int n = (int)O2N_UP_FXAA_N;
    for (int y = 0; y < n; y++) {
        for (int x = 0; x < n; x++) {
            const float *v = fxaa_light(x, y) ? k_fxaa_hdr_light : k_fxaa_hdr_dark;
            for (int c = 0; c < 4; c++) {
                texels[(y * n + x) * 4 + c] = o2n_up_half(v[c]);
            }
        }
    }
}

/* The checks on the texels read back, 4 values each (0..1 for RGBA8,
   linear light for float), written[i] false where the marker stayed:
   light and dark the pattern's colours (light's red the larger); a value
   may be off by rel of it plus abs; a blended red is more than gap away
   from both. */
static uint32_t fxaa_check(const float *v, const bool *written, const float *light,
                           const float *dark, float rel, float abs_tol, float gap,
                           uint32_t *blended, uint32_t *first)
{
    const int n = (int)O2N_UP_FXAA_N;
    uint32_t bad = 0, mixed = 0;
    *first = 0;
    for (int y = 0; y < n; y++) {
        for (int x = 0; x < n; x++) {
            const float *t = &v[(y * n + x) * 4];
            bool own = fxaa_light(x, y), flat = true, near_light = own, near_dark = !own;
            /* The source's 5x5 neighbourhood and its 3x3 one, inside the
               texture (the pass reads clamped to it). */
            for (int dy = -2; dy <= 2; dy++) {
                for (int dx = -2; dx <= 2; dx++) {
                    int nx = x + dx < 0 ? 0 : x + dx >= n ? n - 1 : x + dx;
                    int ny = y + dy < 0 ? 0 : y + dy >= n ? n - 1 : y + dy;
                    bool l = fxaa_light(nx, ny);
                    flat = flat && l == own;
                    if (dx >= -1 && dx <= 1 && dy >= -1 && dy <= 1) {
                        near_light = near_light || l;
                        near_dark = near_dark || !l;
                    }
                }
            }
            const float *want = own ? light : dark;
            bool ok = written[y * n + x];
            for (int c = 0; c < 4 && ok; c++) {
                /* The range of the colours in the 3x3 neighbourhood; a
                   flat texel's own colour. */
                float g = t[c], lo = want[c], hi = want[c];
                if (near_light && !flat) {
                    lo = light[c] < lo ? light[c] : lo;
                    hi = light[c] > hi ? light[c] : hi;
                }
                if (near_dark && !flat) {
                    lo = dark[c] < lo ? dark[c] : lo;
                    hi = dark[c] > hi ? dark[c] : hi;
                }
                ok = g == g && g >= lo - lo * rel - abs_tol && g <= hi + hi * rel + abs_tol;
            }
            if (ok && t[0] > dark[0] + gap && t[0] < light[0] - gap) {
                mixed++;
            }
            if (!ok && !bad++) {
                *first = (uint32_t)(y * n + x);
            }
        }
    }
    *blended = mixed;
    return bad;
}

/* The values read back, for fxaa_check: one check at a time, on the NVN
   service thread or the host tests. */
static float g_fxaa_v[O2N_UP_FXAA_N * O2N_UP_FXAA_N * 4u];
static bool g_fxaa_written[O2N_UP_FXAA_N * O2N_UP_FXAA_N];

uint32_t o2n_up_fxaa_check(const uint32_t *texels, uint32_t *blended, uint32_t *first)
{
    for (uint32_t i = 0; i < O2N_UP_FXAA_N * O2N_UP_FXAA_N; i++) {
        g_fxaa_written[i] = texels[i] != O2N_UP_TEST_MARKER;
        for (uint32_t c = 0; c < 4; c++) {
            g_fxaa_v[i * 4u + c] = (float)((texels[i] >> (8u * c)) & 0xFFu) / 255.0f;
        }
    }
    /* A byte either way; blended: more than 8 levels from both. */
    return fxaa_check(g_fxaa_v, g_fxaa_written, k_fxaa_light, k_fxaa_dark, 0.0f, 1.5f / 255.0f,
                      8.0f / 255.0f, blended, first);
}

uint32_t o2n_up_fxaa_hdr_check(const uint16_t *texels, uint32_t *blended, uint32_t *first)
{
    for (uint32_t i = 0; i < O2N_UP_FXAA_N * O2N_UP_FXAA_N; i++) {
        bool marker = true;
        for (uint32_t c = 0; c < 4; c++) {
            marker = marker && texels[i * 4u + c] == O2N_UP_HDR_MARKER;
            g_fxaa_v[i * 4u + c] = o2n_up_float(texels[i * 4u + c]);
        }
        g_fxaa_written[i] = !marker;
    }
    /* Half precision and the tone map's round trip (flat texels come
       through unchanged); blended: 0.1 from both. */
    return fxaa_check(g_fxaa_v, g_fxaa_written, k_fxaa_hdr_light, k_fxaa_hdr_dark, 0.01f, 0.002f,
                      0.1f, blended, first);
}

/* --- FSR 1's edge check ---------------------------------------------------------- */

/* The edge pattern: stripes at two angles and an off-centre disc, one per
   channel, magenta outside the crop. */
static uint32_t edge_texel(uint32_t x, uint32_t y)
{
    const uint32_t c0 = O2N_UP_EDGE_CROP_XY, n = O2N_UP_EDGE_CROP;
    if (x < c0 || y < c0 || x >= c0 + n || y >= c0 + n) {
        return MAGENTA;
    }
    uint32_t cx = x - c0, cy = y - c0;
    int dx = (int)cx - 5, dy = (int)cy - 10;
    uint32_t r = (cx * 2u + cy * 3u) % 11u < 5u ? 230u : 30u;
    uint32_t g = dx * dx + dy * dy < 20 ? 220u : 20u;
    uint32_t b = (cx * 3u + 40u - cy * 2u) % 13u < 6u ? 200u : 40u;
    return 0xFF000000u | b << 16 | g << 8 | r;
}

void o2n_up_edge_source(uint32_t *texels)
{
    for (uint32_t y = 0; y < O2N_UP_EDGE_SRC; y++) {
        for (uint32_t x = 0; x < O2N_UP_EDGE_SRC; x++) {
            texels[y * O2N_UP_EDGE_SRC + x] = edge_texel(x, y);
        }
    }
}

/* The texel at x, y clamped to the crop, as 0..1 colour values. */
static void edge_fetch(int x, int y, double *c)
{
    const int lo = (int)O2N_UP_EDGE_CROP_XY, hi = lo + (int)O2N_UP_EDGE_CROP - 1;
    x = x < lo ? lo : x > hi ? hi : x;
    y = y < lo ? lo : y > hi ? hi : y;
    uint32_t v = edge_texel((uint32_t)x, (uint32_t)y);
    for (int i = 0; i < 3; i++) {
        c[i] = (double)((v >> (8 * i)) & 0xFFu) / 255.0;
    }
}

static double edge_luma2(const double *c)
{
    return c[2] * 0.5 + (c[0] * 0.5 + c[1]);
}

static double edge_clamp01(double v)
{
    return v < 0.0 ? 0.0 : v > 1.0 ? 1.0 : v;
}

static double edge_abs(double v)
{
    return v < 0.0 ? -v : v;
}

static double edge_max(double a, double b)
{
    return a > b ? a : b;
}

/* 1 / sqrt(v) for v > 0 (no libm in the runtime): Newton steps from a
   start with v * r * r in (1/4, 1], where they converge. */
static double edge_rsqrt(double v)
{
    double r = 1.0;
    while (v * r * r > 1.0) {
        r *= 0.5;
    }
    while (v * r * r <= 0.25) {
        r *= 2.0;
    }
    for (int i = 0; i < 10; i++) {
        r = r * (1.5 - 0.5 * v * r * r);
    }
    return r;
}

/* As the shader's easu_set: one of the four nearest texels (c, with a
   above, b left, d right, e below), weighted w. */
static void edge_set(double *dir, double *len, double w, double la, double lb, double lc,
                     double ld, double le)
{
    double dirx = ld - lb, diry = le - la;
    double lenx = edge_max(edge_abs(ld - lc), edge_abs(lc - lb));
    double leny = edge_max(edge_abs(le - lc), edge_abs(lc - la));
    lenx = edge_clamp01(edge_abs(dirx) / edge_max(lenx, 1.0 / 65536.0));
    leny = edge_clamp01(edge_abs(diry) / edge_max(leny, 1.0 / 65536.0));
    dir[0] += dirx * w;
    dir[1] += diry * w;
    *len += (lenx * lenx + leny * leny) * w;
}

/* EASU at the output pixel x, y of the crop upscaled 2x, in one pass as
   AMD writes it (the runtime's shaders run the analysis as a pass of its
   own). */
static void edge_easu(uint32_t x, uint32_t y, double *out)
{
    double px = (x + 0.5) * 0.5 + O2N_UP_EDGE_CROP_XY - 0.5;
    double py = (y + 0.5) * 0.5 + O2N_UP_EDGE_CROP_XY - 0.5;
    int ix = (int)px, iy = (int)py; /* positive: floor */
    px -= ix;
    py -= iy;
    /*    b c
     *  e f g h
     *  i j k l
     *    n o    */
    static const int k_tap[12][2] = {{0, -1}, {1, -1}, {-1, 0}, {0, 0}, {1, 0}, {2, 0},
                                     {-1, 1}, {0, 1},  {1, 1},  {2, 1}, {0, 2}, {1, 2}};
    enum { B, C, E, F, G, H, I, J, K, L, N, O };
    double t[12][3], lu[12];
    for (int i = 0; i < 12; i++) {
        edge_fetch(ix + k_tap[i][0], iy + k_tap[i][1], t[i]);
        lu[i] = edge_luma2(t[i]);
    }
    double dir[2] = {0.0, 0.0}, len = 0.0;
    edge_set(dir, &len, (1.0 - px) * (1.0 - py), lu[B], lu[E], lu[F], lu[G], lu[J]);
    edge_set(dir, &len, px * (1.0 - py), lu[C], lu[F], lu[G], lu[H], lu[K]);
    edge_set(dir, &len, (1.0 - px) * py, lu[F], lu[I], lu[J], lu[K], lu[N]);
    edge_set(dir, &len, px * py, lu[G], lu[J], lu[K], lu[L], lu[O]);
    double dirr = dir[0] * dir[0] + dir[1] * dir[1];
    bool zro = dirr < 1.0 / 32768.0;
    dirr = zro ? 1.0 : edge_rsqrt(dirr);
    dir[0] = (zro ? 1.0 : dir[0]) * dirr;
    dir[1] *= dirr;
    len *= 0.5;
    len *= len;
    double stretch = (dir[0] * dir[0] + dir[1] * dir[1]) /
                     edge_max(edge_abs(dir[0]), edge_abs(dir[1]));
    double l2x = 1.0 + (stretch - 1.0) * len, l2y = 1.0 - 0.5 * len;
    double lob = 0.5 + ((1.0 / 4.0 - 0.04) - 0.5) * len, clp = 1.0 / lob;
    double acc[3] = {0.0, 0.0, 0.0}, accw = 0.0;
    for (int i = 0; i < 12; i++) {
        double ox = k_tap[i][0] - px, oy = k_tap[i][1] - py;
        double vx = (ox * dir[0] + oy * dir[1]) * l2x, vy = (ox * -dir[1] + oy * dir[0]) * l2y;
        double d2 = vx * vx + vy * vy;
        d2 = d2 < clp ? d2 : clp;
        double wb = 0.4 * d2 - 1.0, wa = lob * d2 - 1.0;
        double w = (1.5625 * wb * wb - 0.5625) * (wa * wa);
        for (int c = 0; c < 3; c++) {
            acc[c] += t[i][c] * w;
        }
        accw += w;
    }
    /* No ringing: within the four nearest texels. */
    static const int k_near[4] = {F, G, J, K};
    for (int c = 0; c < 3; c++) {
        double lo = t[F][c], hi = t[F][c];
        for (int q = 1; q < 4; q++) {
            double v = t[k_near[q]][c];
            lo = v < lo ? v : lo;
            hi = v > hi ? v : hi;
        }
        double v = acc[c] / edge_max(accw, 1.0 / 65536.0);
        out[c] = v < lo ? lo : v > hi ? hi : v;
    }
}

void o2n_up_edge_expect(uint32_t *texels)
{
    for (uint32_t y = 0; y < O2N_UP_EDGE_DST; y++) {
        for (uint32_t x = 0; x < O2N_UP_EDGE_DST; x++) {
            double c[3];
            edge_easu(x, y, c);
            uint32_t v = 0xFF000000u;
            for (int i = 0; i < 3; i++) {
                v |= (uint32_t)(c[i] * 255.0 + 0.5) << (8 * i);
            }
            texels[y * O2N_UP_EDGE_DST + x] = v;
        }
    }
}

uint32_t o2n_up_edge_check(const uint32_t *texels, uint32_t *worst)
{
    static uint32_t want[O2N_UP_EDGE_DST * O2N_UP_EDGE_DST];
    o2n_up_edge_expect(want);
    uint32_t off = 0;
    *worst = 0;
    for (uint32_t i = 0; i < O2N_UP_EDGE_DST * O2N_UP_EDGE_DST; i++) {
        for (uint32_t s = 0; s < 24; s += 8) {
            int d = (int)((texels[i] >> s) & 0xFFu) - (int)((want[i] >> s) & 0xFFu);
            uint32_t a = (uint32_t)(d < 0 ? -d : d);
            off += a > O2N_UP_EDGE_TOL;
            *worst = a > *worst ? a : *worst;
        }
    }
    return off;
}
