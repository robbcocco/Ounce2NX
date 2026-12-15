// Replacement for 8193fa6e48428f54, a second build of the game's ambient
// occlusion pass with the same code as 45afc24df093ab72 (same translated
// GLSL). Same as 2a2eac89ec3cc9ae: no occlusion. A replacement takes the
// bindings of one shader, so each of the two needs its own key.
#version 450 core
#extension GL_ARB_gpu_shader_int64 : enable
#extension GL_ARB_shader_ballot : enable
#extension GL_ARB_shader_group_vote : enable
#extension GL_EXT_shader_image_load_formatted : enable
#extension GL_EXT_texture_shadow_lod : enable
#extension GL_ARB_fragment_shader_interlock : enable
#extension GL_NV_viewport_array2 : enable
#pragma optionNV(fastmath off)

layout (binding = 0, std140) uniform _support_buffer
{
    uint alpha_test;
    uint is_bgra[8];
    precise vec4 viewport_inverse;
    precise vec4 viewport_size;
    int frag_scale_count;
    precise float render_scale[73];
    ivec4 tfe_offset;
    int tfe_vertex_count;
} support_buffer;

layout (binding = 1, std140) uniform _fp_c3
{
    precise vec4 data[4096];
} fp_c3;

layout (binding = 0) uniform sampler2D fp_t_tcb_8;
layout (binding = 1) uniform sampler2D fp_t_tcb_A;
layout (binding = 2) uniform sampler2D fp_t_tcb_C;
layout (location = 0) in vec4 in_attr0;

layout (location = 0) out vec4 out_attr0;

void main()
{
    out_attr0 = vec4(1.0);
}
