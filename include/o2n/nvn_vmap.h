#pragma once

/*
 * NVN virtual memory pools: the rules that need no GPU. A
 * virtual pool is a GPU address range with no memory of its own;
 * nvnMemoryPoolMapVirtual maps pages of physical pools into it and out of it
 * again. The runtime keeps each virtual pool's mapped pages as runs and maps
 * them on the GPU (src/runtime/nvn_vpool.c).
 */

#include <stdbool.h>
#include <stdint.h>

/* The granularity of every mapping here: deko3d's big page, the page size of
   its GPU address space. */
#define O2N_VMAP_PAGE 0x10000ull

/* One run of mapped pages of a virtual pool. */
typedef struct {
    uint64_t voff, size; /* in the virtual pool */
    uint64_t poff;       /* in the physical pool */
    uint32_t pslot;      /* the physical pool's slot */
    uint32_t kind;       /* the GPU page kind of the run in the pool's own range */
} O2nVmapRun;

enum {
    O2N_VMAP_OK = 0,
    O2N_VMAP_RANGE, /* outside the virtual or the physical pool, or empty */
    O2N_VMAP_ALIGN, /* an offset or size that is not a whole number of pages */
};

/* Checks one mapping request against a virtual pool of vsize bytes; with
   has_phys false it is an unmap, else psize is the physical pool's size.
   O2N_VMAP_* */
uint32_t o2n_vmap_check(int64_t voff, uint64_t size, uint64_t vsize, bool has_phys, int64_t poff,
                        uint64_t psize);
const char *o2n_vmap_why(uint32_t rc);

/* Whether run r has pages in [lo, hi) of its virtual pool. */
bool o2n_vmap_overlaps(const O2nVmapRun *r, uint64_t lo, uint64_t hi);

/* What is left of run r once [lo, hi) is taken out of its pool: up to two
   runs (the part before lo, the part from hi) written to out, with their
   physical offsets moved along. Returns how many; r itself is unchanged. */
uint32_t o2n_vmap_cut(const O2nVmapRun *r, uint64_t lo, uint64_t hi, O2nVmapRun out[2]);

/* The storage class of a texture (nvnTexture(Builder)GetStorageClass) in
   the Switch 2 driver's form, which games compare (a game may sort its
   textures into allocators by class 0x100 / 0x108 / 0x109 / other). The
   driver (read in a Switch 2 SDK) answers 0x100 when the page kind it
   chooses is the device's default kind, and always for buffer and linear
   textures; else 0x100 | kind. The kinds are the GPU's newer page kinds
   (NVIDIA's published Turing MMU header, the values nvk uses). Modelled
   here is the driver's answer on a device without compression, which the
   Switch 1 backend is: 0x100 for colour, buffer and linear textures and for
   32-bit float depth (the newer GPUs keep that in generic memory),
   0x100 | the depth kind for the other depth and stencil formats. */
#define O2N_NVN_CLASS_DEFAULT 0x100u
uint32_t o2n_nvn_storage_class(uint32_t nvn_format, uint32_t tex_flags, uint32_t target);

/* The raw storage class (nvnTexture(Builder)GetRawStorageClass), NVN's
   enum as the Switch 2 driver answers it: 1 for linear textures (the
   linear flags; a buffer target alone does not count), else by format:
   0 for none, 3 for STENCIL8 and DEPTH16, 4 for DEPTH24 and
   DEPTH24_STENCIL8, 5 for DEPTH32F_STENCIL8, 2 for the rest (colour and
   DEPTH32F). */
uint32_t o2n_nvn_raw_storage_class(uint32_t nvn_format, uint32_t tex_flags);

/* The Switch 1 (Maxwell) GPU page kind for a mapping request's storage
   class, in the form above (0x100 or 0x300 plus a newer page kind): generic
   16Bx2 for the default kind and the generic and compressible generic
   kinds, deko3d's depth kinds for the depth and stencil kinds, compressed or
   not (*known true). Anything else gives generic 16Bx2 with *known false.
   The runtime only checks requests with it: a virtual pool's pages are
   mapped as what lies there needs (src/runtime/nvn_vpool.c). */
uint32_t o2n_vmap_kind(int32_t storage_class, bool *known);

/* --- buffer addresses that are CPU pointers ------------------------------------
 *
 * The Switch 2's driver maps a memory pool whose memory the game provides at
 * that memory's own address on the GPU as well (in the Switch 2 SDK, pool
 * initialize maps it there, fixed, when its device has a second GPU address
 * space; the pool's GPU address and its mapped pointer are then one value).
 * A game can therefore hand a buffer's mapped pointer (nvnBufferMap) where
 * NVN takes a GPU address, as a movie player may when it copies its
 * pictures. deko3d's GPU address space, as the driver reports
 * it, ends at 2^37 and gives pools addresses of its own, so the runtime
 * moves such an address to the pool's GPU address (src/runtime/nvn.c). */
enum {
    O2N_CPUADDR_OUT = 0, /* not in the pool's memory */
    O2N_CPUADDR_IN,      /* wholly inside it */
    O2N_CPUADDR_CROSS,   /* begins inside it and ends past its end */
};

/* Where the bytes [a, a + n) lie against a pool's memory [cpu, cpu + size)
   (n 0 counts as 1; a pool without memory or size holds nothing).
   O2N_CPUADDR_*; for IN and CROSS *off is a's offset in the pool. */
uint32_t o2n_cpuaddr_in_pool(uint64_t a, uint64_t n, uint64_t cpu, uint64_t size, uint64_t *off);

/* The bytes a copy between a buffer and a texture region touches in the
   buffer: width x height x depth texels in blocks of bw x bh texels of bpb
   bytes, block rows row bytes apart and images image bytes apart (0 or less:
   packed), up to the end of the last block row's data (not its stride).
   0 for an empty region or a format without a block size. */
uint64_t o2n_copy_extent(int32_t width, int32_t height, int32_t depth, uint32_t bw, uint32_t bh,
                         uint32_t bpb, int64_t row, int64_t image);

/* deko3d's page kind for an image format without compression (deko3d
   maxwell/image_formats.cpp pickImageMemoryKind): the depth kinds for depth
   and stencil formats, pitch for linear and buffer textures, generic 16Bx2
   for the rest. */
uint32_t o2n_nvn_dk_kind(uint32_t nvn_format, uint32_t tex_flags, uint32_t target);
