using Ryujinx.Graphics.Shader;
using Ryujinx.Graphics.Shader.Translation;
using System;
using System.Buffers.Binary;
using System.Text.Json.Nodes;

static class TextureQuerySizeTest
{
    public static int Run()
    {
        const int headerSize = 0x80;
        byte[] code = new byte[headerSize + 4 * 16];
        BinaryPrimitives.WriteInt32LittleEndian(code, (int)ShaderStage.Fragment << 10);
        BinaryPrimitives.WriteInt32LittleEndian(code.AsSpan(0x48), 1); // Output R0 to color 0, component 0.

        const ulong always = 7UL << 12;
        const ulong noWriteBarrier = 7UL << 46;
        const ulong handle = 17UL | (2UL << 20);
        const ulong movControl = noWriteBarrier | (0xfUL << 8);
        Emit(0, always | 0x802 | (2UL << 16) | (handle << 32), movControl); // MOV R2, handle
        Emit(1, always | 0x802 | (3UL << 16) | (3UL << 32), movControl);     // MOV R3, 3 (mip level)
        Emit(2, always | 0x370 | (2UL << 24), (1UL << 8) | 0xff);           // TXQ R0, R2 (width), write barrier 0
        Emit(3, always | 0x94d, noWriteBarrier | (7UL << 23) | (1UL << 52)); // EXIT, wait for barrier 0

        var accessor = new Accessor(code, new JsonObject { ["stage"] = "ps" }, null) { Glsl = true };
        var options = new TranslationOptions(TargetLanguage.Glsl, TargetApi.OpenGL, TranslationFlags.Ampere);
        string glsl = Translator.CreateContext(0, accessor, options).Translate().Code;

        const string expected = "textureSize(sampler2D(uvec2(uint(17) | (uint(2) << 20), 0u)), 3).r";
        if (!glsl.Contains(expected, StringComparison.Ordinal))
        {
            Console.Error.WriteLine($"texture-query-size: expected {expected}\n{glsl}");
            return 1;
        }

        Console.WriteLine("texture-query-size: bindless Ampere TXQ passed");
        return 0;

        void Emit(int index, ulong low, ulong high)
        {
            int offset = headerSize + index * 16;
            BinaryPrimitives.WriteUInt64LittleEndian(code.AsSpan(offset), low);
            BinaryPrimitives.WriteUInt64LittleEndian(code.AsSpan(offset + 8), high);
        }
    }
}
