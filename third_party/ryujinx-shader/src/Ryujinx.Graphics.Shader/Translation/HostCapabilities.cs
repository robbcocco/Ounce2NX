namespace Ryujinx.Graphics.Shader.Translation
{
    class HostCapabilities
    {
        public readonly bool MetalImageAtomics;
        public readonly bool ReducedPrecision;
        public readonly bool SupportsFragmentShaderInterlock;
        public readonly bool SupportsFragmentShaderOrderingIntel;
        public readonly bool SupportsGeometryShaderPassthrough;
        public readonly bool SupportsShaderBallot;
        public readonly bool SupportsShaderBarrierDivergence;
        public readonly bool SupportsShaderFloat64;
        public readonly bool SupportsShaderNonUniformIndexing;
        public readonly bool SupportsTextureShadowLod;
        public readonly bool SupportsViewportMask;
        // Ounce2NX: IGpuAccessor.QueryHostNegatedFloatCompareIsUnordered.
        public readonly bool NegatedFloatCompareIsUnordered;
        // Ounce2NX: IGpuAccessor.QueryHostBindlessPoolHandles: the lengths of the pool arrays (BindlessElimination) whose reads take a
        // bindless handle instead; 0 when the host has separate samplers.
        public readonly int BindlessPoolTextures;
        public readonly int BindlessPoolSamplers;
        // Ounce2NX: IGpuAccessor.QueryHostLoopGuard.
        public readonly bool LoopGuard;
        // Ounce2NX: IGpuAccessor.QueryHostGeometryShaderPassthroughPragma.
        public readonly bool GeometryShaderPassthroughPragma;

        public HostCapabilities(
            bool reducedPrecision,
            bool supportsFragmentShaderInterlock,
            bool supportsFragmentShaderOrderingIntel,
            bool supportsGeometryShaderPassthrough,
            bool supportsShaderBallot,
            bool supportsShaderBarrierDivergence,
            bool supportsShaderFloat64,
            bool supportsShaderNonUniformIndexing,
            bool supportsTextureShadowLod,
            bool supportsViewportMask,
            bool metalImageAtomics,
            bool negatedFloatCompareIsUnordered = false,
            int bindlessPoolTextures = 0,
            int bindlessPoolSamplers = 0,
            bool loopGuard = false,
            bool geometryShaderPassthroughPragma = false)
        {
            LoopGuard = loopGuard;
            GeometryShaderPassthroughPragma = geometryShaderPassthroughPragma;
            BindlessPoolTextures = bindlessPoolTextures;
            BindlessPoolSamplers = bindlessPoolSamplers;
            NegatedFloatCompareIsUnordered = negatedFloatCompareIsUnordered;
            MetalImageAtomics = metalImageAtomics;
            ReducedPrecision = reducedPrecision;
            SupportsFragmentShaderInterlock = supportsFragmentShaderInterlock;
            SupportsFragmentShaderOrderingIntel = supportsFragmentShaderOrderingIntel;
            SupportsGeometryShaderPassthrough = supportsGeometryShaderPassthrough;
            SupportsShaderBallot = supportsShaderBallot;
            SupportsShaderBarrierDivergence = supportsShaderBarrierDivergence;
            SupportsShaderFloat64 = supportsShaderFloat64;
            SupportsShaderNonUniformIndexing = supportsShaderNonUniformIndexing;
            SupportsTextureShadowLod = supportsTextureShadowLod;
            SupportsViewportMask = supportsViewportMask;
        }
    }
}
