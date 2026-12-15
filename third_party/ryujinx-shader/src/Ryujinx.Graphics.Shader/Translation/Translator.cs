using Ryujinx.Graphics.Shader.Decoders;
using Ryujinx.Graphics.Shader.IntermediateRepresentation;
using System;
using System.Collections.Generic;
using System.Linq;
using static Ryujinx.Graphics.Shader.IntermediateRepresentation.OperandHelper;

namespace Ryujinx.Graphics.Shader.Translation
{
    public static class Translator
    {
        private const int ThreadsPerWarp = 32;
        private const int HeaderSize = 0x50;
        private const int AmpereHeaderSize = 0x80;

        internal readonly struct FunctionCode
        {
            public Operation[] Code { get; }

            public FunctionCode(Operation[] code)
            {
                Code = code;
            }
        }

        public static TranslatorContext CreateContext(ulong address, IGpuAccessor gpuAccessor, TranslationOptions options)
        {
            return DecodeShader(address, gpuAccessor, options);
        }

        private static TranslatorContext DecodeShader(ulong address, IGpuAccessor gpuAccessor, TranslationOptions options)
        {
            int localMemorySize;
            ShaderDefinitions definitions;
            DecodedProgram program;
            bool ampere = options.Flags.HasFlag(TranslationFlags.Ampere);
            int headerSize = ampere ? AmpereHeaderSize : HeaderSize;

            if (options.Flags.HasFlag(TranslationFlags.Compute))
            {
                definitions = CreateComputeDefinitions(gpuAccessor);
                localMemorySize = gpuAccessor.QueryComputeLocalMemorySize();

                program = ampere ? Decoder.DecodeAmpere(definitions, gpuAccessor, address) : Decoder.Decode(definitions, gpuAccessor, address);
            }
            else
            {
                ShaderHeader header = new(gpuAccessor, address);

                definitions = CreateGraphicsDefinitions(gpuAccessor, header);
                localMemorySize = GetLocalMemorySize(header);

                program = ampere
                    ? Decoder.DecodeAmpere(definitions, gpuAccessor, address + (ulong)headerSize)
                    : Decoder.Decode(definitions, gpuAccessor, address + (ulong)headerSize);
            }

            ulong maxEndAddress = 0;

            foreach (DecodedFunction function in program)
            {
                foreach (Block block in function.Blocks)
                {
                    if (maxEndAddress < block.EndAddress)
                    {
                        maxEndAddress = block.EndAddress;
                    }
                }
            }

            int size = (int)maxEndAddress + (options.Flags.HasFlag(TranslationFlags.Compute) ? 0 : headerSize);

            return new TranslatorContext(address, size, localMemorySize, definitions, gpuAccessor, options, program);
        }

        private static ShaderDefinitions CreateComputeDefinitions(IGpuAccessor gpuAccessor)
        {
            return new ShaderDefinitions(
                ShaderStage.Compute,
                gpuAccessor.QueryComputeLocalSizeX(),
                gpuAccessor.QueryComputeLocalSizeY(),
                gpuAccessor.QueryComputeLocalSizeZ());
        }

        private static ShaderDefinitions CreateGraphicsDefinitions(IGpuAccessor gpuAccessor, ShaderHeader header)
        {
            TransformFeedbackOutput[] transformFeedbackOutputs = GetTransformFeedbackOutputs(gpuAccessor, out ulong transformFeedbackVecMap);

            ShaderDefinitions definitions = new(
                header.Stage,
                gpuAccessor.QueryGraphicsState(),
                header.Stage == ShaderStage.Geometry && header.GpPassthrough,
                header.ThreadsPerInputPrimitive,
                header.OutputTopology,
                header.MaxOutputVertexCount,
                header.ImapTypes,
                header.OmapTargets,
                header.OmapSampleMask,
                header.OmapDepth,
                gpuAccessor.QueryHostSupportsScaledVertexFormats(),
                transformFeedbackVecMap,
                transformFeedbackOutputs)
            {
                OutputWords = header.OutputWords ?? System.Array.Empty<int>(),
                PerPatchAttributeCount = header.PerPatchAttributeCount,
            };

            definitions.LayerViewportRelative = header.Stage == ShaderStage.Geometry && gpuAccessor.QueryGeometryLayerViewportRelative();

            return definitions;
        }

