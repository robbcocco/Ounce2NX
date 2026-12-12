"""Reads the runtime's NSO (build/o2n-game.nso) for the build and pack scripts:
its segments, and whether it was built with the stock uam."""

# The runtime says this when built with the stock uam (app/Makefile builds
# its upscaler shaders with external/bin/o2n-uam only when that exists).
STOCK_UAM_TEXT = b"built without Ounce2NX's uam"


def lz4_block(src, size):
    """An LZ4 block, decompressed (the NSO's segments; stdlib only)."""
    dst = bytearray()
    i, n = 0, len(src)
    while i < n:
        tok = src[i]
        i += 1
        lit = tok >> 4
        if lit == 15:
            while True:
                b = src[i]
                i += 1
                lit += b
                if b != 255:
                    break
        dst += src[i:i + lit]
        i += lit
        if i >= n:
            break
        off = src[i] | src[i + 1] << 8
        i += 2
        ml = tok & 15
        if ml == 15:
            while True:
                b = src[i]
                i += 1
                ml += b
                if b != 255:
                    break
        ml += 4
        start = len(dst) - off
        if off <= 0 or start < 0:
            raise ValueError("bad LZ4 offset")
        if off >= ml:
            dst += dst[start:start + ml]
        else:
            for k in range(ml):
                dst.append(dst[start + k])
    if len(dst) != size:
        raise ValueError("LZ4 block of the wrong size")
    return bytes(dst)


def nso_segments(path):
    """The text, ro and data segments of an NSO, decompressed."""
    with open(path, "rb") as f:
        d = f.read()
    if d[:4] != b"NSO0" or len(d) < 0x100:
        raise ValueError("not an NSO")
    flags = int.from_bytes(d[0xc:0x10], "little")
    out = b""
    for s in range(3):
        off = int.from_bytes(d[0x10 + 0x10 * s:0x14 + 0x10 * s], "little")
        size = int.from_bytes(d[0x18 + 0x10 * s:0x1c + 0x10 * s], "little")
        csize = int.from_bytes(d[0x60 + 4 * s:0x64 + 4 * s], "little")
        seg = d[off:off + csize]
        out += lz4_block(seg, size) if flags & (1 << s) else seg
    return out


def built_with_stock_uam(path):
    """True when the runtime at path was built without Ounce2NX's uam: its
    present upscalers, the scene FXAA and the DLSS stand-in's filter are off.
    Raises OSError or ValueError when the file cannot be read as an NSO."""
    try:
        return STOCK_UAM_TEXT in nso_segments(path)
    except IndexError as e:
        raise ValueError("truncated NSO") from e
