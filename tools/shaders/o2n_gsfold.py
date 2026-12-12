"""Folds of pass-through geometry shaders (include/o2n/gsfold.h): each
shader's recipe for its viewport mask and layer, read from its translated
GLSL, and the table the runtime reads next to the shader pack.

usage: o2n_gsfold.py <out shaders.gsfold> <glsl dir> [<glsl dir> ...]
       o2n_gsfold.py --update <shaders.gsfold> <glsl dir> [...]
       o2n_gsfold.py --show <key>.glsl[.gz] [...]

Each <glsl dir> is the glsl/ folder of a pack build (o2n_shbuild.py). Every
<key>.json there with "gs_passthrough": true has its <key>.glsl.gz (or
<key>.glsl) read. The table holds the shaders whose recipe was found, the
others keep their geometry stage on the console; a line on stderr says why
for each. --update keeps the entries of a table there already for shaders
the folders do not have (o2n_shbuild.py --pack, whose work dir may hold only
some of the game's shaders). --show prints each file's recipe, or why it has
none.

A recipe is found when the shader, as the translator wrote it, does only
this: works out the viewport mask and the layer from constants and uniform
buffers (gp_c<bank>), with integer arithmetic, bit casts and float to
integer conversions; optionally tests that the mask is not 0; and emits the
3 vertices of its input triangle unchanged, with the same mask and layer
for each. Anything else (a value read from a vertex, a texture, a branch on
something else, a write of the viewport index, a function this file does not
know) gives no recipe, and the real geometry stage stays.
"""

import gzip
import json
import os
import re
import struct
import sys

GSFOLD_MAGIC = b"O2NGSFD1"  # O2N_GSFOLD_MAGIC
GSFOLD_NAME = "shaders.gsfold"  # O2N_GSFOLD_NAME
GSFOLD_CODE = 112  # O2N_GSFOLD_CODE
GSFOLD_STACK = 8  # O2N_GSFOLD_STACK
GSFOLD_BANKS = 18  # O2N_GSFOLD_BANKS
GSFOLD_MAX = 4096  # O2N_GSFOLD_MAX
FLAG_MASK, FLAG_LAYER, FLAG_RELATIVE = 1, 2, 4
ENTRY = struct.Struct("<QBBB5s112s")
assert ENTRY.size == 128

# Steps (O2N_GSF_*)
CONST, LOAD, ADD, SUB, MUL, SHL, SHR, SAR, AND, OR, XOR, F2I, F2U = range(1, 14)
BINARY = {"+": ADD, "-": SUB, "*": MUL, "<<": SHL, "&": AND, "|": OR, "^": XOR}
M32 = 0xFFFFFFFF


class NoRecipe(Exception):
    """The shader keeps its geometry stage; the message says why."""


# --- the values ---------------------------------------------------------------
#
# A value is a tuple: ("const", word), ("load", bank, offset value),
# (step, a, b) for the integer steps, ("f2i", x), ("f2u", x), ("trunc", x)
# (only for int() and uint() to take), and ("input", what) for anything
# read from a vertex (it may be copied to an output, never computed with).
# Its type goes beside it: "int", "uint", "float" or "bool".


def const(v):
    return ("const", v & M32)


def is_const(v):
    return v[0] == "const"


def binary(step, a, b):
    if is_const(a) and is_const(b):
        x, y = a[1], b[1]
        if step in (SHL, SHR, SAR) and y >= 32:
            raise NoRecipe("a shift by %d" % y)
        if step == ADD:
            return const(x + y)
        if step == SUB:
            return const(x - y)
        if step == MUL:
            return const(x * y)
        if step == SHL:
            return const(x << y)
        if step == SHR:
            return const(x >> y)
        if step == SAR:
            return const((x - (1 << 32) if x & 0x80000000 else x) >> y)
        if step == AND:
            return const(x & y)
        if step == OR:
            return const(x | y)
        return const(x ^ y)
    return (step, a, b)