        internal static TransformFeedbackOutput[] GetTransformFeedbackOutputs(IGpuAccessor gpuAccessor, out ulong transformFeedbackVecMap)
        {
            bool transformFeedbackEnabled =
                gpuAccessor.QueryTransformFeedbackEnabled() &&
                gpuAccessor.QueryHostSupportsTransformFeedback();
            TransformFeedbackOutput[] transformFeedbackOutputs = null;
            transformFeedbackVecMap = 0UL;

            if (transformFeedbackEnabled)
            {
                transformFeedbackOutputs = new TransformFeedbackOutput[0xc0];

                for (int tfbIndex = 0; tfbIndex < 4; tfbIndex++)
                {
                    ReadOnlySpan<byte> locations = gpuAccessor.QueryTransformFeedbackVaryingLocations(tfbIndex);
                    int stride = gpuAccessor.QueryTransformFeedbackStride(tfbIndex);

                    for (int i = 0; i < locations.Length; i++)
                    {
                        byte wordOffset = locations[i];
                        if (wordOffset < 0xc0)
                        {
                            transformFeedbackOutputs[wordOffset] = new TransformFeedbackOutput(tfbIndex, i * 4, stride);
                            transformFeedbackVecMap |= 1UL << (wordOffset / 4);
                        }
                    }
                }
            }

            return transformFeedbackOutputs;
        }

        private static int GetLocalMemorySize(ShaderHeader header)
        {
            return header.ShaderLocalMemoryLowSize + header.ShaderLocalMemoryHighSize + (header.ShaderLocalMemoryCrsSize / ThreadsPerWarp);
        }

        internal static FunctionCode[] EmitShader(
            TranslatorContext translatorContext,
            ResourceManager resourceManager,
            DecodedProgram program,
            bool vertexAsCompute,
            bool initializeOutputs,
            out int initializationOperations)
        {
            initializationOperations = 0;

            bool ampere = translatorContext.Options.Flags.HasFlag(TranslationFlags.Ampere);

            if (!ampere)
            {
                FunctionMatch.RunPass(program);
            }

            foreach (DecodedFunction function in program.Where(x => !x.IsCompilerGenerated).OrderBy(x => x.Address))
            {
                program.AddFunctionAndSetId(function);
            }

            FunctionCode[] functions = new FunctionCode[program.FunctionsWithIdCount];

            for (int index = 0; index < functions.Length; index++)
            {
                EmitterContext context = new(translatorContext, resourceManager, program, vertexAsCompute, index != 0);

                if (initializeOutputs && index == 0)
                {
                    EmitOutputsInitialization(context, translatorContext.AttributeUsage, translatorContext.GpuAccessor, translatorContext.Stage);
                    initializationOperations = context.OperationsCount;
                }

                DecodedFunction function = program.GetFunctionById(index);

                foreach (Block block in function.Blocks)
                {
                    context.CurrBlock = block;

                    context.EnterBlock(block.Address);

                    if (ampere)
                    {
                        EmitOpsAmpere(context, block);
                    }
                    else
                    {
                        EmitOps(context, block);
                    }
                }

                functions[index] = new(context.GetOperations());
            }

            return functions;
        }

