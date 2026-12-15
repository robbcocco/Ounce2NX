#pragma once

/*
 * NVN as the game sees it: the enum values of the entry points the runtime
 * implements, and the records the runtime keeps inside the game's NVN
 * objects.
 *
 * Values are the public NVN API's. NVN2 keeps them for these entry points.
 *
 * Object sizes: the game allocates each object with the size from its own
 * SDK's headers, and that size is not known for every type. A record must
 * fit, or it overwrites the game's next object. The bounds asserted below
 * are sizes measured against a game's SDK running in place, not the sizes in
 * the NVN headers (some objects shrank in newer SDKs). Keep every record
 * within them; host data that does not fit goes in a side table, keyed by a
 * slot number in the record (the game may copy objects by value, so the
 * runtime never keeps pointers to them).
 */

#include <stddef.h>
#include <stdint.h>

#define NVN_MAGIC(a, b, c, d)                                                                      \
    ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)

/* --- enums ----------------------------------------------------------------- */

enum {
    NVN_ORIGIN_LOWER_LEFT = 0,
    NVN_ORIGIN_UPPER_LEFT = 1,
};
enum {
    NVN_DEPTH_NEAR_IS_MINUS_W = 0,
    NVN_DEPTH_NEAR_IS_ZERO = 1,
};

#define NVN_POOL_CPU_NO_ACCESS 0x1u
#define NVN_POOL_CPU_UNCACHED 0x2u
#define NVN_POOL_CPU_CACHED 0x4u
#define NVN_POOL_GPU_NO_ACCESS 0x8u
#define NVN_POOL_GPU_UNCACHED 0x10u
#define NVN_POOL_GPU_CACHED 0x20u
#define NVN_POOL_SHADER_CODE 0x40u
#define NVN_POOL_COMPRESSIBLE 0x80u
#define NVN_POOL_PHYSICAL 0x100u
#define NVN_POOL_VIRTUAL 0x200u

enum {
    NVN_STAGE_VERTEX = 0,
    NVN_STAGE_FRAGMENT = 1,
    NVN_STAGE_GEOMETRY = 2,
    NVN_STAGE_TESS_CONTROL = 3,
    NVN_STAGE_TESS_EVALUATION = 4,
    NVN_STAGE_COMPUTE = 5,
    NVN_STAGES = 6,
};

enum {
    NVN_SYNC_ALREADY_SIGNALED = 0,
    NVN_SYNC_CONDITION_SATISFIED = 1,
    NVN_SYNC_TIMEOUT_EXPIRED = 2,
    NVN_SYNC_FAILED = 3,
};

#define NVN_TEX_DISPLAY 0x1u
#define NVN_TEX_VIDEO_DECODE 0x2u
#define NVN_TEX_IMAGE 0x4u
#define NVN_TEX_COMPRESSIBLE 0x8u
#define NVN_TEX_LINEAR 0x10u
#define NVN_TEX_SPARSE 0x20u
#define NVN_TEX_LINEAR_RENDER_TARGET 0x40u
#define NVN_TEX_MINIMAL_LAYOUT 0x200u

enum {
    NVN_TARGET_1D = 0,
    NVN_TARGET_2D = 1,
    NVN_TARGET_3D = 2,
    NVN_TARGET_1D_ARRAY = 3,
    NVN_TARGET_2D_ARRAY = 4,
    NVN_TARGET_2D_MULTISAMPLE = 5,
    NVN_TARGET_2D_MULTISAMPLE_ARRAY = 6,
    NVN_TARGET_RECTANGLE = 7,
    NVN_TARGET_CUBEMAP = 8,
    NVN_TARGET_CUBEMAP_ARRAY = 9,
    NVN_TARGET_BUFFER = 10,
};