def check_value(v, what):
    """A value made of constants and uniform buffers only."""
    if v[0] == "input":
        raise NoRecipe("the %s comes from a vertex (%s)" % (what, v[1]))
    if v[0] == "trunc":
        raise NoRecipe("the %s uses trunc() other than inside int() or uint()" % what)
    for x in v[1:]:
        if isinstance(x, tuple):
            check_value(x, what)


# --- tokens and expressions ---------------------------------------------------

TOKEN = re.compile(r"\s*(?:(0[xX][0-9a-fA-F]+[uU]?|[0-9]+\.[0-9]*(?:[eE][-+]?[0-9]+)?[fF]?|"
                   r"[0-9]+[eE][-+]?[0-9]+[fF]?|[0-9]+[uU]?)|([A-Za-z_][A-Za-z0-9_]*)|"
                   r"(<<|>>|==|!=|<=|>=|&&|\|\||[-+*/%&|^~!<>=(){}\[\].,;?:]))")


def tokens(text):
    out, pos = [], 0
    text = re.sub(r"//[^\n]*|/\*.*?\*/", " ", text, flags=re.S)
    while True:
        while pos < len(text) and text[pos].isspace():
            pos += 1
        if pos >= len(text):
            return out
        m = TOKEN.match(text, pos)
        if not m:
            raise NoRecipe("text the reader does not know at %r" % text[pos:pos + 20])
        out.append(m.group(1) or m.group(2) or m.group(3))
        pos = m.end()


def number(tok):
    """A literal: its value and type."""
    t = tok.lower()
    if t.startswith("0x"):
        return const(int(t.rstrip("u"), 16)), "uint" if t.endswith("u") else "int"
    if "." in t or "e" in t:
        return const(struct.unpack("<I", struct.pack("<f", float(t.rstrip("f"))))[0]), "float"
    return const(int(t.rstrip("u"))), "uint" if t.endswith("u") else "int"


BUFFER = re.compile(r"gp_c([0-9]+)$")
COMPONENT = {"x": 0, "y": 1, "z": 2, "w": 3}


