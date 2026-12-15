#include "o2n/nvn_fmt.h"

#include <deko3d.h>

#include "o2n/nvn_abi.h"

#define I(nvn, dk) [nvn] = {DkImageFormat_##dk, 0, 0, 0}
#define IV(nvn, dk, sz, ty) [nvn] = {DkImageFormat_##dk, DkVtxAttribSize_##sz, DkVtxAttribType_##ty, 0}
#define IVF(nvn, dk, sz, ty, f) [nvn] = {DkImageFormat_##dk, DkVtxAttribSize_##sz, DkVtxAttribType_##ty, f}
#define V(nvn, sz, ty) [nvn] = {0, DkVtxAttribSize_##sz, DkVtxAttribType_##ty, 0}
#define IF(nvn, dk, f) [nvn] = {DkImageFormat_##dk, 0, 0, f}
#define D O2N_FMT_DEPTH
#define S O2N_FMT_INT
#define U (O2N_FMT_INT | O2N_FMT_UINT)

/* Indexed by NVNformat. */
static const O2nNvnFormat g_formats[] = {
    IVF(0x01, R8_Unorm, 1x8, Unorm, 0),
    IVF(0x02, R8_Snorm, 1x8, Snorm, 0),
    IVF(0x03, R8_Uint, 1x8, Uint, U),
    IVF(0x04, R8_Sint, 1x8, Sint, S),
    IV(0x05, R16_Float, 1x16, Float),
    IV(0x06, R16_Unorm, 1x16, Unorm),
    IV(0x07, R16_Snorm, 1x16, Snorm),
    IVF(0x08, R16_Uint, 1x16, Uint, U),
    IVF(0x09, R16_Sint, 1x16, Sint, S),
    IV(0x0A, R32_Float, 1x32, Float),
    IVF(0x0B, R32_Uint, 1x32, Uint, U),
    IVF(0x0C, R32_Sint, 1x32, Sint, S),
    IV(0x0D, RG8_Unorm, 2x8, Unorm),
    IV(0x0E, RG8_Snorm, 2x8, Snorm),
    IVF(0x0F, RG8_Uint, 2x8, Uint, U),
    IVF(0x10, RG8_Sint, 2x8, Sint, S),
    IV(0x11, RG16_Float, 2x16, Float),
    IV(0x12, RG16_Unorm, 2x16, Unorm),
    IV(0x13, RG16_Snorm, 2x16, Snorm),
    IVF(0x14, RG16_Uint, 2x16, Uint, U),
    IVF(0x15, RG16_Sint, 2x16, Sint, S),
    IV(0x16, RG32_Float, 2x32, Float),
    IVF(0x17, RG32_Uint, 2x32, Uint, U),
    IVF(0x18, RG32_Sint, 2x32, Sint, S),
    V(0x19, 3x8, Unorm),
    V(0x1A, 3x8, Snorm),
    V(0x1B, 3x8, Uint),
    V(0x1C, 3x8, Sint),
    V(0x1D, 3x16, Float),
    V(0x1E, 3x16, Unorm),
    V(0x1F, 3x16, Snorm),
    V(0x20, 3x16, Uint),
    V(0x21, 3x16, Sint),
    IV(0x22, RGB32_Float, 3x32, Float),
    IVF(0x23, RGB32_Uint, 3x32, Uint, U),
    IVF(0x24, RGB32_Sint, 3x32, Sint, S),
    IV(0x25, RGBA8_Unorm, 4x8, Unorm),
    IV(0x26, RGBA8_Snorm, 4x8, Snorm),
    IVF(0x27, RGBA8_Uint, 4x8, Uint, U),
    IVF(0x28, RGBA8_Sint, 4x8, Sint, S),
    IV(0x29, RGBA16_Float, 4x16, Float),
    IV(0x2A, RGBA16_Unorm, 4x16, Unorm),
    IV(0x2B, RGBA16_Snorm, 4x16, Snorm),
    IVF(0x2C, RGBA16_Uint, 4x16, Uint, U),
    IVF(0x2D, RGBA16_Sint, 4x16, Sint, S),
    IV(0x2E, RGBA32_Float, 4x32, Float),
    IVF(0x2F, RGBA32_Uint, 4x32, Uint, U),
    IVF(0x30, RGBA32_Sint, 4x32, Sint, S),
    IF(0x31, S8, D),
    IF(0x32, Z16, D),
    IF(0x33, Z24X8, D),
    IF(0x34, ZF32, D),
    IF(0x35, Z24S8, D),
    IF(0x36, ZF32_X24S8, D),
    I(0x37, RGBX8_Unorm_sRGB),
    I(0x38, RGBA8_Unorm_sRGB),
    I(0x39, RGBA4_Unorm),
    I(0x3A, RGB5_Unorm),
    I(0x3B, RGB5A1_Unorm),
    I(0x3C, RGB565_Unorm),
    IV(0x3D, RGB10A2_Unorm, 10_10_10_2, Unorm),
    IVF(0x3E, RGB10A2_Uint, 10_10_10_2, Uint, U),
    IV(0x3F, RG11B10_Float, 11_11_10, Float),
    I(0x40, E5BGR9_Float),
    I(0x41, RGB_BC1),
    I(0x42, RGBA_BC1),
    I(0x43, RGBA_BC2),
    I(0x44, RGBA_BC3),
    I(0x45, RGB_BC1_sRGB),
    I(0x46, RGBA_BC1_sRGB),
    I(0x47, RGBA_BC2_sRGB),
    I(0x48, RGBA_BC3_sRGB),
    I(0x49, R_BC4_Unorm),
    I(0x4A, R_BC4_Snorm),
    I(0x4B, RG_BC5_Unorm),
    I(0x4C, RG_BC5_Snorm),
    I(0x4D, RGBA_BC7_Unorm),
    I(0x4E, RGBA_BC7_Unorm_sRGB),
    I(0x4F, RGBA_BC6H_SF16_Float),
    I(0x50, RGBA_BC6H_UF16_Float),
    V(0x51, 1x8, Uscaled),
    V(0x52, 1x8, Sscaled),
    V(0x53, 1x16, Uscaled),
    V(0x54, 1x16, Sscaled),
    V(0x55, 1x32, Uscaled),
    V(0x56, 1x32, Sscaled),
    V(0x57, 2x8, Uscaled),
    V(0x58, 2x8, Sscaled),
    V(0x59, 2x16, Uscaled),
    V(0x5A, 2x16, Sscaled),
    V(0x5B, 2x32, Uscaled),
    V(0x5C, 2x32, Sscaled),
    V(0x5D, 3x8, Uscaled),
    V(0x5E, 3x8, Sscaled),
    V(0x5F, 3x16, Uscaled),
    V(0x60, 3x16, Sscaled),
    V(0x61, 3x32, Uscaled),
    V(0x62, 3x32, Sscaled),
    V(0x63, 4x8, Uscaled),
    V(0x64, 4x8, Sscaled),
    V(0x65, 4x16, Uscaled),
    V(0x66, 4x16, Sscaled),
    V(0x67, 4x32, Uscaled),
    V(0x68, 4x32, Sscaled),
    V(0x69, 10_10_10_2, Snorm),
    V(0x6A, 10_10_10_2, Sint),
    V(0x6B, 10_10_10_2, Uscaled),
    V(0x6C, 10_10_10_2, Sscaled),
    I(0x6D, RGBX8_Unorm),
    I(0x6E, RGBX8_Snorm),
    IF(0x6F, RGBX8_Uint, U),
    IF(0x70, RGBX8_Sint, S),
    I(0x71, RGBX16_Float),
    I(0x72, RGBX16_Unorm),
    I(0x73, RGBX16_Snorm),
    IF(0x74, RGBX16_Uint, U),
    IF(0x75, RGBX16_Sint, S),
    I(0x76, RGBX32_Float),
    IF(0x77, RGBX32_Uint, U),
    IF(0x78, RGBX32_Sint, S),
    I(0x79, RGBA_ASTC_4x4),
    I(0x7A, RGBA_ASTC_5x4),
    I(0x7B, RGBA_ASTC_5x5),
    I(0x7C, RGBA_ASTC_6x5),
    I(0x7D, RGBA_ASTC_6x6),
    I(0x7E, RGBA_ASTC_8x5),
    I(0x7F, RGBA_ASTC_8x6),
    I(0x80, RGBA_ASTC_8x8),
    I(0x81, RGBA_ASTC_10x5),
    I(0x82, RGBA_ASTC_10x6),
    I(0x83, RGBA_ASTC_10x8),
    I(0x84, RGBA_ASTC_10x10),
    I(0x85, RGBA_ASTC_12x10),
    I(0x86, RGBA_ASTC_12x12),
    I(0x87, RGBA_ASTC_4x4_sRGB),
    I(0x88, RGBA_ASTC_5x4_sRGB),
    I(0x89, RGBA_ASTC_5x5_sRGB),
    I(0x8A, RGBA_ASTC_6x5_sRGB),
    I(0x8B, RGBA_ASTC_6x6_sRGB),
    I(0x8C, RGBA_ASTC_8x5_sRGB),
    I(0x8D, RGBA_ASTC_8x6_sRGB),
    I(0x8E, RGBA_ASTC_8x8_sRGB),
    I(0x8F, RGBA_ASTC_10x5_sRGB),
    I(0x90, RGBA_ASTC_10x6_sRGB),
    I(0x91, RGBA_ASTC_10x8_sRGB),
    I(0x92, RGBA_ASTC_10x10_sRGB),
    I(0x93, RGBA_ASTC_12x10_sRGB),
    I(0x94, RGBA_ASTC_12x12_sRGB),
    I(0x95, BGR565_Unorm),
    I(0x96, BGR5_Unorm),
    I(0x97, BGR5A1_Unorm),
    I(0x98, A5BGR5_Unorm),
    I(0x99, BGRX8_Unorm),
    IVF(0x9A, BGRA8_Unorm, 4x8, Unorm, O2N_FMT_BGRA),
    I(0x9B, BGRX8_Unorm_sRGB),
    I(0x9C, BGRA8_Unorm_sRGB),
};

