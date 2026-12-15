#version 460
#extension GL_NV_viewport_array2 : require
#pragma o2n_gs_passthrough
// GPU bench geometry shader (src/runtime/nvn_bench.c, gpu_passthrough_test):
// as benchfastgs_gsh.glsl, but a triangle whose first vertex is in the left
// half of the target gets the viewport mask 0, which drops it (the culling
// of the Switch 2 pass-through shaders).

layout (triangles) in;
layout (triangle_strip, max_vertices = 3) out;

void main()
{
    gl_ViewportMask[0] = gl_in[0].gl_Position.x < 0.0 ? 0 : 1;
}