class Reader:
    """Reads main() of a translated geometry shader, statement by statement,
    keeping what each name holds."""

    def __init__(self, toks):
        self.t = toks
        self.i = 0
        self.env = {}  # temp name -> (value, type)
        self.decl = {}  # temp name -> declared type
        self.mask = None  # (value, type) written to gl_ViewportMask[0]
        self.layer = None
        self.emits = []  # (mask, layer, outputs written, vertex read) at each EmitVertex
        self.written = {}  # output -> the vertex its value came from, since the last emit
        self.ended = False

    # -- token helpers
    def peek(self, k=0):
        return self.t[self.i + k] if self.i + k < len(self.t) else None

    def take(self, want=None):
        tok = self.peek()
        if tok is None or (want is not None and tok != want):
            raise NoRecipe("expected %r, found %r" % (want, tok))
        self.i += 1
        return tok

    # -- expressions (C precedence)
    def expr(self):
        return self.bitor()

    def bitor(self):
        a = self.bitxor()
        while self.peek() == "|":
            self.take()
            a = self.arith("|", a, self.bitxor())
        return a

    def bitxor(self):
        a = self.bitand()
        while self.peek() == "^":
            self.take()
            a = self.arith("^", a, self.bitand())
        return a

    def bitand(self):
        a = self.equality()
        while self.peek() == "&":
            self.take()
            a = self.arith("&", a, self.equality())
        return a

    def equality(self):
        a = self.shift()
        while self.peek() in ("==", "!="):
            op = self.take()
            b = self.shift()
            # Only "x == 0" and "x != 0", for the mask test.
            if b[0] != const(0):
                raise NoRecipe("a comparison with something other than 0")
            a = (("ne0" if op == "!=" else "eq0", a[0]), "bool")
        return a

    def shift(self):
        a = self.additive()
        while self.peek() in ("<<", ">>"):
            op = self.take()
            a = self.arith(op, a, self.additive())
        return a

    def additive(self):
        a = self.multiplicative()
        while self.peek() in ("+", "-"):
            op = self.take()
            a = self.arith(op, a, self.multiplicative())
        return a

    def multiplicative(self):
        a = self.unary()
        while self.peek() in ("*", "/", "%"):
            op = self.take()
            if op != "*":
                raise NoRecipe("a division")
            a = self.arith("*", a, self.unary())
        return a

    def unary(self):
        tok = self.peek()
        if tok == "-":
            self.take()
            v, t = self.unary()
            self.integer(t, "negation")
            return binary(SUB, const(0), v), t
        if tok == "~":
            self.take()
            v, t = self.unary()
            self.integer(t, "~")
            return binary(XOR, v, const(M32)), t
        if tok == "!":
            self.take()
            v, t = self.unary()
            if t != "bool":
                raise NoRecipe("! of a number")
            kind = {"eq0": "ne0", "ne0": "eq0"}.get(v[0])
            if not kind:
                raise NoRecipe("! of a condition the reader does not know")
            return (kind, v[1]), "bool"
        return self.postfix()

    @staticmethod
    def integer(t, what):
        if t not in ("int", "uint"):
            raise NoRecipe("%s of a %s" % (what, t))

    def arith(self, op, a, b):
        (va, ta), (vb, tb) = a, b
        self.integer(ta, op)
        self.integer(tb, op)
        if op in ("<<", ">>"):
            step = SHL if op == "<<" else (SHR if ta == "uint" else SAR)
            return binary(step, va, vb), ta
        if ta != tb:
            raise NoRecipe("%s of an int and a uint" % op)
        return binary(BINARY[op], va, vb), ta

    def postfix(self):
        tok = self.take()
        if tok == "(":
            v = self.expr()
            self.take(")")
            return v
        if tok[0].isdigit():
            return number(tok)
        if self.peek() == "(":
            return self.call(tok)
        m = BUFFER.match(tok)
        if m:
            return self.buffer(int(m.group(1)))
        if tok == "gl_ViewportMask":
            self.take("[")
            if self.take() != "0":
                raise NoRecipe("gl_ViewportMask past [0]")
            self.take("]")
            if self.mask is None:
                raise NoRecipe("the mask read before it is written")
            return self.mask
        if tok == "gl_Layer":
            if self.layer is None:
                raise NoRecipe("the layer read before it is written")
            return self.layer
        if tok in self.env:
            return self.env[tok]
        if tok in ("gl_in", "in_attr0") or tok.startswith("in_attr"):
            return self.vertex_read(tok)
        raise NoRecipe("%s is read" % tok)

    def vertex_read(self, tok):
        """gl_in[v].gl_Position.c or in_attrN[v].c: a vertex's input."""
        self.take("[")
        v = self.take()
        self.take("]")
        self.take(".")
        name = self.take()
        if tok == "gl_in":
            if name != "gl_Position":
                raise NoRecipe("gl_in[].%s is read" % name)
            self.take(".")
            name = "gl_Position." + self.take()
        else:
            name = tok + "." + name
        if not v.isdigit():
            raise NoRecipe("a vertex index that is not a number")
        return ("input", "%s of vertex %s" % (name, v)), "float"

    def buffer(self, bank):
        """gp_c<bank>.data[i].c or gp_c<bank>.data[i][j]: a word of a
        uniform buffer, as a float."""
        if bank >= GSFOLD_BANKS:
            raise NoRecipe("constant bank %d" % bank)
        self.take(".")
        self.take("data")
        self.take("[")
        iv, it = self.expr()
        self.take("]")
        self.integer(it, "an index")
        if self.peek() == ".":
            self.take()
            c = self.take()
            if c not in COMPONENT:
                raise NoRecipe("component %s" % c)
            off = binary(ADD, binary(SHL, iv, const(4)), const(4 * COMPONENT[c]))
        else:
            self.take("[")
            jv, jt = self.expr()
            self.take("]")
            self.integer(jt, "an index")
            off = self.vec4_word(iv, jv)
        check_value(off, "uniform buffer offset")
        return ("load", bank, off), "float"

    @staticmethod
    def vec4_word(iv, jv):
        """The byte offset of data[i][j], j a component 0 to 3: the
        translator's data[int(x >> 2)][int(x) & 3] is word x."""
        if is_const(jv):
            if jv[1] > 3:
                raise NoRecipe("component %d" % jv[1])
            return binary(ADD, binary(SHL, iv, const(4)), const(4 * jv[1]))
        if jv[0] == AND and jv[2] == const(3):
            x = jv[1]
            if iv[0] in (SHR, SAR) and iv[2] == const(2) and iv[1] == x:
                return binary(SHL, x, const(2))
            return binary(ADD, binary(SHL, iv, const(4)), binary(SHL, jv, const(2)))
        raise NoRecipe("a component index that may pass 3")

    CALLS = ("floatBitsToInt", "floatBitsToUint", "intBitsToFloat", "uintBitsToFloat", "int", "uint",
             "trunc")

    def call(self, name):
        if name not in self.CALLS:
            raise NoRecipe("%s() is called" % name)
        self.take("(")
        args = [self.expr()]
        while self.peek() == ",":
            self.take()
            args.append(self.expr())
        self.take(")")
        if len(args) != 1:
            raise NoRecipe("%s() with %d arguments" % (name, len(args)))
        (v, t), = args
        if name in ("floatBitsToInt", "floatBitsToUint"):
            if t != "float":
                raise NoRecipe("%s() of a %s" % (name, t))
            return v, "int" if name == "floatBitsToInt" else "uint"
        if name in ("intBitsToFloat", "uintBitsToFloat"):
            self.integer(t, name + "()")
            return v, "float"
        if name in ("int", "uint"):
            if t == "float":
                if v[0] == "trunc":
                    v = v[1]
                return ((("f2i" if name == "int" else "f2u"), v)), name
            self.integer(t, name + "()")
            return v, name
        if name == "trunc" and t == "float":
            return ("trunc", v), "float"
        raise NoRecipe("%s() is called" % name)

    # -- statements
    def statements(self, inside_if=False):
        while self.peek() is not None and self.peek() != "}":
            self.statement(inside_if)

    def statement(self, inside_if):
        tok = self.peek()
        if self.ended and tok != "return":
            raise NoRecipe("statements after EndPrimitive()")
        if tok == "precise":
            self.take()
            tok = self.peek()
        if tok in ("float", "int", "uint", "bool"):
            self.take()
            name = self.take()
            self.take(";")
            self.decl[name] = tok
            return
        if tok == "return":
            self.take()
            self.take(";")
            if self.peek() is not None and self.peek() != "}":
                raise NoRecipe("statements after return")
            return
        if tok == "if":
            if inside_if:
                raise NoRecipe("an if inside an if")
            self.take()
            self.take("(")
            cond, ct = self.expr()
            self.take(")")
            if ct != "bool" or cond[0] != "ne0" or self.mask is None or cond[1] != self.mask[0]:
                raise NoRecipe("an if that is not \"the mask is not 0\"")
            self.take("{")
            self.statements(True)
            self.take("}")
            if self.peek() == "else":
                raise NoRecipe("an else")
            return
        if tok in ("EmitVertex", "EndPrimitive"):
            self.take()
            self.take("(")
            self.take(")")
            self.take(";")
            if tok == "EmitVertex":
                self.emit()
            else:
                self.ended = True
            return
        self.assignment()

    def assignment(self):
        name = self.take()
        if name == "gl_ViewportMask":
            self.take("[")
            if self.take() != "0":
                raise NoRecipe("gl_ViewportMask past [0]")
            self.take("]")
            self.take("=")
            v, t = self.expr()
            self.integer(t, "the mask")
            self.mask = (v, t)
        elif name == "gl_Layer":
            self.take("=")
            v, t = self.expr()
            self.integer(t, "the layer")
            self.layer = (v, t)
        elif name == "gl_Position" or re.fullmatch(r"out_attr[0-9]+", name):
            self.take(".")
            comp = self.take()
            out = name + "." + comp
            src = ("gl_Position" if name == "gl_Position" else "in_attr" + name[8:]) + "." + comp
            self.take("=")
            v, _ = self.expr()
            if v[0] != "input" or not v[1].startswith(src + " of vertex "):
                raise NoRecipe("%s is not a copy of %s" % (out, src))
            self.written[out] = int(v[1].rsplit(" ", 1)[1])
        elif name in self.decl:
            self.take("=")
            self.env[name] = self.expr()
        else:
            raise NoRecipe("%s is written" % name)
        self.take(";")

    def emit(self):
        n = len(self.emits)
        if n >= 3:
            raise NoRecipe("more than 3 vertices")
        if any(v != n for v in self.written.values()):
            raise NoRecipe("vertex %d copies another vertex's input" % n)
        if not all("gl_Position." + c in self.written for c in "xyzw"):
            raise NoRecipe("vertex %d without its position" % n)
        self.emits.append((self.mask, self.layer, frozenset(self.written)))
        self.written = {}