_Static_assert(sizeof(g_formats) / sizeof(g_formats[0]) == 0x9D, "NVN_FORMAT_COUNT");
_Static_assert(DkImageFormat_Count < 256, "image formats fit a byte");

const O2nNvnFormat *o2n_nvn_format(uint32_t nvn)
{
    return nvn < sizeof(g_formats) / sizeof(g_formats[0]) ? &g_formats[nvn] : 0;
}

/*
 * Device information. Items not listed (among them those the Switch 2
 * driver reads from its GPU at run time: scratch scale factors, L2 size,
 * texture size limits) answer false: the caller logs them once and answers
 * 0.
 */
static int32_t g_api_minor = O2N_NVN_API_MINOR_DEFAULT;

void o2n_nvn_set_api_minor(int32_t minor)
{
    g_api_minor = minor;
}

/* Item 0x15 (game.ini nvn_command_min). Mario Tennis sets each command
   buffer up with a first block of this size, sets it up again from that
   block for every round of recordings, and takes its GPU memory allocator's
   lock for every block more. */
static int32_t g_cmd_min = 512;

void o2n_nvn_set_command_min(uint32_t bytes)
{
    g_cmd_min = (int32_t)bytes;
}

typedef struct {
    uint16_t item;
    int32_t value;
} Info;