        private static void EmitOutputsInitialization(EmitterContext context, AttributeUsage attributeUsage, IGpuAccessor gpuAccessor, ShaderStage stage)
        {
            // Compute has no output attributes, so we
            // don't need to initialize outputs on that stage.
            if (stage == ShaderStage.Compute)
            {
                return;
            }

            if (stage == ShaderStage.Fragment)
            {
                // Fragment is the last stage, so we don't need to
                // initialize outputs unless we're using DSB, in which
                // we need to make sure the ouput has a valid value.
                if (gpuAccessor.QueryGraphicsState().DualSourceBlendEnable)
                {
                    for (int i = 0; i < 4; i++)
                    {
                        context.Store(StorageKind.Output, IoVariable.FragmentOutputColor, null, Const(1), Const(i), ConstF(0));
                    }
                }

                return;
            }

            if (stage == ShaderStage.Vertex)
            {
                InitializeVertexOutputs(context);
            }

            // An emulated passthrough geometry shader draws its primitive unless it writes a viewport mask of 0 (EmitterContext.PrepareForReturn): until it writes one, all viewports
            if (stage == ShaderStage.Geometry && context.TranslatorContext.Definitions.GpPassthrough && context.TranslatorContext.UsesViewportMask &&
                !gpuAccessor.QueryHostSupportsGeometryShaderPassthrough() && gpuAccessor.QueryHostSupportsViewportMask())
            {
                context.Store(StorageKind.Output, IoVariable.ViewportMask, null, Const(0), Const(-1));
            }

            // Ounce2NX: a pass-through shader compiled as one (QueryHostGeometryShaderPassthroughPragma) writes the layer an emulated one
            // writes with each vertex (EmitterContext.PrepareForReturn): 0 when it is relative to the viewport and the shader writes none.
            // The GPU would otherwise forward the layer of the stage before, which may not write one.
            if (stage == ShaderStage.Geometry && context.TranslatorContext.Definitions.GpPassthrough &&
                !gpuAccessor.QueryHostSupportsGeometryShaderPassthrough() && gpuAccessor.QueryHostGeometryShaderPassthroughPragma() &&
                !context.TranslatorContext.UsesRtLayer && context.TranslatorContext.Definitions.LayerViewportRelative &&
                gpuAccessor.QueryHostSupportsViewportMask())
            {
                context.Store(StorageKind.Output, IoVariable.Layer, null, Const(0));
            }

            UInt128 usedAttributes = context.TranslatorContext.AttributeUsage.NextInputAttributesComponents;
            while (usedAttributes != UInt128.Zero)
            {
                int index = (int)UInt128.TrailingZeroCount(usedAttributes);
                int vecIndex = index / 4;

                usedAttributes &= ~(UInt128.One << index);

                // We don't need to initialize passthrough attributes.
                if ((context.TranslatorContext.AttributeUsage.PassthroughAttributes & (1 << vecIndex)) != 0)
                {
                    continue;
                }

                InitializeOutputComponent(context, vecIndex, index & 3, perPatch: false);
            }

            if (context.TranslatorContext.AttributeUsage.NextUsedInputAttributesPerPatch != null)
            {
                foreach (int vecIndex in context.TranslatorContext.AttributeUsage.NextUsedInputAttributesPerPatch.Order())
                {
                    InitializeOutput(context, vecIndex, perPatch: true);
                }
            }

            if (attributeUsage.NextUsesFixedFuncAttributes)
            {
                bool supportsLayerFromVertexOrTess = gpuAccessor.QueryHostSupportsLayerVertexTessellation();
                int fixedStartAttr = supportsLayerFromVertexOrTess ? 0 : 1;

                for (int i = fixedStartAttr; i < fixedStartAttr + 5 + AttributeConsts.TexCoordCount; i++)
                {
                    int index = attributeUsage.GetFreeUserAttribute(isOutput: true, i);
                    if (index < 0)
                    {
                        break;
                    }

                    InitializeOutput(context, index, perPatch: false);
                }
            }

            InitializeUnmappedOutputComponents(context, attributeUsage, stage);
        }