def recipe(glsl, meta=None):
    """The fold of one translated geometry shader: (flags, mask value,
    layer value). Raises NoRecipe."""
    if meta is not None:
        if not meta.get("gs_passthrough"):
            raise NoRecipe("not a pass-through geometry shader")
        if meta.get("gs_input") != "triangles":
            raise NoRecipe("its input is %s" % meta.get("gs_input"))
    head, sep, body = glsl.partition("void main()")
    if not sep:
        raise NoRecipe("no main()")
    if not re.search(r"layout\s*\(\s*invocations\s*=\s*1\s*,\s*triangles\s*\)\s*in\s*;", head):
        raise NoRecipe("not one invocation of a triangle")
    if not re.search(r"layout\s*\(\s*triangle_strip\s*,\s*max_vertices\s*=\s*3\s*\)\s*out\s*;", head):
        raise NoRecipe("not a strip of 3 vertices out")
    relative = re.search(r"layout\s*\(\s*viewport_relative\s*\)\s*out\s+(?:highp\s+)?int\s+gl_Layer\s*;",
                         head) is not None
    if meta is not None and bool(meta.get("gs_viewport_relative")) != relative:
        raise NoRecipe("its build data and its GLSL disagree on the relative layer")
    if re.search(r"\bgl_ViewportIndex\b|\bgl_PrimitiveID\b|\bgl_InvocationID\b", body):
        raise NoRecipe("it uses the viewport index, primitive or invocation")
    r = Reader(tokens(body))
    r.take("{")
    r.statements()
    r.take("}")
    if r.peek() is not None:
        raise NoRecipe("text after main()")
    if len(r.emits) != 3:
        raise NoRecipe("%d vertices" % len(r.emits))
    if not r.ended:
        raise NoRecipe("no EndPrimitive()")
    mask, layer, outs = r.emits[0]
    for m, l, o in r.emits[1:]:
        if m != mask or l != layer:
            raise NoRecipe("the vertices have other masks or layers")
        if o != outs:
            raise NoRecipe("the vertices copy other outputs")
    if mask is None and layer is None:
        raise NoRecipe("it writes neither a mask nor a layer")
    flags = (FLAG_MASK if mask else 0) | (FLAG_LAYER if layer else 0) | (FLAG_RELATIVE if relative else 0)
    if mask:
        check_value(mask[0], "mask")
    if layer:
        check_value(layer[0], "layer")
    return flags, mask[0] if mask else None, layer[0] if layer else None