static const Info g_info[] = {
    /* Values from the Switch 2 driver's constant table, except where marked
       deko3d: there the runtime's backend sets the limit. */
    {0x02, 14},                              /* UNIFORM_BUFFER_BINDINGS_PER_STAGE */
    {0x03, 65536},                           /* MAX_UNIFORM_BUFFER_SIZE */
    {0x04, DK_UNIFORM_BUF_ALIGNMENT},        /* UNIFORM_BUFFER_ALIGNMENT */
    {0x05, DK_MAX_RENDER_TARGETS},           /* COLOR_BUFFER_BINDINGS */
    {0x06, DK_MAX_VERTEX_BUFFERS},           /* VERTEX_BUFFER_BINDINGS: deko3d (the driver: 32) */
    {0x07, 4},                               /* TRANSFORM_FEEDBACK_BUFFER_BINDINGS */
    {0x08, DK_NUM_STORAGE_BUFS},             /* SHADER_STORAGE_BUFFER_BINDINGS_PER_STAGE */
    {0x09, DK_NUM_TEXTURE_BINDINGS},         /* TEXTURE_BINDINGS_PER_STAGE */
    {0x0A, 16},                              /* COUNTER_ALIGNMENT */
    {0x0B, 4},                               /* TRANSFORM_FEEDBACK_BUFFER_ALIGNMENT */
    {0x0C, 4},                               /* TRANSFORM_FEEDBACK_CONTROL_ALIGNMENT */
    {0x0D, 4},                               /* INDIRECT_DRAW_ALIGNMENT */
    {0x0E, DK_MAX_VERTEX_ATTRIBS},           /* VERTEX_ATTRIBUTES */
    {0x0F, 32},                              /* TEXTURE_DESCRIPTOR_SIZE (DkImageDescriptor) */
    {0x10, 32},                              /* SAMPLER_DESCRIPTOR_SIZE (DkSamplerDescriptor) */
    {0x11, 256},                             /* RESERVED_TEXTURE_DESCRIPTORS */
    {0x12, 256},                             /* RESERVED_SAMPLER_DESCRIPTORS */
    {0x13, DK_CMDMEM_ALIGNMENT},             /* COMMAND_BUFFER_COMMAND_ALIGNMENT */
    {0x14, 8},                               /* COMMAND_BUFFER_CONTROL_ALIGNMENT */
    /* 0x15 COMMAND_BUFFER_MIN_COMMAND_SIZE: g_cmd_min (o2n_nvn_device_info). */
    {0x16, 256},                             /* COMMAND_BUFFER_MIN_CONTROL_SIZE */
    {0x17, 18432},                           /* SHADER_SCRATCH_MEMORY_SCALE_FACTOR_MINIMUM:
                                                12 SMs x 48 warps x 32 threads (T239) */
    {0x18, 18432},                           /* ..._RECOMMENDED (the runtime runs its own
                                                scratch; the game's stays untouched) */
    {0x19, 4096},                            /* SHADER_SCRATCH_MEMORY_ALIGNMENT */
    {0x1A, 16384},                           /* SHADER_SCRATCH_MEMORY_GRANULARITY */
    {0x1B, 16},                              /* MAX_TEXTURE_ANISOTROPY */
    {0x1C, 1024},                            /* MAX_COMPUTE_WORK_GROUP_SIZE_X */
    {0x1D, 1024},                            /* MAX_COMPUTE_WORK_GROUP_SIZE_Y */
    {0x1E, 64},                              /* MAX_COMPUTE_WORK_GROUP_SIZE_Z */
    {0x1F, 1024},                            /* MAX_COMPUTE_WORK_GROUP_SIZE_THREADS */
    {0x21, 65535},                           /* MAX_COMPUTE_DISPATCH_WORK_GROUPS_Y */
    {0x22, 65535},                           /* MAX_COMPUTE_DISPATCH_WORK_GROUPS_Z */
    {0x23, DK_NUM_IMAGE_BINDINGS},           /* IMAGE_BINDINGS_PER_STAGE */
    {0x24, 1048576},                         /* MAX_TEXTURE_POOL_SIZE */
    {0x25, 4096},                            /* MAX_SAMPLER_POOL_SIZE */
    {0x26, DK_NUM_VIEWPORTS},                /* MAX_VIEWPORTS */
    {0x27, 4096},                            /* MEMPOOL_TEXTURE_OBJECT_PAGE_ALIGNMENT */
    {0x28, 1},                               /* SUPPORTS_MIN_MAX_FILTERING */
    {0x29, 1},                               /* SUPPORTS_STENCIL8_FORMAT */
    {0x2A, 1},                               /* SUPPORTS_ASTC_FORMATS */
    {0x2C, 16},                              /* MAX_TEXTURE_LEVELS */
    {0x35, 4},                               /* INDIRECT_DISPATCH_ALIGNMENT */
    {0x36, 32},                              /* ZCULL_SAVE_RESTORE_ALIGNMENT */
    {0x38, DK_IMAGE_LINEAR_STRIDE_ALIGNMENT}, /* LINEAR_TEXTURE_STRIDE_ALIGNMENT */
    {0x39, 128},                             /* LINEAR_RENDER_TARGET_STRIDE_ALIGNMENT */
    {0x3C, 4},                               /* UNIFORM_BUFFER_UPDATE_ALIGNMENT */
    {0x46, 5},                               /* MAX_PRESENT_INTERVAL */
    {0x4E, 2048},                            /* SHADER_CODE_MEMORY_POOL_PADDING_SIZE */
    {0x4F, 32},                              /* MAX_PATCH_SIZE */
    {0x50, 4096},                            /* QUEUE_COMMAND_MEMORY_GRANULARITY */
    {0x51, 65536},                           /* QUEUE_COMMAND_MEMORY_MIN_SIZE */
    {0x52, 65536},                           /* QUEUE_COMMAND_MEMORY_DEFAULT_SIZE */
    {0x53, 256},                             /* QUEUE_COMPUTE_MEMORY_GRANULARITY */
    {0x54, 16384},                           /* QUEUE_COMPUTE_MEMORY_MIN_SIZE */
    {0x55, 262144},                          /* QUEUE_COMPUTE_MEMORY_DEFAULT_SIZE */
    {0x56, 4096},                            /* QUEUE_COMMAND_MEMORY_MIN_FLUSH_THRESHOLD */
    {0x58, 4},                               /* MAX_TEXTURES_PER_WINDOW */
    {0x59, 2},                               /* MIN_TEXTURES_PER_WINDOW */
    {0x5A, 0},                               /* SUPPORTS_DEBUG_LAYER */
    {0x5B, 4096},                            /* QUEUE_CONTROL_MEMORY_MIN_SIZE */
    {0x5C, 16384},                           /* QUEUE_CONTROL_MEMORY_DEFAULT_SIZE */
    {0x5D, 4096},                            /* QUEUE_CONTROL_MEMORY_GRANULARITY */
    {0x5F, 32},                              /* SEPARATE_SAMPLER_BINDINGS_PER_STAGE */
    {0x6F, 256},                             /* (NVN2 item, unnamed here) */
    {0x7C, 64},                              /* (NVN2 item, unnamed here) */
};

