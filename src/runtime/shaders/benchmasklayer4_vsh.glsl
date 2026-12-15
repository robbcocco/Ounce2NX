#version 460
#extension GL_NV_viewport_array2 : require
#extension GL_ARB_shader_viewport_layer_array : require
// GPU bench vertex shader (src/runtime/nvn_bench.c): benchmask4_vsh.glsl
// that also writes layer 0, with no geometry shader. The bench makes the
// layer relative to the viewport by hand (method 0x47c), as a geometry
// shader's header would.

layout (location = 0) in vec4 in_pos;

layout (std140, binding = 0) uniform Transform
{
    vec4 scale_offset;
} u;

void main()
{
    gl_ViewportMask[0] = 15;
    gl_Layer = 0;
    gl_Position = vec4(in_pos.xy * u.scale_offset.xy + u.scale_offset.zw, in_pos.z, 1.0);
}
