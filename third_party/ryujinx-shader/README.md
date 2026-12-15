# Ryujinx shader translator (vendored subset)

Three projects of Ryujinx 1.3.2: `Ryujinx.Graphics.Shader`,
`Ryujinx.Common` and `Spv.Generator`. They are copied from nxnative
(`dm/third_party/ryujinx`, nxnative commit `4258c22a`), which keeps this subset with
its own additions:

- a decoder and emitters for the Switch 2's Ampere machine code
  (`Decoders/DecoderAmpere.cs`, `Instructions/InstEmitAmpere*.cs`): NVN2
  shaders are 128-bit Ampere instructions with uniform registers and
  convergence barriers, and are translated to the same intermediate code as
  Maxwell shaders;
- fixes to bindless handle tracking, texel buffer reads, texel offsets,
  atomics, uniform bounds and other translation gaps that nxnative found on
  its games. nxnative's README lists each of them with the games they were
  found on.

License: MIT. Ryujinx: `LICENSE.txt` and `src/Spv.Generator/LICENSE`;
nxnative's additions: `LICENSE-nxnative.txt`.

Changes made when the files were copied: in comments, the name of the test
title and shader keys from its dump are replaced with neutral words (the
repository keeps no test-title references). This README
replaces nxnative's, whose links point into nxnative's own documentation.
The code changes are listed below.

## Ounce2NX changes

Marked `Ounce2NX:` in the code.

- `CodeGen/Glsl/Instructions/InstGen.cs`: a negation is written in
  parentheses. Its node adds none and neither does its parent, so
  `x * -(y)` came out as `x * 0 - y` and a ternary source as
  `0 - c ? a : b`. Only the GLSL back end has this form; nxnative uses the
  SPIR-V back end.
- `StructuredIr/AstOptimizer.cs`: an assignment whose value nobody reads
  keeps its atomics, and an atomic is not moved into its single use. The
  optimizer dropped an `ATOMS` or `RED` whose result goes to `RZ` (a
  histogram's bin increment: 15 shaders of the test title), and moving an
  atomic into its use can run it under the use's condition.
- `IGpuAccessor.cs`, `Instructions/InstEmitAmpereAlu.cs`: a host query,
  `QueryHostFlushesGraphicsCompareDenormals`. When it is true, the `.FTZ` of
  an Ampere `FSET` or `FSETP` outside compute shaders is left to the host
  compiler instead of a flush of each operand in the code (`abs(x) <
  1.17549435E-38 ? 0.0 : x`). uam sets FTZ on every 32-bit float comparison
  of a graphics shader itself, so the flush only cost 2 to 4 instructions per
  operand. Compute shaders keep the flush: uam sets no FTZ there.
- `IGpuAccessor.cs`, `Translation/HostCapabilities.cs`,
  `Translation/TranslatorContext.cs`,
  `Instructions/InstEmitFloatComparison.cs`,
  `CodeGen/Glsl/Instructions/InstGen.cs`: a host query,
  `QueryHostNegatedFloatCompareIsUnordered`. When it is true, an unordered
  float comparison is the negation of the ordered opposite (`LTU` is
  `!(a >= b)`, `NEU` is `a != b`) instead of an ordered one ORed with two
  `isnan` tests, and `isnan(x)` is written `x != x`. uam's GLSL front end
  makes a branch of every `||` whose right side calls a function, so each
  unordered comparison cost about 8 instructions; it is now one. `EQU`
  keeps the `isnan` form. uam's patch keeps `!(a < b)` unordered (its
  algebraic pass made it `a >= b`).
- `Translation/Optimizations/Simplification.cs`: `(c ? x : y) != 0` and
  `== 0` with constant `x` and `y` become `c`, `!c`, true or false. A guest
  `FSET` writes 1.0 or 0 to a register that a later `ISETP` or branch tests
  against zero.
