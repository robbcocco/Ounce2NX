// Replacement for the game's SMAA blend pass (pixel shader f9b50f0536b57926;
// shader_swap in patches/80-anti-aliasing.ini): FXAA on the scene, in that
// one pass. The pass's bindings: texture binding 1 (the scene: linear light
// in a float format, sampled linear and clamped), texture binding 0 (SMAA's
// blend weights, not read here), push constants (bank 24): data[0].xy one
// pixel in texture coordinates. in_attr0.xy is the pixel's texture
// coordinate.
// The algorithm is the runtime's own FXAA (src/runtime/shaders/
// upfxaa_fsh.glsl, after the quality path of FXAA 3.11):
// - a pixel whose cross of neighbours has little contrast stays as it is;
// - else the edge runs along the rows or along the columns, whichever way
//   the luma changes less;
// - a walk along the edge, on the line half a pixel toward the steeper
//   neighbour, finds both of its ends;
// - the pixel is blended with that neighbour by how near it is to the
//   nearer end, at least by a sub-pixel term from its 3x3 neighbourhood.
// The luma is the square root of the linear luma, so the thresholds see
// about a perceptual scale: the game's edge pass compares the square roots
// of the colours the same way.
#version 450 core

layout (binding = 1, std140) uniform _fp_c24
{
    precise vec4 data[4096];
} fp_c24;

layout (binding = 1) uniform sampler2D fp_t_tcb_8;
layout (location = 0) in vec4 in_attr0;

layout (location = 0) out vec4 out_attr0;

// Contrast below the larger of these is no edge: an absolute floor (dark
// areas) and a part of the brightest luma of the cross.
const float k_edge_min = 0.0312;
const float k_edge_rel = 0.125;
// How much of the sub-pixel term (single-pixel detail) is used.
const float k_subpix = 0.75;
// The walk's steps along the edge, in pixels: fine near the pixel, longer
// further away.
const int k_steps = 12;
const float k_step[k_steps] = float[](1.0, 1.0, 1.0, 1.0, 1.0, 1.5, 2.0, 2.0, 2.0, 2.0, 4.0, 8.0);

// The scene at pixel coordinate s (pixel centres at whole numbers + 0.5).
vec4 colour(vec2 s)
{
    return textureLod(fp_t_tcb_8, s * fp_c24.data[0].xy, 0.0);
}

float luma(vec3 c)
{
    return sqrt(dot(max(c, vec3(0.0)), vec3(0.299, 0.587, 0.114)));
}

void main()
{
    vec2 s = in_attr0.xy / fp_c24.data[0].xy;
    vec4 cm = colour(s);
    // The cross: the rows before and after (n, s) and the columns left and
    // right (w, e).
    vec4 cn = colour(s + vec2(0.0, -1.0));
    vec4 cs = colour(s + vec2(0.0, 1.0));
    vec4 cw = colour(s + vec2(-1.0, 0.0));
    vec4 ce = colour(s + vec2(1.0, 0.0));
    float lm = luma(cm.rgb), ln = luma(cn.rgb), ls = luma(cs.rgb);
    float lw = luma(cw.rgb), le = luma(ce.rgb);
    float lo = min(lm, min(min(ln, ls), min(lw, le)));
    float hi = max(lm, max(max(ln, ls), max(lw, le)));
    float range = hi - lo;
    if (range < max(k_edge_min, hi * k_edge_rel)) {
        out_attr0 = cm; // no edge: the scene as it is
        return;
    }
    float lnw = luma(colour(s + vec2(-1.0, -1.0)).rgb);
    float lne = luma(colour(s + vec2(1.0, -1.0)).rgb);
    float lsw = luma(colour(s + vec2(-1.0, 1.0)).rgb);
    float lse = luma(colour(s + vec2(1.0, 1.0)).rgb);

    // How much the luma bends across the rows (an edge along the rows) and
    // across the columns, the middle line counted twice.
    float across_rows = abs(lnw + lsw - 2.0 * lw) + 2.0 * abs(ln + ls - 2.0 * lm) +
                        abs(lne + lse - 2.0 * le);
    float across_cols = abs(lnw + lne - 2.0 * ln) + 2.0 * abs(lw + le - 2.0 * lm) +
                        abs(lsw + lse - 2.0 * ls);
    bool rows = across_rows >= across_cols;

    // The two neighbours across the edge; the steeper side is the one the
    // edge lies toward.
    float l1 = rows ? ln : lw, l2 = rows ? ls : le;
    float g1 = l1 - lm, g2 = l2 - lm;
    bool side1 = abs(g1) >= abs(g2);
    float g_scaled = 0.25 * max(abs(g1), abs(g2));
    float l_edge = 0.5 * (lm + (side1 ? l1 : l2));
    vec4 c_side = side1 ? (rows ? cn : cw) : (rows ? cs : ce);
    vec2 across = rows ? vec2(0.0, 1.0) : vec2(1.0, 0.0);
    vec2 along = rows ? vec2(1.0, 0.0) : vec2(0.0, 1.0);

    // The walk, on the line between the pixel and that neighbour (a
    // bilinear tap there averages the two rows or columns).
    vec2 on = s + across * (side1 ? -0.5 : 0.5);
    vec2 p1 = on - along * k_step[0], p2 = on + along * k_step[0];
    float d1 = luma(colour(p1).rgb) - l_edge, d2 = luma(colour(p2).rgb) - l_edge;
    bool end1 = abs(d1) >= g_scaled, end2 = abs(d2) >= g_scaled;
    for (int i = 1; i < k_steps; i++) {
        if (end1 && end2) {
            break;
        }
        if (!end1) {
            p1 -= along * k_step[i];
            d1 = luma(colour(p1).rgb) - l_edge;
            end1 = abs(d1) >= g_scaled;
        }
        if (!end2) {
            p2 += along * k_step[i];
            d2 = luma(colour(p2).rgb) - l_edge;
            end2 = abs(d2) >= g_scaled;
        }
    }
    float dist1 = rows ? s.x - p1.x : s.y - p1.y;
    float dist2 = rows ? p2.x - s.x : p2.y - s.y;
    bool near1 = dist1 < dist2;
    float offset = 0.5 - min(dist1, dist2) / (dist1 + dist2);
    // Blend only toward an end where the luma goes the other way than here.
    bool below = lm < l_edge;
    if (((near1 ? d1 : d2) < 0.0) == below) {
        offset = 0.0;
    }

    // The sub-pixel term: the pixel against its 3x3 neighbourhood.
    float l_avg = (2.0 * (ln + ls + lw + le) + lnw + lne + lsw + lse) / 12.0;
    float sub = clamp(abs(l_avg - lm) / range, 0.0, 1.0);
    sub = (-2.0 * sub + 3.0) * sub * sub;
    offset = max(offset, sub * sub * k_subpix);

    out_attr0 = mix(cm, c_side, offset);
}
