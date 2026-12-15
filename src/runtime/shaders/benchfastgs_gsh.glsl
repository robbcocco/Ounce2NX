#version 460
#extension GL_NV_viewport_array2 : require
#pragma o2n_gs_passthrough
// GPU bench geometry shader (src/runtime/nvn_bench.c, gpu_passthrough_test):
// a pass-through geometry shader as the offline translator writes it for
// uam's pass-through mode (QueryHostGeometryShaderPassthroughPragma): no
// vertices of its own, the GPU forwards each triangle; to 1 viewport.
// Compiled with Ounce2NX's uam only (app/Makefile): the stock one ignores
// the pragma and makes a shader that draws nothing.

layout (triangles) in;
layout (triangle_strip, max_vertices = 3) out;

void main()
{
    gl_ViewportMask[0] = 1;
}