- `Instructions/InstEmitAmpereAlu.cs`: `PRMT` with a constant selector
  moves each run of result bytes that come in order from one source with
  one shift and mask (the half swap `0x5432` is `(a >> 16) | (c << 16)`)
  instead of an extract, a mask, a shift and an OR per byte (about 13 host
  instructions where a `PRMT` moves two packed halves). Bytes with the sign
  replicate keep the per-byte form. A model of the decomposition matches
  the byte-by-byte definition for all 65536 selectors.
- `IGpuAccessor.cs`, `Translation/Transforms/TexturePass.cs`,
  `Instructions/InstEmitAttribute.cs`: a host query,
  `QueryHostNeverScalesRenderTargets`. When it is true (Ounce2NX's support
  buffer has render scale 1 everywhere, always), texel fetch coordinates
  and texture sizes are not passed through `TexelFetchScale` and
  `TextureSizeUnscale`, and the fragment coordinate is not divided by the
  scale. Each call read a support buffer value and kept the scaled path's
  code behind a branch: a test title's deferred lighting shaders, with about
  28 texel fetches each, lose 28% of their instructions.
- `Translation/Optimizations/ConstantBufferIndex.cs`, `Optimizer.cs`: a
  constant buffer read at a run-time address `base + K`, where the low 4
  bits of `base` are known to be zero (a bone index shifted left by 4, an
  index times 16), reads vector `(base >> 4) + K / 16` at a constant
  component, instead of `data[W >> 2][W & 3]` with the word offset `W`
  computed per read. The host compiler then reads all of one base's vectors
  with one register and an immediate offset. The byte address it computes
  is the guest's for every base. Skinning vertex shaders with 480 such
  reads lose half their instructions and a third of their registers.
- `CodeGen/Glsl/Instructions/InstGen.cs`: a float negation is written
  `(-(x))` instead of `(0.0 - x)` (the upstream workaround for a desktop
  NVIDIA driver). `(0.0 - x)` is +0 for x = +0 where the guest's negate
  modifier gives -0, and in `precise` code uam has to keep it as an add.
  `(-(x))` becomes a free negate modifier on the instruction that reads it.
  Integer negation keeps `(0 - x)`.
- `Translation/Optimizations/Optimizer.cs`: `EliminateMultiplyByFragmentCoordW`
  accepts either operand order in both multiplies. The game's Ampere code
  multiplies by the reciprocal of `gl_FragCoord.w` first (Ampere has no IPA
  multiply mode, so that is an FMUL of its own), and the upstream pattern
  only matched it second. Every perspective input then kept two multiplies.
- `Instructions/InstEmitAmpereAlu.cs`: a `PLOP3` truth table is written in
  the short form `Lop3Expression` finds for `LOP3` (at most 4 operations
  besides NOTs) instead of the sum of its minterms (two ANDs a minterm and
  an OR between them: up to 20 operations; `!a && b` took 5 and three NOTs,
  and uam kept them). The sum stays as the fallback. `o2n_xlate selftest`
  evaluates all 256 tables on all 8 inputs.
- `Translation/Optimizations/ConditionalHoist.cs`, `Optimizer.cs`: a guest
  instruction under a predicate is a block the predicate branches around.
  Where the register it writes had no value on the path that skips it (the
  phi after it merges an undefined value), the GLSL was `x = undef; if (p)
  { x = value; }`, and uam kept a zero, the predicated operation and a
  predicated move for each copy of the phi. Such a block of
  side-effect-free operations that read no memory but inputs and constant
  buffers now runs before the branch, and the phi becomes its result: an
  undefined value may be any value. The branch goes. A run of such blocks
  under one predicate goes from its last, since a phi after an earlier
  block skipped on the same condition is undefined there too. Only blocks
  of at most 4 Maxwell instructions by an estimate per operation: uam
  predicates a block that short anyway (its limit when the condition
  compares constants; 12 otherwise), so nothing runs longer. An integer
  division, a high multiply and 64-bit operations never move. The host
  answer `QueryHostConditionalHoist` (`IGpuAccessor.cs`, default true)
  turns the pass off, for a build of both versions.
