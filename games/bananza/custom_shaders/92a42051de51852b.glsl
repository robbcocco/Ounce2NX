// Replacement for the game's SMAA edge pass (pixel shader 0e423e497f1e3355;
// shader_swap in patches/80-anti-aliasing.ini): no pixel is an edge. The
// game's shader discards every pixel that is none, which leaves the edge
// target and its stencil as they were cleared; this one discards them all.
// SMAA's next pass then writes no blend weights, and its last pass, which
// copies a pixel without weights as it is, becomes a plain copy of the
// scene.
#version 450 core

layout (location = 0) out vec4 out_attr0;

void main()
{
    out_attr0 = vec4(0.0);
    discard;
}