#define NVN_BARRIER_ORDER_PRIMITIVES 0x1u
#define NVN_BARRIER_ORDER_FRAGMENTS 0x2u
#define NVN_BARRIER_ORDER_FRAGMENTS_TILED 0x4u
#define NVN_BARRIER_ORDER_INDIRECT_DATA 0x8u
#define NVN_BARRIER_INVALIDATE_TEXTURE 0x10u
#define NVN_BARRIER_INVALIDATE_SHADER 0x20u
#define NVN_BARRIER_INVALIDATE_TEXTURE_DESCRIPTOR 0x40u
#define NVN_BARRIER_INVALIDATE_ZCULL 0x80u
/* Bit 8: the Switch 1 driver's barrier calls a routine for it that sends
   SetReference and MemOpB L2SysmemInvalidate, with MemOpB L2FlushDirty
   before that when a flag byte of its device is set (deko3d's
   DkInvalidateFlags_L2Cache sends both); none of the other bits touch the
   L2. Read in the Switch 1 driver only. */
#define NVN_BARRIER_INVALIDATE_L2_CACHE 0x100u

#define NVN_COPY_LINEAR_FILTER 0x1u
#define NVN_COPY_ENGINE_2D 0x2u
#define NVN_COPY_MIRROR_X 0x4u
#define NVN_COPY_MIRROR_Y 0x8u
#define NVN_COPY_MIRROR_Z 0x10u

enum {
    NVN_WINDOW_ACQUIRE_SUCCESS = 0,
    NVN_WINDOW_ACQUIRE_ERROR = 1,
};

/* NVNformat values the runtime names (the full table is in nvn_fmt.c). */
enum {
    NVN_FORMAT_NONE = 0x0,
    NVN_FORMAT_RGBA8 = 0x25,
    NVN_FORMAT_RGBA8_SRGB = 0x38,
    NVN_FORMAT_BGRA8 = 0x9A,
    NVN_FORMAT_COUNT = 0x9D,
};

/* --- small structs passed by pointer ---------------------------------------- */

typedef struct {
    uint64_t data;       /* GPU address of the code */
    const void *control; /* CPU address of the control section */
} NvnShaderData;

/* An element of nvnProgramSetShadersExt's array (NVN2): a shader as
   NvnShaderData, then a pointer (NULL allowed) to 24 bytes of per-stage
   data the Switch 2 driver copies into the program's state for that stage
   (meaning unknown). Read from the Switch 2 driver, which splits the array
   into NvnShaderData pairs and these pointers (a 24-byte stride). */
typedef struct {
    NvnShaderData sd;
    const uint64_t *ext;
} NvnShaderDataExt;
_Static_assert(sizeof(NvnShaderDataExt) == 24, "NVNshaderDataExt");

typedef struct {
    int32_t x, y, z, width, height, depth;
} NvnCopyRegion;

/* --- records kept in the game's objects -------------------------------------- */

/* NVNdeviceBuilder: 4 bytes, as measured against a game's SDK. */
typedef struct {
    uint32_t flags;
} NvnDevBuilder;
_Static_assert(sizeof(NvnDevBuilder) <= 4, "NVNdeviceBuilder");

#define NVN_DEV_MAGIC NVN_MAGIC('O', 'D', 'E', 'V')
typedef struct {
    uint32_t magic;
    uint32_t flags;
    uint32_t origin;
    uint32_t depth;
    uint64_t reserved[2];
} NvnDev;
_Static_assert(sizeof(NvnDev) <= 32, "NVNdevice");

typedef struct {
    void *dev;
    uint32_t flags;
    uint32_t cmd_size, comp_size, ctl_size, flush;
    int32_t priority; /* SetQueuePriority (NVN2) */
    void *primary;
    void *mem;          /* SetQueueMemory */
    uint32_t mem_size;
    uint32_t rt_size;   /* SetRayTracingMemorySize (NVN2; no ray tracing here) */
} NvnQueueBuilder;
_Static_assert(sizeof(NvnQueueBuilder) <= 56, "NVNqueueBuilder");

#define NVN_QUEUE_MAGIC NVN_MAGIC('O', 'Q', 'U', 'E')
typedef struct {
    uint32_t magic;
    uint32_t slot; /* 1-based index into the queue table */
    void *dev;
    uint64_t submits;
} NvnQueue;
_Static_assert(sizeof(NvnQueue) <= 40, "NVNqueue");