# --- code ---------------------------------------------------------------------

def compile_value(v):
    """Stack code for a value, and the most words it puts on the stack."""
    kind = v[0]
    if kind == "const":
        return bytes([CONST]) + struct.pack("<I", v[1]), 1
    if kind == "load":
        code, depth = compile_value(v[2])
        return code + bytes([LOAD, v[1]]), depth
    if kind in ("f2i", "f2u"):
        code, depth = compile_value(v[1])
        return code + bytes([F2I if kind == "f2i" else F2U]), depth
    if isinstance(kind, int):
        ca, da = compile_value(v[1])
        cb, db = compile_value(v[2])
        return ca + cb + bytes([kind]), max(da, db + 1)
    raise NoRecipe("a value the code cannot hold (%s)" % kind)


def entry(key, flags, mask, layer):
    """One table entry's bytes. Raises NoRecipe when the code is too long."""
    cm, dm = compile_value(mask) if mask else (b"", 0)
    cl, dl = compile_value(layer) if layer else (b"", 0)
    if len(cm) + len(cl) > GSFOLD_CODE:
        raise NoRecipe("its code is %d bytes, more than %d" % (len(cm) + len(cl), GSFOLD_CODE))
    if max(dm, dl) > GSFOLD_STACK:
        raise NoRecipe("its code needs %d words of stack" % max(dm, dl))
    return ENTRY.pack(key, flags, len(cm), len(cl), b"", (cm + cl).ljust(GSFOLD_CODE, b"\0"))