uint32_t o2n_nvn_dk_depth(uint32_t target, int32_t depth, bool *partial)
{
    uint32_t d = depth > 0 ? (uint32_t)depth : 1;
    *partial = false;
    if (target == NVN_TARGET_CUBEMAP_ARRAY) {
        *partial = d % 6 != 0;
        d = (d + 5) / 6;
    }
    return d;
}

uint32_t o2n_dk_format_block(uint32_t dk, uint32_t *bw, uint32_t *bh)
{
    uint32_t w = 1, h = 1, n;
    switch (dk) {
    case DkImageFormat_R8_Unorm: case DkImageFormat_R8_Snorm: case DkImageFormat_R8_Uint:
    case DkImageFormat_R8_Sint: case DkImageFormat_S8:
        n = 1;
        break;
    case DkImageFormat_R16_Float: case DkImageFormat_R16_Unorm: case DkImageFormat_R16_Snorm:
    case DkImageFormat_R16_Uint: case DkImageFormat_R16_Sint: case DkImageFormat_RG8_Unorm:
    case DkImageFormat_RG8_Snorm: case DkImageFormat_RG8_Uint: case DkImageFormat_RG8_Sint:
    case DkImageFormat_Z16: case DkImageFormat_RGBA4_Unorm: case DkImageFormat_RGB5_Unorm:
    case DkImageFormat_RGB5A1_Unorm: case DkImageFormat_RGB565_Unorm:
    case DkImageFormat_BGR565_Unorm: case DkImageFormat_BGR5_Unorm:
    case DkImageFormat_BGR5A1_Unorm: case DkImageFormat_A5BGR5_Unorm:
        n = 2;
        break;
    case DkImageFormat_R32_Float: case DkImageFormat_R32_Uint: case DkImageFormat_R32_Sint:
    case DkImageFormat_RG16_Float: case DkImageFormat_RG16_Unorm: case DkImageFormat_RG16_Snorm:
    case DkImageFormat_RG16_Uint: case DkImageFormat_RG16_Sint: case DkImageFormat_RGBA8_Unorm:
    case DkImageFormat_RGBA8_Snorm: case DkImageFormat_RGBA8_Uint: case DkImageFormat_RGBA8_Sint:
    case DkImageFormat_Z24X8: case DkImageFormat_ZF32: case DkImageFormat_Z24S8:
    case DkImageFormat_RGBX8_Unorm_sRGB: case DkImageFormat_RGBA8_Unorm_sRGB:
    case DkImageFormat_RGB10A2_Unorm: case DkImageFormat_RGB10A2_Uint:
    case DkImageFormat_RG11B10_Float: case DkImageFormat_E5BGR9_Float:
    case DkImageFormat_RGBX8_Unorm: case DkImageFormat_RGBX8_Snorm: case DkImageFormat_RGBX8_Uint:
    case DkImageFormat_RGBX8_Sint: case DkImageFormat_BGRX8_Unorm: case DkImageFormat_BGRA8_Unorm:
    case DkImageFormat_BGRX8_Unorm_sRGB: case DkImageFormat_BGRA8_Unorm_sRGB:
        n = 4;
        break;
    case DkImageFormat_RG32_Float: case DkImageFormat_RG32_Uint: case DkImageFormat_RG32_Sint:
    case DkImageFormat_RGBA16_Float: case DkImageFormat_RGBA16_Unorm:
    case DkImageFormat_RGBA16_Snorm: case DkImageFormat_RGBA16_Uint:
    case DkImageFormat_RGBA16_Sint: case DkImageFormat_ZF32_X24S8:
    case DkImageFormat_RGBX16_Float: case DkImageFormat_RGBX16_Unorm:
    case DkImageFormat_RGBX16_Snorm: case DkImageFormat_RGBX16_Uint:
    case DkImageFormat_RGBX16_Sint:
        n = 8;
        break;
    case DkImageFormat_RGB32_Float: case DkImageFormat_RGB32_Uint: case DkImageFormat_RGB32_Sint:
        n = 12;
        break;
    case DkImageFormat_RGBA32_Float: case DkImageFormat_RGBA32_Uint:
    case DkImageFormat_RGBA32_Sint: case DkImageFormat_RGBX32_Float:
    case DkImageFormat_RGBX32_Uint: case DkImageFormat_RGBX32_Sint:
        n = 16;
        break;
    /* 4x4 blocks: BC1, BC4, ETC2 RGB, EAC R11 in 8 bytes; the others in 16. */
    case DkImageFormat_RGB_BC1: case DkImageFormat_RGBA_BC1: case DkImageFormat_RGB_BC1_sRGB:
    case DkImageFormat_RGBA_BC1_sRGB: case DkImageFormat_R_BC4_Unorm:
    case DkImageFormat_R_BC4_Snorm: case DkImageFormat_R_ETC2_Unorm:
    case DkImageFormat_R_ETC2_Snorm: case DkImageFormat_RGB_ETC2: case DkImageFormat_RGB_PTA_ETC2:
    case DkImageFormat_RGB_ETC2_sRGB: case DkImageFormat_RGB_PTA_ETC2_sRGB:
        n = 8, w = h = 4;
        break;
    case DkImageFormat_RGBA_BC2: case DkImageFormat_RGBA_BC3: case DkImageFormat_RGBA_BC2_sRGB:
    case DkImageFormat_RGBA_BC3_sRGB: case DkImageFormat_RG_BC5_Unorm:
    case DkImageFormat_RG_BC5_Snorm: case DkImageFormat_RGBA_BC7_Unorm:
    case DkImageFormat_RGBA_BC7_Unorm_sRGB: case DkImageFormat_RGBA_BC6H_SF16_Float:
    case DkImageFormat_RGBA_BC6H_UF16_Float: case DkImageFormat_RG_ETC2_Unorm:
    case DkImageFormat_RG_ETC2_Snorm: case DkImageFormat_RGBA_ETC2:
    case DkImageFormat_RGBA_ETC2_sRGB:
        n = 16, w = h = 4;
        break;
    default: {
        /* ASTC: 16 bytes per block of the size in the name; the sRGB run
           follows the linear one in the same order. */
        static const uint8_t k_astc[14][2] = {{4, 4},  {5, 4},  {5, 5},  {6, 5},  {6, 6},
                                              {8, 5},  {8, 6},  {8, 8},  {10, 5}, {10, 6},
                                              {10, 8}, {10, 10}, {12, 10}, {12, 12}};
        uint32_t i;
        if (dk >= DkImageFormat_RGBA_ASTC_4x4 && dk <= DkImageFormat_RGBA_ASTC_12x12) {
            i = dk - DkImageFormat_RGBA_ASTC_4x4;
        } else if (dk >= DkImageFormat_RGBA_ASTC_4x4_sRGB &&
                   dk <= DkImageFormat_RGBA_ASTC_12x12_sRGB) {
            i = dk - DkImageFormat_RGBA_ASTC_4x4_sRGB;
        } else {
            return 0;
        }
        n = 16, w = k_astc[i][0], h = k_astc[i][1];
        break;
    }
    }
    if (bw) {
        *bw = w;
    }
    if (bh) {
        *bh = h;
    }
    return n;
}