typedef struct {
    void *dev;
    void *mem;
    uint64_t size;
    uint32_t flags;
} NvnPoolBuilder;
_Static_assert(sizeof(NvnPoolBuilder) <= 32, "NVNmemoryPoolBuilder");

#define NVN_POOL_MAGIC NVN_MAGIC('O', 'P', 'O', 'L')
typedef struct {
    uint32_t magic;
    uint32_t flags;
    uint8_t *mem;
    uint64_t size;
    uint32_t slot; /* 1-based index into the pool table */
    uint32_t reserved;
} NvnPool;
_Static_assert(sizeof(NvnPool) <= 40, "NVNmemoryPool");

/* NVNmappingRequest (nvnMemoryPoolMapVirtual): pages [poff, poff + size) of
   a physical pool mapped at voff of a virtual pool; a NULL physical pool
   unmaps [voff, voff + size). 0x28 bytes in NVN 1 and 2 alike: pool, two
   offsets, size, class at +0x20. */
typedef struct {
    const NvnPool *phys;
    int64_t poff;
    int64_t voff;
    uint64_t size;
    int32_t storage_class;
    int32_t reserved;
} NvnMapRequest;
_Static_assert(sizeof(NvnMapRequest) == 0x28, "NVNmappingRequest");

typedef struct {
    void *dev;
    const NvnPool *pool;
    int64_t off;
    uint64_t size;
} NvnBufBuilder;
_Static_assert(sizeof(NvnBufBuilder) <= 32, "NVNbufferBuilder");

/* Offset and size at +0x18 and +0x20: engines with their own ring allocators
   retarget an initialized buffer by storing there directly. */
#define NVN_BUF_MAGIC NVN_MAGIC('O', 'B', 'U', 'F')
typedef struct {
    uint32_t magic;
    uint32_t reserved0;
    const NvnPool *pool;
    uint8_t reserved[8];
    int64_t off;
    uint64_t size;
} NvnBuf;
_Static_assert(offsetof(NvnBuf, off) == 0x18 && offsetof(NvnBuf, size) == 0x20, "NVNbuffer");
_Static_assert(sizeof(NvnBuf) <= 40, "NVNbuffer");

/* Texture and sampler pools: descriptor memory in a memory pool. */
#define NVN_DPOOL_MAGIC NVN_MAGIC('O', 'D', 'P', 'L')
typedef struct {
    const NvnPool *pool;
    int64_t off;
    int32_t n;
    uint32_t magic;
} NvnDescPool;
_Static_assert(sizeof(NvnDescPool) <= 24, "NVNtexturePool / NVNsamplerPool");

typedef struct {
    void *dev;
    uint32_t flags, target, format;
    int32_t width, height, depth, levels, samples;
    const NvnPool *pool;
    int64_t off;
    int64_t stride;
    uint8_t layout[8];
    uint8_t has_layout;
    uint8_t swizzle[4]; /* SetSwizzle, NVNtextureSwizzle (has_swizzle) */
    uint8_t has_swizzle;
    uint8_t dsmode; /* SetDepthStencilMode */
    uint8_t reserved;
    const void *pkg_data; /* SetPackagedTextureData */
    uint32_t gl_name;     /* SetGLTextureName (no GL here: kept for the getter) */
    uint32_t reserved2;
} NvnTexBuilder;
_Static_assert(sizeof(NvnTexBuilder) <= 96, "NVNtextureBuilder");

/* NVNtexture: 0x80 bytes in newer SDKs. The DkImage (also 0x80) is in the
   texture table. */
