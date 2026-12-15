// Replacement for the game's NDSR networks (agl_ndsr.pck, 24 compute shaders;
// shader_swap in patches/40-upscaling.ini): EASU, the edge-adaptive upscale
// of AMD FidelityFX FSR 1 (MIT, notice in src/runtime/shaders/LICENSE-FSR1.txt),
// in one pass.
// Same bindings and push constants as the networks (see 7963c69fa4f48840.glsl):
// texture 0 the scene, image 0 the picture, bank 24 data[0] the input
// rectangle and data[1] the output one (x, y and the last pixel's offset).
//
// For each output pixel: the twelve texels around its position, the edge
// direction and length of the four nearest (each from that texel and its
// four neighbours, all among the twelve), blended with the pixel's bilinear
// weights; then an approximated Lanczos 2 kernel stretched along the edge,
// clamped to the four nearest texels so nothing rings. The runtime's own
// FSR 1 (src/runtime/shaders/upeasa_fsh.glsl, upeasu_fsh.glsl) does the
// same math in two passes; here the analysis is made per pixel, as AMD's
// one-pass EASU does, since the networks' slot is one dispatch.
#version 450 core
#extension GL_EXT_shader_image_load_formatted : enable
#extension GL_ARB_compute_shader : enable

layout (binding = 1, std140) uniform _cp_c24
{
    precise vec4 data[4096];
} cp_c24;

layout (binding = 0) uniform sampler2D cp_t_tcb_8;
layout (binding = 0, rgba8) uniform image2D cp_i_tcb_4A_rgba8;
layout (local_size_x = 128, local_size_y = 1, local_size_z = 1) in;

// Texel p of the input rectangle, clamped to it.
vec3 texel(ivec2 p, ivec4 src)
{
    return texelFetch(cp_t_tcb_8, src.xy + clamp(p, ivec2(0), src.zw), 0).rgb;
}

float luma2(vec3 c)
{
    return c.b * 0.5 + (c.r * 0.5 + c.g);
}

// One texel's part of the direction and edge length, weighted by w: lc the
// texel, la above, lb left, ld right, le below.
void easu_set(inout vec2 dir, inout float len, float w, float la, float lb, float lc,
              float ld, float le)
{
    float dirx = ld - lb;
    float lenx = max(abs(ld - lc), abs(lc - lb));
    lenx = clamp(abs(dirx) / max(lenx, 1.0 / 65536.0), 0.0, 1.0);
    float diry = le - la;
    float leny = max(abs(le - lc), abs(lc - la));
    leny = clamp(abs(diry) / max(leny, 1.0 / 65536.0), 0.0, 1.0);
    dir += vec2(dirx, diry) * w;
    len += (lenx * lenx + leny * leny) * w;
}

// One tap of colour c whose offset (texels from the position), rotated
// along the edge and stretched, is v.
void easu_tap(inout vec3 acc, inout float accw, vec2 v, float lob, float clp, vec3 c)
{
    float d2 = min(dot(v, v), clp);
    // (25/16 * (2/5 * x^2 - 1)^2 - (25/16 - 1)) * (lob * x^2 - 1)^2, the
    // first factor expanded: 1/4 x^4 - 5/4 x^2 + 1.
    float wb = (0.25 * d2 - 1.25) * d2 + 1.0;
    float wa = lob * d2 - 1.0;
    float w = wb * (wa * wa);
    acc += c * w;
    accw += w;
}

