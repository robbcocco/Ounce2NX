// Replacement for the game's NDSR networks (agl_ndsr.pck, 24 compute shaders;
// shader_swap in patches/40-upscaling.ini): the bilinear stretch of
// 7963c69fa4f48840.glsl, then sharpened: each pixel moves away from the mean
// of its four neighbours (half the difference), kept between the five
// pixels' lowest and highest value so edges get no halo. Same bindings and
// push constants as the networks (see 7963c69fa4f48840.glsl).
//
// A thread walks one column of a band of rows: it keeps the last two source
// rows under the stretch, mixed across for the pixel and its left and right
// neighbours, and reads a new row only when the stretch moves onto one (about
// 3 texels a pixel at 2x, 6 at 1x). The rows before it are its band's top
// border.
//
// An exact 2x stretch (the picture twice the source in both directions, as
// 640x360 to 1280x720) takes its own path: a thread makes a block of 2x2
// pixels from the 3x3 source texels under it and their border, in registers
// (9 texels for 4 pixels). Both paths do the same mixes in the same order,
// so the picture is the same.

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

vec3 texel(ivec2 p, ivec4 src)
{
    return texelFetch(cp_t_tcb_8, src.xy + clamp(p, ivec2(0), src.zw), 0).rgb;
}

// Source row y under the stretch of one column: texels a and a + 1, mixed.
vec3 row(int a, int y, float f, ivec4 src)
{
    return mix(texel(ivec2(a, y), src), texel(ivec2(a + 1, y), src), f);
}

// a / b for 0 <= a < 2^22 and b > 0: the GPU has no integer divide.
int quot(int a, int b)
{
    int q = int((float(a) + 0.5) / float(b));
    if (q * b > a) {
        q--;
    }
    if ((q + 1) * b <= a) {
        q++;
    }
    return q;
}

// The 3x3 source texels of a 2x2 block (t[row][column], from the block's
// source texel less one).
vec3 t[3][3];

// The stretched pixel at the block's column d and row e (-1 to 2; 0 and 1
// are the block's own): at an exact 2x stretch its source position is the
// block's texel less 0.75, 0.25, plus 0.25 or 0.75, so its first texel and
// the mix factors are fixed.
vec3 st(int d, int e)
{
    int ax = d < 1 ? 0 : 1, ay = e < 1 ? 0 : 1;
    float fx = (d & 1) != 0 ? 0.25 : 0.75, fy = (e & 1) != 0 ? 0.25 : 0.75;
    vec3 r0 = mix(t[ay][ax], t[ay][ax + 1], fx);
    vec3 r1 = mix(t[ay + 1][ax], t[ay + 1][ax + 1], fx);
    return mix(r0, r1, fy);
}

// The sharpened pixel (d, e) of the block, as in the column walk.
vec3 sharp(int d, int e)
{
    vec3 c = st(d, e), l = st(d - 1, e), r = st(d + 1, e);
    vec3 u = st(d, e - 1), dn = st(d, e + 1);
    vec3 lo = min(c, min(min(l, r), min(u, dn))), hi = max(c, max(max(l, r), max(u, dn)));
    return clamp(c + 0.5 * (c - 0.25 * (l + r + u + dn)), lo, hi);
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
    if (size == 2 * (src.zw + 1)) {
        ivec2 n = src.zw + 1;
        int all = n.x * n.y;
        int stride = max(int(gl_NumWorkGroups.x * gl_NumWorkGroups.y), 1) * 128;
        int id = int(gl_WorkGroupID.y * gl_NumWorkGroups.x + gl_WorkGroupID.x) * 128 +
                 int(gl_LocalInvocationID.x);
        for (int b = id; b < all; b += stride) {
            int by = quot(b, n.x);
            ivec2 k = ivec2(b - by * n.x, by);
            for (int j = 0; j < 3; j++) {
                for (int i = 0; i < 3; i++) {
                    t[j][i] = texel(k + ivec2(i - 1, j - 1), src);
                }
            }
            ivec2 o = dst.xy + 2 * k;
            imageStore(cp_i_tcb_4A_rgba8, o, vec4(sharp(0, 0), 1.0));
            imageStore(cp_i_tcb_4A_rgba8, o + ivec2(1, 0), vec4(sharp(1, 0), 1.0));
            imageStore(cp_i_tcb_4A_rgba8, o + ivec2(0, 1), vec4(sharp(0, 1), 1.0));
            imageStore(cp_i_tcb_4A_rgba8, o + ivec2(1, 1), vec4(sharp(1, 1), 1.0));
        }
        return;
    }
    int threads = max(int(gl_NumWorkGroups.x * gl_NumWorkGroups.y), 1) * 128;
    int me = int(gl_WorkGroupID.y * gl_NumWorkGroups.x + gl_WorkGroupID.x) * 128 +
             int(gl_LocalInvocationID.x);
    // Bands of rows so every thread of the dispatch has columns to walk.
    int bands = max(quot(threads, size.x), 1);
    int rows = quot(size.y + bands - 1, bands);
    int runs = size.x * quot(size.y + rows - 1, rows);
    for (int s = me; s < runs; s += threads) {
        int band = quot(s, size.x);
        int x = s - band * size.x;
        int y0 = band * rows, y1 = min(y0 + rows, size.y);
        vec3 px = (vec3(x - 1, x, x + 1) + 0.5) * scale.x - 0.5;
        vec3 fx = floor(px);
        ivec3 ax = ivec3(fx);
        fx = px - fx;
        // Source rows held - held + 1, mixed across: left, centre, right.
        int held = -0x40000000;
        vec3 l0 = vec3(0.0), c0 = vec3(0.0), r0 = vec3(0.0);
        vec3 l1 = vec3(0.0), c1 = vec3(0.0), r1 = vec3(0.0);
        vec3 l = vec3(0.0), c = vec3(0.0), r = vec3(0.0), u = vec3(0.0);
        for (int y = y0 - 1; y <= y1; y++) {
            float py = (float(y) + 0.5) * scale.y - 0.5;
            float fy = floor(py);
            int a = int(fy);
            fy = py - fy;
            if (a != held) {
                if (a == held + 1) {
                    l0 = l1;
                    c0 = c1;
                    r0 = r1;
                } else {
                    l0 = row(ax.x, a, fx.x, src);
                    c0 = row(ax.y, a, fx.y, src);
                    r0 = row(ax.z, a, fx.z, src);
                }
                l1 = row(ax.x, a + 1, fx.x, src);
                c1 = row(ax.y, a + 1, fx.y, src);
                r1 = row(ax.z, a + 1, fx.z, src);
                held = a;
            }
            // d: the pixel below the one finished now (row y - 1).
            vec3 d = mix(c0, c1, fy);
            if (y > y0) {
                vec3 lo = min(c, min(min(l, r), min(u, d))), hi = max(c, max(max(l, r), max(u, d)));
                vec3 o = clamp(c + 0.5 * (c - 0.25 * (l + r + u + d)), lo, hi);
                imageStore(cp_i_tcb_4A_rgba8, dst.xy + ivec2(x, y - 1), vec4(o, 1.0));
            }
            u = c;
            c = d;
            l = mix(l0, l1, fy);
            r = mix(r0, r1, fy);
        }
    }
}