#define NVN_TEX_MAGIC NVN_MAGIC('O', 'T', 'E', 'X')
typedef struct {
    uint32_t magic;
    uint32_t slot; /* 1-based index into the texture table */
    uint32_t flags, target, format;
    int32_t width, height, depth, levels, samples;
    const NvnPool *pool;
    int64_t off;
    int64_t stride;
    uint64_t storage_size;
    uint64_t gpu;      /* GPU address of the storage, 0 if it has none */
    uint8_t layout[2]; /* packaged layout bytes 0 and 1 (has_layout) */
    uint8_t has_layout;
    uint8_t swizzle[4]; /* the builder's swizzle (has_swizzle): views default to it */
    uint8_t has_swizzle;
    uint8_t dsmode; /* the builder's depth-stencil mode: views default to it */
    /* Levels left out (texture_size): the image starts at this level of the
       chain, whose levels above it are never read (nvn.c tex_cut). */
    uint8_t cut;
    /* Made again in this object at a smaller size, with the same memory and
       format (a scene lowered by dynamic resolution or the render size):
       its first size; 0 when it is not smaller (nvnTextureInitialize). */
    uint16_t full_w, full_h;
    uint8_t reserved2[2];
} NvnTex;
_Static_assert(sizeof(NvnTex) <= 0x80, "NVNtexture");

/* NVNtextureView: 16 bytes in newer SDKs (a game keeps one in a 16-byte
   stack slot). */
#define NVN_VIEW_LEVELS 0x01u
#define NVN_VIEW_LAYERS 0x02u
#define NVN_VIEW_FORMAT 0x04u
#define NVN_VIEW_TARGET 0x08u
#define NVN_VIEW_SWIZZLE 0x10u
#define NVN_VIEW_DSMODE 0x20u
typedef struct {
    uint8_t set;
    uint8_t target;
    uint8_t base_level;
    uint8_t nlevels;
    uint16_t format;
    uint16_t min_layer;
    uint16_t nlayers;
    uint8_t swizzle[4];
    uint8_t dsmode;
    uint8_t reserved;
} NvnView;
_Static_assert(sizeof(NvnView) <= 16, "NVNtextureView");

typedef struct {
    uint8_t min_filter, mag_filter, wrap_s, wrap_t, wrap_r, compare_mode, compare_func, reduction;
    float lod_min, lod_max, lod_bias, aniso;
    float border[4];
} NvnSamplerParams;
_Static_assert(sizeof(NvnSamplerParams) == 40, "sampler parameters");

typedef struct {
    void *dev;
    NvnSamplerParams p;
} NvnSamplerBuilder;
_Static_assert(sizeof(NvnSamplerBuilder) <= 48, "NVNsamplerBuilder");

/* All state from byte 8 on: games tell samplers apart by those bytes. */
#define NVN_SAMPLER_MAGIC NVN_MAGIC('O', 'S', 'M', 'P')
typedef struct {
    uint32_t magic;
    uint32_t zero;
    NvnSamplerParams p;
} NvnSampler;
_Static_assert(offsetof(NvnSampler, p) == 8 && sizeof(NvnSampler) <= 48, "NVNsampler");

#define NVN_PROG_MAGIC NVN_MAGIC('O', 'P', 'R', 'G')
typedef struct {
    uint32_t magic;
    uint32_t slot; /* 1-based index into the program table (0: no shaders set) */
    uint32_t nstage;
    uint32_t reserved;
} NvnProg;
_Static_assert(sizeof(NvnProg) <= 112, "NVNprogram");

#define NVN_SYNC_MAGIC NVN_MAGIC('O', 'S', 'Y', 'N')
typedef struct {
    uint32_t magic;
    uint32_t slot; /* 1-based index into the sync table */
    uint64_t reserved;
} NvnSync;
_Static_assert(sizeof(NvnSync) <= 16, "NVNsync");

/* NVNeventBuilder / NVNevent: a 32-bit value in a memory pool. */
typedef struct {
    const NvnPool *pool;
    int64_t off;
} NvnEventBuilder;
_Static_assert(sizeof(NvnEventBuilder) <= 16, "NVNeventBuilder");

#define NVN_EVENT_MAGIC NVN_MAGIC('O', 'E', 'V', 'T')
typedef struct {
    uint32_t magic;
    uint32_t reserved;
    const NvnPool *pool;
    int64_t off;
} NvnEvent;
_Static_assert(sizeof(NvnEvent) <= 24, "NVNevent");

