# deko3d command buffer, zcull size, render condition and raw 3D methods

`source/dk_cmdbuf.cpp` and `source/maxwell/gpu_3d_zcull.cpp` of deko3d 0.5.0
(upstream tag `v0.5.0`, commit `5cc144d`) and the private headers they
include, unmodified, plus `o2n-deko3d.patch` and `o2n-deko3d-zcull.patch`,
which the build applies. Upstream:
<https://github.com/devkitPro/deko3d>. License: zlib, see `LICENSE`. The
runtime links the rest of deko3d from devkitPro's `deko3d` package (0.5.0),
which `scripts/bootstrap.sh` checks for.

## The fix

A command buffer keeps its control commands (fence waits and signals, the
GPU command list entries, and every compute dispatch's shader, buffers and
texture handles) in 1 KiB chunks from the device's allocator. The chunks in
use form a list, newest first. `CmdBuf::clear()` is meant to move that list
onto the buffer's free list, but 0.5.0 linked only the newest chunk there and
overwrote its link to the older ones. Every chunk but the newest was lost at
each clear, and a clear never frees memory, so a buffer that used more than
one chunk between clears leaked the rest.

The runtime clears its queue's command buffer at every submit of the game's,
which with compute dispatches uses several chunks. One title's 80 MiB
runtime heap filled in minutes, after which every deko3d allocation failed
and the picture froze. With the fix the heap stayed at 47.9 MiB over about
13800 frames of the same title. `o2n-deko3d.patch` walks to the end of the
used list and links the free list there. Upstream's `master` still has the
0.5.0 code.

## The zcull fix

Binding a depth target sends its zcull sizes: the image size shifted left
by 16 and the layer size, in aliquots of the GPU's pixel squares. The layer
size method takes 16 bits. 0.5.0 wrote the whole value: 0x10000 for an
8192x8192 depth target, which the GPU refuses with a method error that
stops the channel. One title's shadow map is that size, and its matches
stopped while loading. Switch 1 NVN's depth target bind writes the low 16
bits of the layer size (the same two words otherwise).
`o2n-deko3d-zcull.patch` masks `ZcullStorageInfo::layerSize` the same way in
`Device::calcZcullStorageInfo`, the only function of the library's
`gpu_3d_zcull.o`; only the depth target bind reads it. The runtime's NVN
start-up calls it for 8192x8192 (log: `zcull size check passed`).

## How it is built

`app/Makefile` applies `o2n-deko3d.patch` to `source/dk_cmdbuf.cpp` with
`patch --fuzz=0` into the build directory, compiles the result with the
flags of deko3d's own release build into `o2n_dk_cmdbuf.o`, and links it
ahead of `-ldeko3d`. It defines every symbol of the library's `dk_cmdbuf.o`,
so the linker never takes that member; `make check` (`check-build`) checks
the link map for that. `o2n-deko3d-zcull.patch` and `gpu_3d_zcull.cpp` go
the same way into `o2n_dk_zcull.o`, in place of `gpu_3d_zcull.o`. The object layout comes from these 0.5.0 headers, as
the library's does: `CmdBuf::clear()` compiled from the unpatched file is
the same code as the library's (built with devkitA64's GCC 13.2; ours is
newer). The runtime's NVN start-up (`src/runtime/nvn_dk.c`) checks the fix:
three rounds of control commands over several chunks, each followed by a
clear, must allocate nothing after the first round (the log says `command
buffer clear check passed`).

## Regenerating

```
git clone --depth 1 --branch v0.5.0 https://github.com/devkitPro/deko3d
cd deko3d
for f in dk_cmdbuf.cpp dk_cmdbuf.h dk_ctrlcmd.h dk_memblock.h dk_private.h \
         cmdbuf_writer.h maxwell/command.h maxwell/helpers.h \
         maxwell/gpu_3d_zcull.cpp dk_device.h codesegmgr.h maxwell/image_formats.h; do
    cp source/$f <Ounce2NX>/third_party/deko3d/source/$f
done
cp LICENSE <Ounce2NX>/third_party/deko3d/LICENSE
```

The header list is what `aarch64-none-elf-g++ -M` gives for
`source/dk_cmdbuf.cpp` and `source/maxwell/gpu_3d_zcull.cpp` (`include/deko3d.h` comes from the installed
package, which is the same file). For a newer deko3d, check that its
`CmdBuf::clear()` still needs the fix, refresh the patch with
`diff -u a/source/dk_cmdbuf.cpp b/source/dk_cmdbuf.cpp`, and update the
installed package to the same version: the copied file and the library must
come from one release.

## The render condition

deko3d has no conditional rendering. `o2nCmdBufSetRenderCondition` writes the
3D engine's condition address and mode (methods `0x1550..0x1558`, Mesa's
`NVC0_3D_COND_ADDRESS_HIGH/LOW` and `COND_MODE`): 1 draws always, 3 while the
64-bit values at the address and 16 bytes after it are equal, 4 while they
differ. The runtime uses it for NVN's `SetRenderEnableConditional`.

## Raw 3D methods

`o2nCmdBufSetMethod3D` writes one 3D engine method and its value as they
are. Only the GPU bench (`src/runtime/nvn_bench.c`) uses it, for method
`0x573` (NVIDIA's `SET_RT_LAYER`, byte address `0x15cc`: with bit 16 set the
shaders' layer output picks the layer of a layered target, the value
deko3d writes once for every queue; with bit 16 clear bits 0..15 are the
layer) and method `0x47c` (`SET_OFFSET_RENDER_TARGET_INDEX`: 1 adds the
viewport index to the layer; deko3d writes it only from a geometry shader's
header, and 0 when a bind leaves that stage empty). The writer is in
`o2n-deko3d-zcull.patch`, as the
render condition is, because that file is already built into the runtime;
neither has to do with zcull. `make` applies the patch again and rebuilds
`o2n_dk_zcull.o` whenever the patch changes.
