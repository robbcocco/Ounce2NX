#version 460
#extension GL_NV_viewport_array2 : require
// GPU bench geometry shader (src/runtime/nvn_bench.c): benchgs4_gsh.glsl
// that also sends each viewport's copy to its own layer (layer 0, relative
// to the viewport), as a translated shadow cascade shader does.

layout (triangles) in;
layout (triangle_strip, max_vertices = 3) out;
layout (viewport_relative) out highp int gl_Layer;

void main()
{
    for (int i = 0; i < 3; i++) {
        gl_ViewportMask[0] = 15;
        gl_Layer = 0;
        gl_Position = gl_in[i].gl_Position;
        EmitVertex();
    }
    EndPrimitive();
}