bool o2n_nvn_device_info(uint32_t item, int32_t *out)
{
    if (item == 0) {
        *out = O2N_NVN_API_MAJOR;
        return true;
    }
    if (item == 1) {
        *out = g_api_minor;
        return true;
    }
    if (item == 0x15) {
        *out = g_cmd_min;
        return true;
    }
    for (unsigned i = 0; i < sizeof(g_info) / sizeof(g_info[0]); i++) {
        if (g_info[i].item == item) {
            *out = g_info[i].value;
            return true;
        }
    }
    return false;
}

/* DkVtxAttribState: bufferId 0-4, isFixed 6, offset 7-20, size 21-26, type
   27-29, isBgra 31 (deko3d.h, the 3D class's SET_VERTEX_ATTRIBUTE_A). */
#define VA_FIXED (1u << 6)
#define VA_SIZE_SHIFT 21
#define VA_SIZE_MASK (0x3Fu << VA_SIZE_SHIFT)
#define VA_TYPE_SHIFT 27
#define VA_TYPE_MASK (0x7u << VA_TYPE_SHIFT)

bool o2n_nvn_vattrib_bad(uint32_t word)
{
    return !(word & VA_SIZE_MASK) || !(word & VA_TYPE_MASK);
}

uint32_t o2n_nvn_vattrib_fix(uint32_t word)
{
    if (!o2n_nvn_vattrib_bad(word)) {
        return word;
    }
    return (word & 0x1Fu) | VA_FIXED | (uint32_t)DkVtxAttribSize_1x32 << VA_SIZE_SHIFT |
           (uint32_t)DkVtxAttribType_Float << VA_TYPE_SHIFT;
}

