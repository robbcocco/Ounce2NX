#version 460
#extension GL_NV_viewport_array2 : require
// GPU bench vertex shader (src/runtime/nvn_bench.c): benchmask4_vsh.glsl
// to 1 viewport: the vertex shader writes the viewport mask, no geometry
// shader.

layout (location = 0) in vec4 in_pos;

layout (std140, binding = 0) uniform Transform
{
    vec4 scale_offset;
} u;

void main()
{
    gl_ViewportMask[0] = 1;
    gl_Position = vec4(in_pos.xy * u.scale_offset.xy + u.scale_offset.zw, in_pos.z, 1.0);
}