#define NVN_WINDOW_TEXTURES 4
typedef struct {
    void *dev;
    void *native;
    int32_t ntex, interval;
    const NvnTex *tex[NVN_WINDOW_TEXTURES];
    int32_t nactive;
    int32_t color_space; /* SetColorSpace (NVN2): kept for the getter, output is SDR */
} NvnWinBuilder;
_Static_assert(sizeof(NvnWinBuilder) <= 64, "NVNwindowBuilder");

#define NVN_WIN_MAGIC NVN_MAGIC('O', 'W', 'I', 'N')
typedef struct {
    uint32_t magic;
    uint32_t slot; /* 1-based index into the window table */
    int32_t ntex, interval;
    int32_t crop[4];
    uint64_t presents;
    void *native;
    int32_t nactive;
    uint32_t reserved;
} NvnWin;
_Static_assert(sizeof(NvnWin) <= 168, "NVNwindow");

/* State objects hold deko3d's own state words where the sizes allow, so a
   bind copies them as they are. */
typedef struct {
    uint32_t words[1];
} NvnColorState; /* DkColorState */
typedef struct {
    uint32_t masks;
} NvnChannelMaskState; /* DkColorWriteState */
/* target: bits 0-2 the colour target, 8-15 the advanced blend mode, 16-17
   its overlap, 18 premultiplied source, 19 normalized destination (the
   replay reads bits 0-2 only: deko3d has no advanced blending). */
#define NVN_BLEND_TARGET_MASK 0x7u
#define NVN_BLEND_ADV_SHIFT 8
#define NVN_BLEND_OVERLAP_SHIFT 16
#define NVN_BLEND_PREMUL_BIT (1u << 18)
#define NVN_BLEND_NORMDST_BIT (1u << 19)
typedef struct {
    uint32_t target;
    uint32_t state; /* DkBlendState */
} NvnBlendState;
typedef struct {
    uint32_t words[2];
} NvnDepthStencilState; /* DkDepthStencilState */
/* The Switch 2 driver's layout (src/common/nvn_state.c): bits 0-1 cull
   face, 2 front face, 3-4 polygon mode (3 = fill rectangle), 15-18 polygon
   offset enables; the other bits are not read. */
typedef struct {
    uint32_t words[1];
} NvnPolygonState;
/* coverage_to_color: bit 7 enable, bits 0-2 the output. flags: the
   NVN_MS_* bits. */
#define NVN_MS_COV2COLOR_ON 0x80u
#define NVN_MS_LOCATIONS 0x1u
#define NVN_MS_LOCATIONS_GRID 0x2u
#define NVN_MS_TRUNCATION 0x4u
typedef struct {
    uint8_t enable, samples, alpha_to_coverage, a2c_dither;
    uint8_t raster_samples, coverage_modulation, coverage_to_color, flags;
} NvnMultisampleState;
typedef struct {
    uint32_t words[1];
} NvnVertexAttribState; /* DkVtxAttribState */
typedef struct {
    uint32_t stride, divisor;
} NvnVertexStreamState; /* DkVtxBufferState */

_Static_assert(sizeof(NvnColorState) <= 4, "NVNcolorState");
_Static_assert(sizeof(NvnChannelMaskState) <= 4, "NVNchannelMaskState");
_Static_assert(sizeof(NvnBlendState) <= 8, "NVNblendState");
_Static_assert(sizeof(NvnDepthStencilState) <= 8, "NVNdepthStencilState");
_Static_assert(sizeof(NvnPolygonState) <= 4, "NVNpolygonState");
_Static_assert(sizeof(NvnMultisampleState) <= 10, "NVNmultisampleState");
_Static_assert(sizeof(NvnVertexAttribState) <= 4, "NVNvertexAttribState");
_Static_assert(sizeof(NvnVertexStreamState) <= 8, "NVNvertexStreamState");
