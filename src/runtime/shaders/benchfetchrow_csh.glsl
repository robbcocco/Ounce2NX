#version 460
// GPU bench (src/runtime/nvn_bench.c, fetch_bench): benchfetchbuf_csh.glsl's
// light loop over 2D rows of 16384 texels of a pitch-linear image: long
// texel buffers read without texel buffer fetches.

layout (local_size_x = 64) in;
layout (binding = 0) uniform sampler2D list;   // 32-bit integers, rows of 16384
layout (binding = 1) uniform sampler2D lights; // two texels a light, rows of 16384
layout (std140, binding = 0) uniform Params { int spread; };
layout (std430, binding = 0) buffer Out { vec4 o[]; };

vec4 at(sampler2D s, int i)
{
    return texelFetch(s, ivec2(i & 0x3FFF, i >> 14), 0);
}

void main()
{
    int base = int(gl_WorkGroupID.x) * 64 + int(gl_LocalInvocationID.x) * spread;
    vec4 acc = vec4(0.0);
    for (int j = 0; j < 64; j++) {
        int l = floatBitsToInt(at(list, (base + j) & 0xFFFF).x);
        acc += at(lights, 2 * l) * at(lights, 2 * l + 1).x;
    }
    o[gl_GlobalInvocationID.x] = acc;
}