        // nxnative: a shader translated on its own does not know the pixel shader it feeds (nothing calls SetNextStage), so the loop above initializes nothing. The GLSL
        // declares each output it writes as a whole vec4, and uam's output map takes all four components of a declared output, so a component the original never writes
        // reaches the pixel shader as whatever its register held. The original's own header leaves such a component out of its output map (ShaderHeader.OutputWords).
        // Games read them: a vertex shader that writes only w of an output is drawn with a pixel shader that adds xyz of it to its light colour (clouds whose colour
        // changes with the view; that this is the cause is unverified on the console). Those components of the outputs the last vertex-pipeline stage writes start as
        // (0, 0, 0, 1), what the loop above gives outputs the next stage reads; what the Switch 2 returns for them is unverified. Components in the header's map are left
        // to the shader's own stores. A shader with indexed output stores marks every output used, so only the outputs the map touches count. A geometry shader gets the
        // values once, at its start: they cover the first vertex it emits only.
        private static void InitializeUnmappedOutputComponents(EmitterContext context, AttributeUsage attributeUsage, ShaderStage stage)
        {
            ShaderDefinitions definitions = context.TranslatorContext.Definitions;

            if (stage is not (ShaderStage.Vertex or ShaderStage.TessellationEvaluation or ShaderStage.Geometry) ||
                !definitions.LastInVertexPipeline ||
                definitions.GpPassthrough)
            {
                return;
            }

            HashSet<int> mapped = new(definitions.OutputWords);
            int used = attributeUsage.UsedOutputAttributes & ~attributeUsage.PassthroughAttributes;

            for (int location = 0; location < AttributeConsts.UserAttributesCount; location++)
            {
                if ((used & (1 << location)) == 0)
                {
                    continue;
                }

                int baseWord = AttributeConsts.UserAttributeBase + location * 16;

                if (definitions.OaIndexing && !(mapped.Contains(baseWord) || mapped.Contains(baseWord + 4) || mapped.Contains(baseWord + 8) || mapped.Contains(baseWord + 12)))
                {
                    continue;
                }

                for (int c = 0; c < 4; c++)
                {
                    if (!mapped.Contains(baseWord + c * 4))
                    {
                        InitializeOutputComponent(context, location, c, perPatch: false);
                    }
                }
            }
        }

        private static void InitializeVertexOutputs(EmitterContext context)
        {
            for (int c = 0; c < 4; c++)
            {
                context.Store(StorageKind.Output, IoVariable.Position, null, Const(c), ConstF(c == 3 ? 1f : 0f));
            }

            if (context.Program.ClipDistancesWritten != 0)
            {
                for (int i = 0; i < 8; i++)
                {
                    context.Store(StorageKind.Output, IoVariable.ClipDistance, null, Const(i), ConstF(0f));
                }
            }
        }

        private static void InitializeOutput(EmitterContext context, int location, bool perPatch)
        {
            for (int c = 0; c < 4; c++)
            {
                InitializeOutputComponent(context, location, c, perPatch);
            }
        }

        private static void InitializeOutputComponent(EmitterContext context, int location, int c, bool perPatch)
        {
            StorageKind storageKind = perPatch ? StorageKind.OutputPerPatch : StorageKind.Output;

            if (context.TranslatorContext.Definitions.OaIndexing)
            {
                Operand invocationId = null;

                if (context.TranslatorContext.Definitions.Stage == ShaderStage.TessellationControl && !perPatch)
                {
                    invocationId = context.Load(StorageKind.Input, IoVariable.InvocationId);
                }

                int index = location * 4 + c;

                context.Store(storageKind, IoVariable.UserDefined, invocationId, Const(index), ConstF(c == 3 ? 1f : 0f));
            }
            else
            {
                if (context.TranslatorContext.Definitions.Stage == ShaderStage.TessellationControl && !perPatch)
                {
                    Operand invocationId = context.Load(StorageKind.Input, IoVariable.InvocationId);
                    context.Store(storageKind, IoVariable.UserDefined, Const(location), invocationId, Const(c), ConstF(c == 3 ? 1f : 0f));
                }
                else
                {
                    context.Store(storageKind, IoVariable.UserDefined, null, Const(location), Const(c), ConstF(c == 3 ? 1f : 0f));
                }
            }
        }

