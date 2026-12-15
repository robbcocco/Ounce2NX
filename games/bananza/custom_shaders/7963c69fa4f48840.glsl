// Replacement for the game's NDSR networks (agl_ndsr.pck, 24 compute shaders;
// shader_swap in patches/40-upscaling.ini): a plain bilinear stretch of the
// scene to the picture. The networks' bindings: texture 0 (the scene, linear
// RGB, read by texel), image 0 (the picture), push constants (bank 24):
// data[0] the input rectangle, data[1] the output one, each x, y and the last
// pixel's offset from x, y. The networks write 48x48 or 60x60 pixels per
// workgroup; this covers the output rectangle with whatever workgroups come.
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

// Output pixel o, its centre mapped into the input (texel centres at whole numbers).
vec3 stretch(ivec2 o, ivec4 src, vec2 scale)
{
    vec2 p = (vec2(o) + 0.5) * scale - 0.5;
    vec2 fp = floor(p);
    vec2 f = p - fp;
    ivec2 a = ivec2(fp);
    vec3 top = mix(texel(a, src), texel(a + ivec2(1, 0), src), f.x);
    vec3 bottom = mix(texel(a + ivec2(0, 1), src), texel(a + ivec2(1, 1), src), f.x);
    return mix(top, bottom, f.y);
}

void main()
{
    ivec4 src = floatBitsToInt(cp_c24.data[0]);
    ivec4 dst = floatBitsToInt(cp_c24.data[1]);
    ivec2 size = dst.zw + 1;
    vec2 scale = vec2(src.zw + 1) / vec2(size);
    // Each workgroup takes whole rows, its threads the columns.
    int groups = max(int(gl_NumWorkGroups.x * gl_NumWorkGroups.y), 1);
    int first = int(gl_WorkGroupID.y * gl_NumWorkGroups.x + gl_WorkGroupID.x);
    for (int y = first; y < size.y; y += groups)
    for (int x = int(gl_LocalInvocationID.x); x < size.x; x += 128) {
        ivec2 o = ivec2(x, y);
        imageStore(cp_i_tcb_4A_rgba8, dst.xy + o, vec4(stretch(o, src, scale), 1.0));
    }
}