/* TIC words (deko3d maxwell/texture_image_control_block.h): word 2 bits
   21-23 the header version (3 block linear, 4 block linear colour key),
   word 4 bits 0-15 width - 1, word 5 bits 0-15 height - 1. */
bool o2n_nvn_tic_view_dims(uint32_t tic[8], uint32_t image_dk, uint32_t view_dk)
{
    if (!view_dk || view_dk == image_dk) {
        return false;
    }
    uint32_t ibw = 0, ibh = 0, vbw = 0, vbh = 0;
    uint32_t ib = o2n_dk_format_block(image_dk, &ibw, &ibh);
    uint32_t vb = o2n_dk_format_block(view_dk, &vbw, &vbh);
    if (!ib || ib != vb || (ibw == vbw && ibh == vbh)) {
        return false;
    }
    uint32_t hv = (tic[2] >> 21) & 7u;
    if (hv != 3 && hv != 4) {
        return false;
    }
    uint32_t w = (tic[4] & 0xFFFFu) + 1, h = (tic[5] & 0xFFFFu) + 1;
    uint32_t nw = (w + ibw - 1) / ibw * vbw, nh = (h + ibh - 1) / ibh * vbh;
    if (nw > 0x10000u) {
        nw = 0x10000u;
    }
    if (nh > 0x10000u) {
        nh = 0x10000u;
    }
    tic[4] = (tic[4] & ~0xFFFFu) | (nw - 1);
    tic[5] = (tic[5] & ~0xFFFFu) | (nh - 1);
    return true;
}