        // Ampere: the guard is bits 12..15 (a uniform predicate on the uniform datapath); BRA evaluates its guard with its condition itself.
        // Scoreboards: a variable-latency instruction (one that sets a write barrier, control bits 110..113; 7 = none) writes its registers when the result
        // arrives, and the compiler lets later instructions that do not wait on that barrier (wait mask, bits 116..122) read the registers' old values (LDG R2,
        // [R2.64] then LDG R4, [R2.64 + 4] reads the address twice). Such an instruction's writes go to locals that start as the registers' values; they are
        // copied to the registers before the first instruction that waits on the barrier, at DEPBAR, and at the end of the block. A guarded one whose guard is false at issue writes nothing, so the copy
        // keeps what was written meanwhile: Yoshi and the Mysterious Book's local lights take EXP2 R17 under P4 and write R17 themselves under !P4 before the wait, and the stale value's copy (a squared
        // distance, for the light's falloff) overexposed the scene.
        private static void EmitOpsAmpere(EmitterContext context, Block block)
        {
            List<(Register Reg, Operand Value, Operand Guard)>[] pending = new List<(Register, Operand, Operand)>[7];
            int shadows = 0;
            Stack<int> freeShadows = new();

            void Commit(int barrier)
            {
                if (pending[barrier] != null)
                {
                    foreach ((Register reg, Operand value, Operand guard) in pending[barrier])
                    {
                        if (guard != null)
                        {
                            Operand skip = Label();

                            context.BranchIfFalse(skip, context.ICompareNotEqual(guard, Const(0)));
                            context.Copy(Register(reg), value);
                            context.MarkLabel(skip);
                            freeShadows.Push(guard.GetRegister().Index);
                        }
                        else
                        {
                            context.Copy(Register(reg), value);
                        }

                        freeShadows.Push(value.GetRegister().Index);
                    }

                    pending[barrier] = null;
                }
            }

            void CommitAll()
            {
                for (int b = 0; b < pending.Length; b++)
                {
                    Commit(b);
                }
            }

            // An if-block of a predicated instruction stays open for the following ones with the same guard: one test and one block
            // instead of one per instruction (the GLSL had a copy of every written value between the blocks, and uam tested the
            // predicate again for each). Only for instructions without deferred writes, while no barrier commit falls in between
            // (those copies run unconditionally) and until an instruction writes the guard itself.
            Operand openLbl = null;
            Register openGuard = default;
            bool openInv = false;

            void CloseOpen()
            {
                if (openLbl != null)
                {
                    context.MarkLabel(openLbl);
                    openLbl = null;
                }
            }

            bool WritesRegister(int start, Register reg)
            {
                for (int i = start; i < context.OperationsCount; i++)
                {
                    Operation operation = context.GetOperation(i);

                    for (int d = 0; d < operation.DestsCount; d++)
                    {
                        Operand dest = operation.GetDest(d);

                        if (dest != null && dest.Type == OperandType.Register && dest.GetRegister().Equals(reg))
                        {
                            return true;
                        }
                    }
                }

                return false;
            }

            for (int opIndex = 0; opIndex < block.OpCodes.Count; opIndex++)
            {
                InstOp op = block.OpCodes[opIndex];
                AmpereOp a = new(op);
                int wait = a.Bits(116, 122);
                int writeBarrier = a.Bits(110, 113);

                bool commits = a.Opcode == 0x91a || op.Props.HasFlag(InstProps.Bra);

                for (int b = 0; b < 6; b++)
                {
                    if ((wait & (1 << b)) != 0 && pending[b] != null && pending[b].Count != 0)
                    {
                        commits = true;
                    }
                }

                RegisterType guardType = Instructions.AmpereTable.HasUniformGuard(a.Opcode) ? RegisterType.UniformPredicate : RegisterType.Predicate;
                bool joins = openLbl != null &&
                    !commits &&
                    writeBarrier >= 6 &&
                    a.Pred != RegisterConsts.PredicateTrueIndex &&
                    a.Opcode != Instructions.AmpereOpcodes.Bra &&
                    a.PredInv == openInv &&
                    new Register(a.Pred, guardType).Equals(openGuard);

                if (!joins)
                {
                    CloseOpen();
                }

                for (int b = 0; b < 6; b++)
                {
                    if ((wait & (1 << b)) != 0)
                    {
                        Commit(b);
                    }
                }

                if (a.Opcode == 0x91a || op.Props.HasFlag(InstProps.Bra))
                {
                    CommitAll();
                }

                if (context.TranslatorContext.Options.Flags.HasFlag(TranslationFlags.DebugMode))
                {
                    context.Add(new CommentNode($"0x{op.Address:X6}: 0x{op.RawOpCodeHi:X16}{op.RawOpCode:X16} {op.Name}"));
                }

                if (a.Pred == RegisterConsts.PredicateTrueIndex && a.PredInv)
                {
                    continue;
                }

                int opStart = context.OperationsCount;

                Operand predSkipLbl = null;
                Operand guardPred = null;

                if (joins)
                {
                    guardPred = Register(a.Pred, guardType);
                }
                else if (a.Pred != RegisterConsts.PredicateTrueIndex && a.Opcode != Instructions.AmpereOpcodes.Bra)
                {
                    Operand label;

                    // The next block only when nothing waits for the end of this one's commits
                    if (opIndex == block.OpCodes.Count - 1 && block.HasNext() && writeBarrier >= 6 && Array.TrueForAll(pending, list => list == null || list.Count == 0))
                    {
                        label = context.GetLabel(block.Successors[0].Address);
                    }
                    else
                    {
                        label = Label();

                        predSkipLbl = label;
                    }

                    RegisterType predType = Instructions.AmpereTable.HasUniformGuard(a.Opcode) ? RegisterType.UniformPredicate : RegisterType.Predicate;
                    Operand pred = Register(a.Pred, predType);

                    guardPred = pred;

                    if (a.PredInv)
                    {
                        context.BranchIfTrue(label, pred);
                    }
                    else
                    {
                        context.BranchIfFalse(label, pred);
                    }
                }

                context.CurrOp = op;

                op.Emitter?.Invoke(context);

                bool staysOpen = (predSkipLbl != null || joins) &&
                    writeBarrier >= 6 &&
                    !commits &&
                    opIndex != block.OpCodes.Count - 1 &&
                    !WritesRegister(opStart, new Register(a.Pred, guardType));

                if (predSkipLbl != null)
                {
                    if (staysOpen)
                    {
                        openLbl = predSkipLbl;
                        openGuard = new Register(a.Pred, guardType);
                        openInv = a.PredInv;
                    }
                    else
                    {
                        context.MarkLabel(predSkipLbl);
                    }
                }
                else if (joins && !staysOpen)
                {
                    CloseOpen();
                }

                if (writeBarrier < 6 && !op.Props.HasFlag(InstProps.Bra))
                {
                    DeferAmpereWrites(context, opStart, pending, writeBarrier, ref shadows, freeShadows, guardPred, a.PredInv);
                }
            }

            CloseOpen();
            CommitAll();
        }