def run(code, read):
    """The runtime's machine (src/common/gsfold.c), for the tests: the word
    it leaves, or None."""
    st, i = [], 0
    while i < len(code):
        op = code[i]
        i += 1
        if op == CONST:
            if len(code) - i < 4 or len(st) >= GSFOLD_STACK:
                return None
            st.append(struct.unpack_from("<I", code, i)[0])
            i += 4
        elif op == LOAD:
            if len(code) - i < 1 or not st or code[i] >= GSFOLD_BANKS:
                return None
            w = read(code[i], st[-1])
            i += 1
            if w is None:
                return None
            st[-1] = w
        elif op in (F2I, F2U):
            if not st:
                return None
            f = struct.unpack("<f", struct.pack("<I", st[-1]))[0]
            if f != f:
                return None
            if op == F2I and -2147483648.0 <= f < 2147483648.0:
                st[-1] = int(f) & M32
            elif op == F2U and -1.0 < f < 4294967296.0:
                st[-1] = int(f)
            else:
                return None
        elif ADD <= op <= XOR:
            if len(st) < 2:
                return None
            b, a = st.pop(), st.pop()
            if op in (SHL, SHR, SAR) and b >= 32:
                return None
            st.append({ADD: a + b, SUB: a - b, MUL: a * b, SHL: a << b, SHR: a >> b,
                       SAR: (a - (1 << 32) if a & 0x80000000 else a) >> b, AND: a & b,
                       OR: a | b, XOR: a ^ b}[op] & M32)
        else:
            return None
    return st[0] if len(st) == 1 else None


def show_value(v):
    kind = v[0]
    if kind == "const":
        return "0x%x" % v[1]
    if kind == "load":
        return "c%d[%s]" % (v[1], show_value(v[2]))
    if kind in ("f2i", "f2u"):
        return "%s(%s)" % ("int" if kind == "f2i" else "uint", show_value(v[1]))
    names = {ADD: "+", SUB: "-", MUL: "*", SHL: "<<", SHR: ">>", SAR: ">>s", AND: "&", OR: "|", XOR: "^"}
    return "(%s %s %s)" % (show_value(v[1]), names[kind], show_value(v[2]))


def describe(flags, mask, layer):
    parts = ["mask " + show_value(mask) if mask else "no mask (viewport 0)",
             "layer " + show_value(layer) if layer else "layer 0"]
    if flags & FLAG_RELATIVE:
        parts.append("plus the viewport")
    return ", ".join(parts)


# --- files --------------------------------------------------------------------

def read_text(path):
    with open(path, "rb") as f:
        data = f.read()
    if path.endswith(".gz"):
        data = gzip.decompress(data)
    return data.decode("utf-8", errors="replace")