// Output pixel o: its centre mapped into the input (texel centres at whole
// numbers), upscaled.
vec3 easu(ivec2 o, ivec4 src, vec2 scale)
{
    vec2 pp = (vec2(o) + 0.5) * scale - 0.5;
    vec2 fp = floor(pp);
    pp -= fp;
    ivec2 i = ivec2(fp);

    //    b c
    //  e f g h
    //  i j k l
    //    n o
    vec3 b = texel(i + ivec2(0, -1), src), c = texel(i + ivec2(1, -1), src);
    vec3 e = texel(i + ivec2(-1, 0), src), f = texel(i, src);
    vec3 g = texel(i + ivec2(1, 0), src), h = texel(i + ivec2(2, 0), src);
    vec3 ii = texel(i + ivec2(-1, 1), src), j = texel(i + ivec2(0, 1), src);
    vec3 k = texel(i + ivec2(1, 1), src), l = texel(i + ivec2(2, 1), src);
    vec3 n = texel(i + ivec2(0, 2), src), oo = texel(i + ivec2(1, 2), src);
    float lb = luma2(b), lc = luma2(c), le = luma2(e), lf = luma2(f);
    float lg = luma2(g), lh = luma2(h), li = luma2(ii), lj = luma2(j);
    float lk = luma2(k), ll = luma2(l), ln = luma2(n), lo = luma2(oo);

    // Direction and edge length of f, g, j and k, by the bilinear weights.
    vec2 dir = vec2(0.0);
    float len = 0.0;
    easu_set(dir, len, (1.0 - pp.x) * (1.0 - pp.y), lb, le, lf, lg, lj);
    easu_set(dir, len, pp.x * (1.0 - pp.y), lc, lf, lg, lh, lk);
    easu_set(dir, len, (1.0 - pp.x) * pp.y, lf, li, lj, lk, ln);
    easu_set(dir, len, pp.x * pp.y, lg, lj, lk, ll, lo);

    // Normalised direction (none: along x).
    float dirr = dot(dir, dir);
    bool zro = dirr < 1.0 / 32768.0;
    dirr = zro ? 1.0 : inversesqrt(dirr);
    dir.x = zro ? 1.0 : dir.x;
    dir *= dirr;
    // Edge length 0..2 to 0..1, shaped.
    len = len * 0.5;
    len *= len;
    // Kernel stretch: 1 along an axis to sqrt(2) on a diagonal.
    float stretch = dot(dir, dir) / max(abs(dir.x), abs(dir.y));
    vec2 len2 = vec2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);
    // The window: from sqrt(2) to slightly beyond 2 on edges.
    float lob = 0.5 + ((1.0 / 4.0 - 0.04) - 0.5) * len;
    float clp = 1.0 / lob;

    // A tap's offset is (its texel - the position); rotated by dir and
    // stretched by len2 it is linear in the texel, so the taps step from
    // the one at f: one texel right adds sx, one down adds sy.
    vec2 ax = dir * len2.x, ay = vec2(-dir.y, dir.x) * len2.y;
    vec2 sx = vec2(ax.x, ay.x), sy = vec2(ax.y, ay.y);
    vec2 v0 = -vec2(dot(pp, ax), dot(pp, ay)); // f's
    vec2 vu = v0 - sy, vd = v0 + sy, vd2 = vd + sy; // b's, j's, n's

    vec3 acc = vec3(0.0);
    float accw = 0.0;
    easu_tap(acc, accw, v0, lob, clp, f);
    easu_tap(acc, accw, v0 + sx, lob, clp, g);
    easu_tap(acc, accw, vd, lob, clp, j);
    easu_tap(acc, accw, vd + sx, lob, clp, k);
    easu_tap(acc, accw, vu, lob, clp, b);
    easu_tap(acc, accw, vu + sx, lob, clp, c);
    easu_tap(acc, accw, v0 - sx, lob, clp, e);
    easu_tap(acc, accw, v0 + 2.0 * sx, lob, clp, h);
    easu_tap(acc, accw, vd - sx, lob, clp, ii);
    easu_tap(acc, accw, vd + 2.0 * sx, lob, clp, l);
    easu_tap(acc, accw, vd2, lob, clp, n);
    easu_tap(acc, accw, vd2 + sx, lob, clp, oo);

    // Normalise, and no ringing: within the four nearest texels.
    vec3 mn4 = min(min(f, g), min(j, k));
    vec3 mx4 = max(max(f, g), max(j, k));
    return min(mx4, max(mn4, acc / max(accw, 1.0 / 65536.0)));
}

void main()
{
    ivec4 src = floatBitsToInt(cp_c24.data[0]);
    ivec4 dst = floatBitsToInt(cp_c24.data[1]);
    ivec2 size = dst.zw + 1;
    if (size.x < 1 || size.y < 1) {
        return;
    }
    vec2 scale = vec2(src.zw + 1) / vec2(size);
    // Each workgroup takes whole rows, its threads the columns (the
    // networks' workgroups cover the picture in tiles; whatever number
    // comes covers it here).
    int groups = max(int(gl_NumWorkGroups.x * gl_NumWorkGroups.y), 1);
    int first = int(gl_WorkGroupID.y * gl_NumWorkGroups.x + gl_WorkGroupID.x);
    for (int y = first; y < size.y; y += groups)
    for (int x = int(gl_LocalInvocationID.x); x < size.x; x += 128) {
        ivec2 o = ivec2(x, y);
        imageStore(cp_i_tcb_4A_rgba8, dst.xy + o, vec4(easu(o, src, scale), 1.0));
    }
}