        // The registers written by the operations from opStart on become shadow registers (every use in the range too), each first set to the register's value
        private static void DeferAmpereWrites(
            EmitterContext context,
            int opStart,
            List<(Register Reg, Operand Value, Operand Guard)>[] pendingAll,
            int barrier,
            ref int shadows,
            Stack<int> freeShadows,
            Operand guardPred,
            bool guardInv)
        {
            List<(Register Reg, Operand Value, Operand Guard)> pending = pendingAll[barrier] ??= [];

            int end = context.OperationsCount;
            Dictionary<Register, Operand> locals = new();

            for (int i = opStart; i < end; i++)
            {
                Operation operation = context.GetOperation(i);

                for (int d = 0; d < operation.DestsCount; d++)
                {
                    Operand dest = operation.GetDest(d);

                    if (dest != null && dest.Type == OperandType.Register && !locals.ContainsKey(dest.GetRegister()))
                    {
                        if (freeShadows.Count == 0 && shadows == RegisterConsts.ShadowsCount)
                        {
                            throw new InvalidOperationException("Ampere: more deferred register writes pending at once than shadow registers");
                        }

                        locals[dest.GetRegister()] = Register(freeShadows.Count != 0 ? freeShadows.Pop() : shadows++, RegisterType.Shadow);
                    }
                }
            }

            if (locals.Count == 0)
            {
                return;
            }

            for (int i = opStart; i < end; i++)
            {
                Operation operation = context.GetOperation(i);

                for (int d = 0; d < operation.DestsCount; d++)
                {
                    Operand dest = operation.GetDest(d);

                    if (dest != null && dest.Type == OperandType.Register && locals.TryGetValue(dest.GetRegister(), out Operand local))
                    {
                        operation.SetDest(d, local);
                    }
                }

                for (int s = 0; s < operation.SourcesCount; s++)
                {
                    Operand src = operation.GetSource(s);

                    if (src != null && src.Type == OperandType.Register && locals.TryGetValue(src.GetRegister(), out Operand local))
                    {
                        operation.SetSource(s, local);
                    }
                }
            }

            int at = opStart;

            foreach ((Register reg, Operand local) in locals)
            {
                context.InsertOperation(at++, new Operation(Instruction.Copy, local, Register(reg)));

                Operand guard = null;

                if (guardPred != null)
                {
                    if (freeShadows.Count == 0 && shadows == RegisterConsts.ShadowsCount)
                    {
                        throw new InvalidOperationException("Ampere: more deferred register writes pending at once than shadow registers");
                    }

                    // The guard as it is at issue, as a nonzero word (a float's bits, which the conditional select keeps), not 1: a denormal could be flushed
                    guard = Register(freeShadows.Count != 0 ? freeShadows.Pop() : shadows++, RegisterType.Shadow);
                    context.InsertOperation(at++, new Operation(Instruction.ConditionalSelect, guard, guardPred, Const(guardInv ? 0 : 0x3f800000), Const(guardInv ? 0x3f800000 : 0)));
                }
                else
                {
                    // A register written again before its earlier deferred write landed: the later write wins, the earlier shadow is free. A guarded later write may not happen, so the earlier one stays
                    foreach (List<(Register Reg, Operand Value, Operand Guard)> list in pendingAll)
                    {
                        if (list == null)
                        {
                            continue;
                        }

                        foreach ((Register r, Operand v, Operand g) in list.FindAll(p => p.Reg.Equals(reg)))
                        {
                            freeShadows.Push(v.GetRegister().Index);

                            if (g != null)
                            {
                                freeShadows.Push(g.GetRegister().Index);
                            }
                        }

                        list.RemoveAll(p => p.Reg.Equals(reg));
                    }
                }

                pending.Add((reg, local, guard));
            }
        }