def folds(dirs, log=sys.stderr, seen=None):
    """{key: entry bytes} for the pass-through geometry shaders in the
    glsl/ folders; a line to log for each without a recipe. The keys of all
    of them, with a recipe or not, go into the set seen."""
    out = {}
    for d in dirs:
        for name in sorted(os.listdir(d)):
            if not name.endswith(".json"):
                continue
            with open(os.path.join(d, name)) as f:
                meta = json.load(f)
            if meta.get("stage") != "gs" or not meta.get("gs_passthrough"):
                continue
            key = name[:-5]
            if seen is not None:
                seen.add(int(key, 16))
            src = os.path.join(d, key + ".glsl.gz")
            if not os.path.isfile(src):
                src = os.path.join(d, key + ".glsl")
            try:
                if not os.path.isfile(src):
                    raise NoRecipe("no GLSL")
                flags, mask, layer = recipe(read_text(src), meta)
                out[int(key, 16)] = entry(int(key, 16), flags, mask, layer)
            except NoRecipe as e:
                print("gsfold: %s keeps its geometry stage: %s" % (key, e), file=log)
    return out


def write_table(path, entries):
    """The table (sorted by key) to path, through a temporary file."""
    if len(entries) > GSFOLD_MAX:
        raise ValueError("more than %d folds" % GSFOLD_MAX)
    data = GSFOLD_MAGIC + struct.pack("<II", len(entries), 0)
    data += b"".join(entries[k] for k in sorted(entries))
    tmp = path + ".tmp"
    with open(tmp, "wb") as f:
        f.write(data)
    os.replace(tmp, path)


def read_entries(data):
    """{key: entry bytes} of a table's bytes."""
    if data[:8] != GSFOLD_MAGIC or len(data) < 16:
        raise ValueError("not a geometry shader fold table")
    n = struct.unpack_from("<I", data, 8)[0]
    if len(data) != 16 + n * ENTRY.size:
        raise ValueError("its size does not match its count")
    return {struct.unpack_from("<Q", data, 16 + i * ENTRY.size)[0]:
            data[16 + i * ENTRY.size:16 + (i + 1) * ENTRY.size] for i in range(n)}


def update_table(path, dirs, log=sys.stderr):
    """The table at path from the folders, keeping its entries for shaders
    they do not have; the number of entries written."""
    seen = set()
    entries = folds(dirs, log, seen)
    if os.path.isfile(path):
        with open(path, "rb") as f:
            old = read_entries(f.read())
        for k, e in old.items():
            if k not in seen:
                entries[k] = e
    write_table(path, entries)
    return len(entries)


def read_table(data):
    """{key: (flags, mask code, layer code)} of a table's bytes."""
    if data[:8] != GSFOLD_MAGIC or len(data) < 16:
        raise ValueError("not a geometry shader fold table")
    n = struct.unpack_from("<I", data, 8)[0]
    if len(data) != 16 + n * ENTRY.size:
        raise ValueError("its size does not match its count")
    out = {}
    for i in range(n):
        key, flags, nm, nl, _, code = ENTRY.unpack_from(data, 16 + i * ENTRY.size)
        out[key] = (flags, code[:nm], code[nm:nm + nl])
    return out


def main(argv):
    if argv[:1] == ["--show"] and len(argv) > 1:
        for path in argv[1:]:
            try:
                flags, mask, layer = recipe(read_text(path))
                print("%s: %s" % (path, describe(flags, mask, layer)))
            except NoRecipe as e:
                print("%s: no recipe: %s" % (path, e))
        return 0
    if argv[:1] == ["--update"] and len(argv) > 2:
        n = update_table(argv[1], argv[2:])
        print("gsfold: %d shader(s) in %s" % (n, argv[1]))
        return 0
    if len(argv) < 2 or argv[0].startswith("-"):
        print(__doc__.strip().split("\n\n")[1], file=sys.stderr)
        return 2
    entries = folds(argv[1:])
    write_table(argv[0], entries)
    print("gsfold: %d shader(s) in %s" % (len(entries), argv[0]))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