- `CodeGen/Glsl/GlslGenerator.cs`, `Translation/HostCapabilities.cs`: with
  the host answer `QueryHostLoopGuard` (`IGpuAccessor.cs`, default false;
  o2n_xlate answers true for compute shaders) each loop gets a round
  counter and ends after 2^20 rounds, so a loop whose bound comes from
  memory that reads differently on the host cannot keep the GPU busy.
- `Translation/Optimizations/Optimizer.cs`: `MatchDdxOrDdy` also knows the
  Ampere compiler's derivative masks, 0b01100110 (DDX) and 0b01011010
  (DDY); upstream knew only Maxwell's 0b10011001 and 0b10100101. With the
  lane order `Helper_SwizzleAdd` reads every mask in (lane i from bits 2i),
  they give each lane of the quad the fine derivative, which is what the
  shuffle and swizzle helpers computed in their place before, with a lane
  range check and a table lookup per derivative.
- `StructuredIr/AstOptimizer.cs`: an operation that reads other lanes (a
  shuffle, ballot, vote, derivative, LOD query, or a call to one of the
  shuffle helpers) is not moved into its use. Moved, it can land in a
  conditional operand or an `if` block, and uam's GLSL front end makes a
  conditional with a call in it a branch, so the read runs only in the
  lanes that take it. Every shuffle helper returned `valid ? readInvocation
  : value`, which uam compiled to a SHFL guarded by `valid`: on Maxwell a
  lane that reads a lane where the SHFL did not run gets an undefined value
  (unverified on the console), and `SHFL.UP` and `.DOWN` by one read lanes 0
  and 31 that way. A glyph distance-field shader of one title, which works
  in 14-texel tiles, wrote a wrong column at each tile edge. The read now
  runs in every lane before the select.
- `StructuredIr/AstOptimizer.cs`: texture operations without implicit
  derivatives move into their use. A size or sample count query always
  does. A texel fetch, a sample at an explicit level or with explicit
  derivatives, and a gather move like a buffer load: freely in a program
  that writes no buffer or image, else only where nothing between them
  stores. They never move into a loop that does not hold their definition.
  Kept in variables, the fetches of one title's largest compute shaders
  doubled their spills.
- `Translation/HelperFunctionManager.cs`: from nxnative `fb18e83a`, the
  shuffle helpers use only bits 4..0 of the lane or offset operand, as SHFL
  does.
- `Translation/Optimizations/GlobalToStorage.cs`: a global memory access
  matched at run time against the storage buffers of the constant bank
  table takes its offset from the buffer's own address, as an access to a
  buffer found directly does. Upstream rounded the address down to the
  host's storage buffer alignment there, since Ryujinx binds buffers at that
  rounded address. Ounce2NX binds each buffer at the game's address, so a
  matched access read up to 12 bytes past its word whenever that address was
  not 16-byte aligned. The rounding stays when the host says it binds that
  way (`QueryHasUnalignedStorageBuffer`). Two compute shaders of one title
  had such accesses. The runtime's warning about unaligned buffers named
  shaders with known offsets only, which are right at any address, and is
  gone.
- `Translation/Optimizations/GlobalToStorage.cs`, `IGpuAccessor.cs`: raw
  global memory (an address the shader loaded from memory, which nxnative's
  helper moves through the host's memory pool table) is read and written in
  one more storage buffer, the window (sentinel slot, offset 2), at the
  moved address's low word, when the host asks (`QueryHostRawWindow`).
  GLSL has no physical pointers, so these shaders failed with "Invalid
  storage kind GlobalMemory". The runtime's table moves an address to its
  offset in the window. Other shaders translate byte for byte as before.
- `StructuredIr/InstructionInfo.cs`: `TextureQuerySize` allows three
  signed integer operands. A bindless `TXQ` lowered to separate pool
  indices passes the texture index and sampler index before the mip level.
  The GLSL generator consumes both indices before reading the mip level,
  which previously ran past the two entries in the operand type table.

## How it is used

The shader translator front end, `tools/shaders/xlate/`, builds against
these projects (`dotnet`, see [`docs/building.md`](../../docs/building.md)).
It translates each Switch 2 shader to GLSL, which uam then compiles for the
Switch 1's Maxwell GPU. Nothing here runs on the console.