        private static void EmitOps(EmitterContext context, Block block)
        {
            for (int opIndex = 0; opIndex < block.OpCodes.Count; opIndex++)
            {
                InstOp op = block.OpCodes[opIndex];

                if (context.TranslatorContext.Options.Flags.HasFlag(TranslationFlags.DebugMode))
                {
                    string instName;

                    if (op.Emitter != null)
                    {
                        instName = op.Name.ToString();
                    }
                    else
                    {
                        instName = "???";

                        context.TranslatorContext.GpuAccessor.Log($"Invalid instruction at 0x{op.Address:X6} (0x{op.RawOpCode:X16}).");
                    }

                    string dbgComment = $"0x{op.Address:X6}: 0x{op.RawOpCode:X16} {instName}";

                    context.Add(new CommentNode(dbgComment));
                }

                InstConditional opConditional = new(op.RawOpCode);

                bool noPred = op.Props.HasFlag(InstProps.NoPred);
                if (!noPred && opConditional.Pred == RegisterConsts.PredicateTrueIndex && opConditional.PredInv)
                {
                    continue;
                }

                Operand predSkipLbl = null;

                if (Decoder.IsPopBranch(op.Name))
                {
                    // If the instruction is a SYNC or BRK instruction with only one
                    // possible target address, then the instruction is basically
                    // just a simple branch, we can generate code similar to branch
                    // instructions, with the condition check on the branch itself.
                    noPred = block.SyncTargets.Count <= 1;
                }
                else if (op.Name == InstName.Bra)
                {
                    noPred = true;
                }

                if (!(opConditional.Pred == RegisterConsts.PredicateTrueIndex || noPred))
                {
                    Operand label;

                    if (opIndex == block.OpCodes.Count - 1 && block.HasNext())
                    {
                        label = context.GetLabel(block.Successors[0].Address);
                    }
                    else
                    {
                        label = Label();

                        predSkipLbl = label;
                    }

                    Operand pred = Register(opConditional.Pred, RegisterType.Predicate);

                    if (opConditional.PredInv)
                    {
                        context.BranchIfTrue(label, pred);
                    }
                    else
                    {
                        context.BranchIfFalse(label, pred);
                    }
                }

                context.CurrOp = op;

                op.Emitter?.Invoke(context);

                if (predSkipLbl != null)
                {
                    context.MarkLabel(predSkipLbl);
                }
            }
        }
    }
}
