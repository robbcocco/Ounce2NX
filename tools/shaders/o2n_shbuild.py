"""Translates a game's shaders for the Switch 1 GPU and builds the shader pack.

usage: o2n_shbuild.py --profile <profile> [options] <extract dir> <work dir>

  <extract dir>   the output of o2n_shextract.py (shaders.tsv, parts/)
  <work dir>      glsl/, dksh/, comp/, results.tsv, summary.txt,
                  failed.txt; a rerun continues where the last one stopped

options:
  --profile DIR   the game's profile (games/<folder>). Each of its
                  shader_swap lines names a replacement written for the game,
                  <profile folder>/custom_shaders/<replacement key>.glsl (a
                  version's versions/<version>/custom_shaders first); it is
                  compiled with the bindings of the shader it replaces (they
                  must be the same) and goes into the pack under its own key,
                  whenever the replaced shader is part of the build. A missing
                  source stops the build before it starts
  --no-profile    build without a profile (a test build): no replacements
  --keys FILE     only these keys (the first word of each line: a key list,
                  or the game's logs/shaders-loaded.txt or
                  logs/shaders-missing.txt); may be given more than once.
                  Default: every shader of the extraction
  --images FILE   the game's logs/shader-images.txt, may be given more
                  than once: the formats the game binds to each shader's
                  images. A shader that loads from an image of another
                  format than the translator assumed is translated again
                  with the bound format (the declared type only: uam's
                  image loads convert by the format bound). The lines of the extraction's
                  shaders go to <extract dir>/shader-images.txt, which
                  every later build reads too, so a new work dir or a
                  build without --images keeps every format seen before
  --pack OUT      write the pack (tools/host/o2n_shpack.py) when done;
                  OUT names its first part (e.g. <folder>/shaders.pack, or
                  shaders.fix.pack for a fix pack of the --keys shaders),
                  and shaders.gsfold beside it (tools/shaders/o2n_gsfold.py)
  --part-mib N    pack part size (o2n_shpack.py's default otherwise)
  --fix-pack      with --pack naming a pack that is there already, write
                  only the shaders that differ from it, to shaders.fix.pack
                  beside it, and leave its parts as they are (o2n_shpack.py
                  --fix-pack says when the parts are written whole instead).
                  Without it the parts are written and that fix pack removed
  -j N            translator and uam processes at once (default: every CPU
                  thread but two, at least one)
  --timeout S     seconds per uam compile (default 3600)
  --mem-gib N     memory the uam compiles may use at once (default: the
                  memory free when the build starts, less 2 GiB). Each
                  compile counts 128 MiB plus 800 MiB per MiB of GLSL (the
                  largest shaders of two games peaked at 0.2 to 1.4 GB) and
                  waits while the sum would pass it; one larger than all of
                  it runs alone. Two builds at once each count only their
                  own compiles: give each a share
  --uam PATH      default external/bin/o2n-uam (scripts/build-shader-tools.sh)
  --xlate PATH    default external/xlate/o2n_xlate.dll
  --maxregs FILE  lines '<key> <n>': uam allocates at most n registers for
                  that shader (O2N_UAM_MAXREG; what does not fit is spilled
                  to local memory, weighted to stay out of loops), so more
                  warps of it fit on an SM. Part of each result's memo, so a
                  changed cap compiles again
  --best-of-two   also build each shader a second way and keep the better
                  module (see "Second version"); off by default
  --one-version   build each shader one way only (the default)
  --host FILE     a JSON object of host answers for the translator, e.g.
                  {"QueryHostFlushesGraphicsCompareDenormals": false} to
                  keep the flush in front of .FTZ compares (an A/B pack);
                  part of the translator's stamp below

A work dir remembers which uam and translator built it (tools.json, by
their files' hashes and the --host file's, and uam_ids: the source id of
every uam binary its results come from, as far as a build could name it, so
the work dir carries them to another computer or a fresh checkout whose uam
has no history of them): after a rebuild of the translator every shader is
translated again. Such a pass lists the shaders it finished in xlate_done.txt,
so a build stopped during it goes on where it was. Each compile's record (comp/<key>.json) names the uam that
made it, by its binary's hash and its source id (o2n-uam --o2n-id). A newer
uam compiles again only the sources its changes reach (UamChanges,
tools/shaders/uam/changes.json), and every failed one or one built without
'precise'; a change without a rule or a uam of no listed version compiles
everything again (docs/usage.md, "Shader pack").

Steps, in batches: the code and constant segment of each shader go to in/;
the translator (tools/shaders/xlate) writes glsl/<key>.glsl and
glsl/<key>.json; the GLSL is then kept gzip-compressed (glsl/<key>.glsl.gz,
about a seventh of the size; read it with zcat) and the batch's in/ files
are deleted. uam compiles each distinct GLSL source, unpacked to tmp/ for the
compile, to dksh/<key>.dksh. uam runs without
address space randomisation where setarch exists. The patched uam no longer
orders anything by address (its uses lists did, and its scheduler read
uninitialised memory), so this is only a safeguard. UAM_RA_RETRIES is 16 unless set
(more spill rounds before uam gives up; it changes nothing for shaders
that need 3 or fewer).

Retries, each reported in results.tsv:
  - textureSize on a texture the translator took as 2D: uam rejects the
    swizzle when the texture is really 3D (TXQ has no type); translated again
    with that handle typed 3D (or as the shader's image of that handle);
  - a uam crash or timeout: compiled again without 'precise' (which only
    forbids fusing and reordering float operations). Such modules are
    marked in results.tsv and summary.txt.
Every shader that still has no module is in failed.txt with its error.

Second version: one translator step (short predicated blocks run before
their branch, QueryHostConditionalHoist) makes most shaders shorter, but
uam sometimes does worse with the result: more instructions, or more
registers and so fewer warps. With --best-of-two, every shader is
translated again without it, in <work dir>/b/ (a work dir of its own,
reused like the main one). A GLSL equal to the first is not kept (only its
.json, the mark that it was translated); a different one is compiled, and
its module goes into the pack instead when it is better, in this order:
less local memory per warp (spilling), more warps (from its registers),
fewer instruction bytes; ties keep the first. A shader only the second
version builds takes it too; one that compiled only without 'precise' does
not, while the first version compiled with it. b/pick/ holds the modules taken, ahead of the
first version's in the pack; results.tsv names each and summary.txt counts
them. Off by default: it costs a second translation of every shader and
the compiles of those that differ (Pokopia: 1.4 hours on 16 cores), and
it took 0 of Fast Fusion's shaders, 13 of tennis's and 561 of Pokopia's
131435 (0.003% fewer instructions).
"""
import collections
import concurrent.futures as cf
import contextlib
import functools
import gzip
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SHPACK = os.path.join(ROOT, "tools", "host", "o2n_shpack.py")
GSFOLD = os.path.join(ROOT, "tools", "shaders", "o2n_gsfold.py")
UAM_CHANGES = os.path.join(ROOT, "tools", "shaders", "uam", "changes.json")
UAM_STAGE = {"vs": "vert", "ps": "frag", "cs": "comp", "gs": "geom", "hs": "tess_ctrl",
             "ds": "tess_eval"}
NVN2_STAGE_INDEX = {"vs": 0, "hs": 1, "ds": 2, "gs": 3, "ps": 4}
NVN2_STAGE_BANK = 25
PRECISE = re.compile(r"\bprecise\s+")
HOIST_OFF = "QueryHostConditionalHoist"  # the step the second version is built without
TXQ_NAME = re.compile(r"textureSize\((\w+_t_tcb_([0-9A-Fa-f]+))")
KEY = re.compile(r"[0-9a-f]{16}")

# NVN format -> the translator's TextureFormat (src/common/nvn_fmt.c has the
# codes); sRGB RGBA8 loads as unorm (the raw texels).
NVN_FMT = {
    0x01: "R8Unorm", 0x02: "R8Snorm", 0x03: "R8Uint", 0x04: "R8Sint",
    0x05: "R16Float", 0x06: "R16Unorm", 0x07: "R16Snorm", 0x08: "R16Uint", 0x09: "R16Sint",
    0x0A: "R32Float", 0x0B: "R32Uint", 0x0C: "R32Sint",
    0x0D: "R8G8Unorm", 0x0E: "R8G8Snorm", 0x0F: "R8G8Uint", 0x10: "R8G8Sint",
    0x11: "R16G16Float", 0x12: "R16G16Unorm", 0x13: "R16G16Snorm", 0x14: "R16G16Uint",
    0x15: "R16G16Sint", 0x16: "R32G32Float", 0x17: "R32G32Uint", 0x18: "R32G32Sint",
    0x25: "R8G8B8A8Unorm", 0x26: "R8G8B8A8Snorm", 0x27: "R8G8B8A8Uint", 0x28: "R8G8B8A8Sint",
    0x29: "R16G16B16A16Float", 0x2A: "R16G16B16A16Unorm", 0x2B: "R16G16B16A16Snorm",
    0x2C: "R16G16B16A16Uint", 0x2D: "R16G16B16A16Sint",
    0x2E: "R32G32B32A32Float", 0x2F: "R32G32B32A32Uint", 0x30: "R32G32B32A32Sint",
    0x38: "R8G8B8A8Unorm",
    0x3D: "R10G10B10A2Unorm", 0x3E: "R10G10B10A2Uint", 0x3F: "R11G11B10Float",
}
# The format qualifier the translator writes for each (Ryujinx's GLSL names).
GLSL_FMT = {
    "R8Unorm": "r8", "R8Snorm": "r8_snorm", "R8Uint": "r8ui", "R8Sint": "r8i",
    "R16Float": "r16f", "R16Unorm": "r16", "R16Snorm": "r16_snorm", "R16Uint": "r16ui",
    "R16Sint": "r16i", "R32Float": "r32f", "R32Uint": "r32ui", "R32Sint": "r32i",
    "R8G8Unorm": "rg8", "R8G8Snorm": "rg8_snorm", "R8G8Uint": "rg8ui", "R8G8Sint": "rg8i",
    "R16G16Float": "rg16f", "R16G16Unorm": "rg16", "R16G16Snorm": "rg16_snorm",
    "R16G16Uint": "rg16ui", "R16G16Sint": "rg16i", "R32G32Float": "rg32f",
    "R32G32Uint": "rg32ui", "R32G32Sint": "rg32i", "R8G8B8A8Unorm": "rgba8",
    "R8G8B8A8Snorm": "rgba8_snorm", "R8G8B8A8Uint": "rgba8ui", "R8G8B8A8Sint": "rgba8i",
    "R16G16B16A16Float": "rgba16f", "R16G16B16A16Unorm": "rgba16",
    "R16G16B16A16Snorm": "rgba16_snorm", "R16G16B16A16Uint": "rgba16ui",
    "R16G16B16A16Sint": "rgba16i", "R32G32B32A32Float": "rgba32f",
    "R32G32B32A32Uint": "rgba32ui", "R32G32B32A32Sint": "rgba32i",
    "R10G10B10A2Unorm": "rgb10_a2", "R10G10B10A2Uint": "rgb10_a2ui",
    "R11G11B10Float": "r11f_g11f_b10f",
}


def die(msg):
    sys.exit("o2n_shbuild: " + msg)


# Beside a translator that carries the .NET runtime (a self-contained build).
RUNTIME_MARKS = ("libcoreclr.so", "coreclr.dll", "libcoreclr.dylib")


def xlate_argv(dll):
    """How the translator runs: its own executable when it carries the .NET
    runtime, else dotnet with the dll."""
    dll = os.path.abspath(dll)
    exe = os.path.splitext(dll)[0] + (".exe" if os.name == "nt" else "")
    d = os.path.dirname(dll)
    if os.path.isfile(exe) and any(os.path.isfile(os.path.join(d, n)) for n in RUNTIME_MARKS):
        return [exe]
    return ["dotnet", dll]


def file_hash(paths):
    h = hashlib.sha256()
    for p in sorted(paths):
        h.update(os.path.basename(p).encode() + b"\0")
        with open(p, "rb") as f:
            for block in iter(lambda: f.read(1 << 20), b""):
                h.update(block)
    return h.hexdigest()[:16]


def uam_source_id(uam):
    """The source id the uam binary prints (o2n-uam --o2n-id, the stamp
    scripts/build-shader-tools.sh built it from); "" for a uam built before
    it printed one."""
    try:
        r = subprocess.run([uam, "--o2n-id"], capture_output=True, text=True, timeout=60)
    except (OSError, subprocess.SubprocessError):
        return ""
    v = r.stdout.strip()
    return v if r.returncode == 0 and re.fullmatch(r"[0-9a-f]{16}", v) else ""


def tool_hashes(opts):
    """The uam binary and the source it was built from, and every assembly
    next to the translator's."""
    xd = os.path.dirname(os.path.abspath(opts.xlate))
    dlls = [os.path.join(xd, f) for f in os.listdir(xd) if f.endswith(".dll")]
    return {"uam": file_hash([opts.uam]), "uam_id": uam_source_id(opts.uam),
            "xlate": file_hash(dlls + ([opts.host] if opts.host else []))}


HEX16 = re.compile(r"[0-9a-f]{16}")


def known_uams(tools, before):
    """Adds uam_ids to tools: {uam binary hash: source id} of every uam the
    work dir's results may come from, as far as known. That is what its
    tools.json named before (its uam_ids and the uam that built it) and this
    build's uam; a build adds the older binaries it names on the way
    (UamChanges.learned, save_learned). Kept results are never rewritten, so
    an entry is never dropped: the work dir carries the names of its uams to
    another computer or a fresh checkout, whose uam has no history of them."""
    ids = {}
    if isinstance(before, dict):
        old = before.get("uam_ids")
        if isinstance(old, dict):
            ids.update({str(b): str(i) for b, i in old.items()
                        if HEX16.fullmatch(str(b)) and HEX16.fullmatch(str(i))})
        if HEX16.fullmatch(str(before.get("uam") or "")) and \
                HEX16.fullmatch(str(before.get("uam_id") or "")):
            ids[str(before["uam"])] = str(before["uam_id"])
    if tools.get("uam_id"):
        ids[tools["uam"]] = tools["uam_id"]
    tools["uam_ids"] = ids
    return tools


def write_tools(work, tools):
    path = os.path.join(work, "tools.json")
    with open(path + ".tmp", "w") as f:
        json.dump(tools, f)
    os.replace(path + ".tmp", path)


def save_learned(opts, learned):
    """Adds the binaries a compile pass named (UamChanges.learned) to the
    work dir's tools.json."""
    ids = opts.tools.setdefault("uam_ids", {})
    new = {b: i for b, i in learned.items() if ids.get(b) != i}
    if new:
        ids.update(new)
        write_tools(opts.work, opts.tools)


UAM_RECORD = "shaders.uam.json"  # tools/host/o2n_shpack.py RECORD_NAME


def write_uam_record(pack, tools):
    """Names the uam that built the pack at `pack` in shaders.uam.json beside
    it, so a front end can tell a pack to build again wherever it was built.
    Kept modules and a fix pack's main pack are what this uam makes too."""
    path = os.path.join(os.path.dirname(os.path.abspath(pack)), UAM_RECORD)
    with open(path + ".tmp", "w") as f:
        json.dump({"uam": tools["uam"], "uam_id": tools.get("uam_id") or ""}, f)
        f.write("\n")
    os.replace(path + ".tmp", path)


def read_uam_record(pack):
    """(uam hash, uam source id) of shaders.uam.json beside the pack at
    `pack`; (None, None) without one."""
    try:
        with open(os.path.join(os.path.dirname(os.path.abspath(pack)), UAM_RECORD)) as f:
            rec = json.load(f)
        return (str(rec["uam"]) or None), (str(rec.get("uam_id") or "") or None)
    except (OSError, ValueError, KeyError, TypeError, AttributeError):
        return None, None


def uam_reaches(uam, old_hash, old_id=None):
    """True if the uam at `uam` would build a pack made by the uam old_hash
    (source old_id) differently: another binary whose changes since then
    reach some shader (UamChanges: a rule that is not empty, or none), or
    one whose version is not known. The front end shows it as a pack to
    build again (tools/engine/o2n_engine.py)."""
    if old_hash == file_hash([uam]):
        return False
    ch = UamChanges(uam, uam_source_id(uam))
    steps = ch.steps(ch.id_of(old_hash, old_id))
    return steps is None or any(steps)


def constant_data(path):
    """True if the single-program uam module at path has constant data (its
    program's constbuf1), or cannot be read."""
    try:
        with open(path, "rb") as f:
            b = f.read(4096)
        poff = struct.unpack_from("<I", b, 16)[0]
        return struct.unpack_from("<I", b, poff + 16)[0] != 0
    except (OSError, struct.error):
        return True


class UamChanges:
    """Which compiled shaders of an earlier uam a newer one leaves as they
    are (tools/shaders/uam/changes.json): a result is kept when every change
    after the version that made it has a rule and none reaches the shader.
    Results are never rewritten, so a later uam judges them from the version
    that really made them."""

    def __init__(self, uam, new_id, path=None, known=None):
        """known: {binary hash: source id} the work dir's tools.json names
        (uam_ids), after changes.json's and this computer's history."""
        self.new_id = new_id
        self.order, self.rules, self.binaries = {}, [], {}
        # Binaries without a source id in their results that this build
        # named (id_of found them): they go into tools.json's uam_ids, so
        # the work dir names them wherever it is built next.
        self.learned = {}
        try:
            with open(path or UAM_CHANGES) as f:
                doc = json.load(f)
            for n, c in enumerate(doc["changes"]):
                self.order[c["id"]] = n
                self.rules.append(self.rule(c.get("rule")))
            self.binaries = {str(k): str(v) for k, v in doc.get("binaries", {}).items()}
        except (OSError, ValueError, KeyError, TypeError, AttributeError, re.error):
            self.order, self.rules = {}, []  # nothing is kept
        # The binaries this computer built (scripts/build-shader-tools.sh).
        try:
            with open(uam + ".history") as f:
                for line in f:
                    w = line.split()
                    if len(w) == 2:
                        self.binaries.setdefault(w[0], w[1])
        except OSError:
            pass
        for b, i in (known or {}).items():
            self.binaries.setdefault(b, i)

    @staticmethod
    def rule(tests):
        """[(kind, regex or None)] of a rule; None (every shader) for a
        missing rule or one with a test this code does not know."""
        if not isinstance(tests, list):
            return None
        out = []
        for t in tests:
            if isinstance(t, dict) and set(t) == {"glsl"}:
                out.append(("glsl", re.compile(t["glsl"])))
            elif t == {"constant_data": True}:
                out.append(("constant_data", None))
            else:
                return None
        return out

    def steps(self, old_id):
        """The rules of the changes from old_id to the new uam; None when one
        of them has none, an id is not known, or the new uam is older."""
        a, b = self.order.get(old_id), self.order.get(self.new_id)
        if a is None or b is None or a > b:
            return None
        rules = self.rules[a + 1:b + 1]
        return None if any(r is None for r in rules) else rules

    def id_of(self, binary, source_id=None):
        return source_id or self.binaries.get(binary)

    def keeps(self, memo, glsl, dksh):
        """True if the module at dksh, made from glsl by the uam of memo, is
        what the new uam would make too. A failure and a module built without
        'precise' are compiled again: the new uam may do better."""
        if memo.get("rc") != 0 or memo.get("note"):
            return False
        old_id = self.id_of(memo.get("uam"), memo.get("uam_id"))
        if old_id and not memo.get("uam_id") and memo.get("uam"):
            self.learned[str(memo["uam"])] = old_id
        steps = self.steps(old_id)
        if steps is None:
            return False
        text = None
        for rule in steps:
            for kind, rx in rule:
                if kind == "glsl":
                    if text is None:
                        text = glsl.decode(errors="replace")
                    if rx.search(text):
                        return False
                elif constant_data(dksh):
                    return False
        return True


def read_maxregs(path):
    """{key: register cap} from '<key> <n>' lines ('#' starts a comment)."""
    caps = {}
    with open(path) as f:
        for n, line in enumerate(f, 1):
            w = line.split("#", 1)[0].split()
            if not w:
                continue
            if len(w) != 2 or not re.fullmatch(r"[0-9a-f]{16}", w[0]) or not w[1].isdigit() \
                    or not 16 <= int(w[1]) <= 254:
                die("%s line %d: want '<16-hex-digit key> <registers 16..254>'" % (path, n))
            caps[w[0]] = int(w[1])
    return caps


def default_jobs():
    """Every CPU thread but two (for the rest of the machine), at least one."""
    return max(1, (os.cpu_count() or 1) - 2)


class Opts:
    def __init__(self, argv):
        self.keys, self.images = [], []
        self.pack = self.part_mib = self.host = self.profile = None
        self.fix_pack = False
        self.no_profile = False
        self.second = False
        self.label = ""  # in the progress lines: "second version: " for that build
        self.maxregs = {}
        self.j = default_jobs()
        self.timeout, self.mem = 3600, None
        self.uam = os.path.join(ROOT, "external", "bin", "o2n-uam")
        self.xlate = os.path.join(ROOT, "external", "xlate", "o2n_xlate.dll")
        pos = []
        it = iter(argv)
        for a in it:
            if a == "--no-profile":
                self.no_profile = True
            elif a == "--best-of-two":
                self.second = True
            elif a == "--one-version":
                self.second = False
            elif a == "--fix-pack":
                self.fix_pack = True
            elif a in ("--keys", "--images", "--pack", "--part-mib", "-j", "--timeout",
                       "--mem-gib", "--uam", "--xlate", "--host", "--maxregs", "--profile"):
                v = next(it, None)
                if v is None:
                    die("%s needs a value" % a)
                if a == "--keys":
                    self.keys.append(v)
                elif a == "--images":
                    self.images.append(v)
                elif a == "--pack":
                    self.pack = v
                elif a == "--part-mib":
                    self.part_mib = v
                elif a == "-j":
                    self.j = int(v)
                elif a == "--timeout":
                    self.timeout = int(v)
                elif a == "--mem-gib":
                    self.mem = int(float(v) * (1 << 30))
                elif a == "--uam":
                    self.uam = v
                elif a == "--host":
                    self.host = os.path.abspath(v)
                elif a == "--maxregs":
                    self.maxregs.update(read_maxregs(v))
                elif a == "--profile":
                    self.profile = v
                else:
                    self.xlate = v
            elif a.startswith("-"):
                die("unknown option %s\n\n%s" % (a, __doc__))
            else:
                pos.append(a)
        if len(pos) != 2:
            sys.exit(__doc__)
        self.extract, self.work = pos
        if not self.profile and not self.no_profile:
            die("pass --profile games/<folder>: the game's shader_swap replacements are part "
                "of its pack (or --no-profile for a test build without them)")
        if self.profile and self.no_profile:
            die("--profile and --no-profile do not go together")
        self.swaps = profile_swaps(self.profile) if self.profile else {}
        self.host_answers = {}
        if self.host:
            try:
                with open(self.host) as f:
                    host = json.load(f)
            except (OSError, ValueError) as e:
                die("--host %s: %s" % (self.host, e))
            if not isinstance(host, dict):
                die("--host %s: not a JSON object" % self.host)
            self.host_answers = host
        if self.host_answers.get(HOIST_OFF, True) is False:
            self.second = False  # the first version is already built without the step
        for path, what in ((self.uam, "uam"), (self.xlate, "the translator")):
            if not os.path.exists(path):
                die("%s not found at %s (scripts/build-shader-tools.sh builds it)" % (what, path))


SWAP = re.compile(r"(?:@(\S+) )?([0-9a-fA-F]{16}) ([0-9a-fA-F]{16})(?: .*)?")


def profile_swaps(path):
    """{replacement key: (replaced key, source)} from the profile's
    shader_swap lines; each replacement's source is <profile
    folder>/custom_shaders/<replacement key>.glsl. Stops when one is missing."""
    sys.path.insert(0, os.path.join(ROOT, "scripts"))
    import o2n_profile
    try:
        lines = o2n_profile.lines(path)
    except o2n_profile.ProfileError as e:
        die(str(e))
    folder = path if os.path.isdir(path) else os.path.dirname(path)
    # A profile of several versions: the version's own sources first.
    vdir = o2n_profile.version_dir(path) if o2n_profile.versions(path) else None
    out, missing = {}, []
    for at, line in lines:
        k, v = line.split("=", 1)
        if k.strip() != "shader_swap":
            continue
        m = SWAP.fullmatch(" ".join(v.split(" #", 1)[0].split()))
        if not m:
            die("%s: shader_swap must be '[@<option>] <key> <key> [note]'" % at)
        frm, to = m.group(2).lower(), m.group(3).lower()
        if to in out and out[to][0] != frm:
            die("%s: %s already replaces %s; a replacement takes the bindings of one shader" %
                (at, to, out[to][0]))
        src = os.path.join(folder, "custom_shaders", to + ".glsl")
        if vdir and os.path.isfile(os.path.join(vdir, "custom_shaders", to + ".glsl")):
            src = os.path.join(vdir, "custom_shaders", to + ".glsl")
        if not os.path.isfile(src):
            missing.append(src)
        out[to] = (frm, src)
    if missing:
        die("the profile's shader_swap replacement source(s) %s are missing" %
            ", ".join(sorted(set(missing))))
    return out


def build_swaps(opts, jobs, comp, fails):
    """The profile's shader_swap replacements whose replaced shader is in
    this build: glsl/<key>.glsl.gz from the source, glsl/<key>.json from the
    replaced shader's (same bindings), then compiled like the others into
    dksh/<key>.dksh. Returns their jobs ({key, stage, swap_of})."""
    stage = {j["key"]: j["stage"] for j in jobs}
    gd = os.path.join(opts.work, "glsl")
    out, ok, skipped = [], [], []
    for to, (frm, src) in sorted(opts.swaps.items()):
        if to in stage:
            die("shader_swap replacement %s is the key of one of the game's own shaders; "
                "give it another" % to)
        if frm not in stage:
            skipped.append(to)
            continue
        job = {"key": to, "stage": stage[frm], "swap_of": frm}
        out.append(job)
        if frm in fails or comp.get(frm, (1,))[0] != 0:
            fails[to] = ("the shader it replaces did not build", frm)
            continue
        with open(os.path.join(gd, frm + ".json")) as f:
            res = json.load(f)
        res["key"] = to
        with open(os.path.join(gd, to + ".json.tmp"), "w") as f:
            json.dump(res, f, indent=2)
        os.replace(os.path.join(gd, to + ".json.tmp"), os.path.join(gd, to + ".json"))
        with open(src, "rb") as f:
            data = f.read()
        with open(glsl_gz(opts, to) + ".tmp", "wb") as f:
            f.write(gzip.compress(data, compresslevel=3, mtime=0))
        os.replace(glsl_gz(opts, to) + ".tmp", glsl_gz(opts, to))
        ok.append(job)
    if skipped:
        print("o2n_shbuild: %d shader_swap replacement(s) left out: the shaders they replace "
              "are not in this build (%s)" % (len(skipped), " ".join(skipped)), flush=True)
    if ok:
        print("o2n_shbuild: %d shader_swap replacement(s) from the profile" % len(ok),
              flush=True)
        compile_all(opts, comp, ok)
    return out


# --- jobs --------------------------------------------------------------------------

def load_extract(d):
    rows = {}
    with open(os.path.join(d, "shaders.tsv")) as f:
        for line in f:
            p = line.rstrip("\n").split("\t")
            if p[0] == "key" or len(p) < 6:
                continue
            rows[p[0]] = (p[1], p[2], int(p[3]), int(p[4]), int(p[5]))
    return rows


def wanted(opts, rows):
    if not opts.keys:
        return sorted(rows), []
    want = set()
    for path in opts.keys:
        with open(path) as f:
            for line in f:
                w = line.split()
                if w and KEY.fullmatch(w[0]):
                    want.add(w[0])
    return sorted(k for k in want if k in rows), sorted(k for k in want if k not in rows)


def make_jobs(opts, rows, keys):
    """The translator job for each key; its inputs, in/<key>.code
    (instructions, SPH included) and in/<key>.c1 (the shader's own
    constants), are written just before it is translated (write_inputs). NVN2
    control section: +0x38 instruction length, +0x40 the c1 segment's start
    in the code area (it ends at +0x44, the code area's length), compute:
    +0x58 thread group, +0x64 shared memory, +0x68 local memory per thread,
    +0xa9.. +0xba the c0 layout. A geometry shader with byte +0x5a set gets
    "gs_viewport_relative" (the translator: each viewport's copy of a
    primitive goes to the layer of that viewport; inferred from the shaders
    that set it, confirmed on the console with one title)."""
    ind = os.path.join(opts.work, "in")
    saved = os.path.join(opts.work, "jobs.json")
    old = {}
    prev = read_json(saved)
    if isinstance(prev, list):  # one that cannot be read: as if there were none
        old = {j["key"]: j for j in prev if isinstance(j, dict) and "key" in j}
    jobs = []
    files = {}

    def control(k):
        _st, part, off, nctl, _ncode = rows[k]
        f = files.get(part)
        if f is None:
            f = files[part] = open(os.path.join(opts.extract, "parts", part), "rb")
        f.seek(off)
        return f.read(nctl)

    def gs_fields(job, ctl):
        if job["stage"] == "gs" and len(ctl) > 0x5a and ctl[0x5a]:
            job["gs_viewport_relative"] = True
        else:
            job.pop("gs_viewport_relative", None)
        m = opts.gs_masks.get(job["key"]) if job["stage"] == "gs" else None
        if m is None:
            job.pop("gs_attributes", None)
        else:
            job["gs_attributes"] = [i for i in range(32) if m >> i & 1]

    for k in keys:
        if k in old:
            # The inputs are this work dir's, also in a copy of another one
            # (the saved paths name the dir it was made in).
            j = dict(old[k])
            j["code"] = os.path.join(ind, k + ".code")
            if "c1" in j:
                j["c1"] = os.path.join(ind, k + ".c1")
            if j["stage"] == "gs":
                gs_fields(j, control(k))
            jobs.append(j)
            continue
        st, _part, _off, _nctl, ncode = rows[k]
        ctl = control(k)
        a, e = struct.unpack_from("<II", ctl, 0x40)
        job = {"key": k, "stage": st, "code": os.path.join(ind, k + ".code")}
        if a < e <= ncode:
            job["c1"] = os.path.join(ind, k + ".c1")
        if st == "cs":
            x, y, z = struct.unpack_from("<3I", ctl, 0x58)
            job["local"] = [x, y, z]
            job["shared"] = (struct.unpack_from("<I", ctl, 0x64)[0] + 15) // 16 * 16
            job["lmem"] = struct.unpack_from("<I", ctl, 0x68)[0]
            job["nvn2_cs"] = [ctl[0xB1], ctl[0xB2], ctl[0xB3],
                              struct.unpack_from("<H", ctl, 0xBA)[0], ctl[0xA9] * 4,
                              ctl[0xB4], ctl[0xB5], ctl[0xAA] * 4]
        else:
            job["stage_bank"] = NVN2_STAGE_BANK + NVN2_STAGE_INDEX[st]
            gs_fields(job, ctl)
        jobs.append(job)
    for f in files.values():
        f.close()
    save_jobs(opts, jobs, old)
    return jobs


def translation_inputs(opts, jobs):
    """Yield each job with its exact translator inputs and semantic signature."""
    files = {}
    with contextlib.ExitStack() as stack:
        for job in jobs:
            _st, part, off, nctl, ncode = opts.rows[job["key"]]
            if part not in files:
                files[part] = stack.enter_context(open(os.path.join(opts.extract, "parts", part), "rb"))
            f = files[part]
            f.seek(off)
            ctl = f.read(nctl)
            ilen = struct.unpack_from("<I", ctl, 0x38)[0]
            code = f.read(min(ilen, ncode))
            c1 = None
            if "c1" in job:
                a, e = struct.unpack_from("<II", ctl, 0x40)
                f.seek(off + nctl + min(a, ncode))
                c1 = f.read(max(0, min(e, ncode) - a))
            options = {k: v for k, v in job.items() if k not in ("key", "stage", "code", "c1")}
            signature = (job["stage"], hashlib.sha256(code).digest(),
                         hashlib.sha256(c1).digest() if c1 is not None else None,
                         json.dumps(options, sort_keys=True))
            yield job, signature, code, c1


def write_inputs(job, code, c1):
    with open(job["code"], "wb") as f:
        f.write(code)
    if c1 is not None:
        with open(job["c1"], "wb") as f:
            f.write(c1)


def drop_inputs(jobs):
    for j in jobs:
        for p in (j["code"], j.get("c1")):
            if p and os.path.exists(p):
                os.unlink(p)


# --- GLSL, kept compressed ------------------------------------------------------

def glsl_gz(opts, key):
    return os.path.join(opts.work, "glsl", key + ".glsl.gz")


def pack_glsl(opts, key):
    """glsl/<key>.glsl -> glsl/<key>.glsl.gz, if the plain file is there."""
    plain = os.path.join(opts.work, "glsl", key + ".glsl")
    if not os.path.exists(plain):
        return
    with open(plain, "rb") as f:
        data = f.read()
    tmp = glsl_gz(opts, key) + ".tmp"
    with open(tmp, "wb") as f:
        f.write(gzip.compress(data, compresslevel=3, mtime=0))
    os.replace(tmp, glsl_gz(opts, key))
    os.unlink(plain)


def read_glsl(opts, key):
    """The GLSL of key as bytes, or None."""
    p = glsl_gz(opts, key)
    if os.path.exists(p):
        with open(p, "rb") as f:
            return gzip.decompress(f.read())
    plain = os.path.join(opts.work, "glsl", key + ".glsl")
    if os.path.exists(plain):
        with open(plain, "rb") as f:
            return f.read()
    return None


def pack_all_glsl(opts, keys):
    if keys:
        with cf.ThreadPoolExecutor(opts.j) as ex:
            list(ex.map(lambda k: pack_glsl(opts, k), keys))


def save_jobs(opts, jobs, old=None):
    merged = dict(old or {})
    merged.update({j["key"]: j for j in jobs})
    tmp = os.path.join(opts.work, "jobs.json.tmp")
    with open(tmp, "w") as f:
        json.dump(sorted(merged.values(), key=lambda j: j["key"]), f)
    os.replace(tmp, os.path.join(opts.work, "jobs.json"))


# --- translation ------------------------------------------------------------------

BATCH = 300  # jobs per translator process and batch


DONE_NAME = "xlate_done.txt"  # a translator's pass over every shader, so far


def read_done(work):
    """(translator hash, keys) of the work dir's unfinished pass: the keys
    a pass with a translator new to the work dir finished before it
    stopped. (None, empty) without one."""
    try:
        with open(os.path.join(work, DONE_NAME)) as f:
            words = f.read().split()
    except OSError:
        return None, set()
    return (words[0], set(words[1:])) if words else (None, set())


def translation_plan(work, jobs, xlate, stamped, fails, todo):
    """(jobs to translate, fails, keys done before) for the translator
    xlate. stamped is the translator tools.json names (None without one);
    todo(job) says whether a job of a work dir that translator made needs
    translating. A new translator translates every job, but a pass of it
    that stopped (read_done) keeps what it finished and its failures, so a
    stopped build goes on where it was. A pass another translator left
    unfinished is translated again."""
    done_hash, done = read_done(work)
    if stamped != xlate:
        if done_hash == xlate:
            return ([j for j in jobs if j["key"] not in done],
                    {k: v for k, v in fails.items() if k in done}, len(done))
        with open(os.path.join(work, DONE_NAME), "w") as f:
            f.write(xlate + "\n")
        return list(jobs), {}, 0
    new = [j for j in jobs if todo(j)]
    if done_hash is not None and done_hash != xlate:
        new += [j for j in jobs if j["key"] in done and not todo(j)]
    return new, fails, 0


def finish_translation(work, tools):
    """Every job translated: tools.json names the tools, the unfinished
    pass is over."""
    write_tools(work, tools)
    with contextlib.suppress(OSError):
        os.unlink(os.path.join(work, DONE_NAME))


def link_or_copy(src, dst):
    """Publish a shared file without writing through any old links."""
    tmp = dst + ".tmp"
    with contextlib.suppress(FileNotFoundError):
        os.unlink(tmp)
    try:
        os.link(src, tmp)
    except OSError:
        shutil.copyfile(src, tmp)
    os.replace(tmp, dst)


def share_translation(opts, rep, key, fails):
    if rep in fails:
        fails[key] = fails[rep]
        return
    gd = os.path.join(opts.work, "glsl")
    with open(os.path.join(gd, rep + ".json"), "rb") as f:
        meta = f.read()
    # The translator writes the key first. Preserve the remaining bytes,
    # including any later field that happens to contain the same string.
    match = re.match(rb'^\s*\{\s*"key"\s*:\s*"([0-9a-f]{16})"', meta)
    if match is None or match[1] != rep.encode("ascii"):
        raise ValueError("invalid translator bindings for " + rep)
    meta = meta[:match.start(1)] + key.encode("ascii") + meta[match.end(1):]
    link_or_copy(glsl_gz(opts, rep), glsl_gz(opts, key))
    with contextlib.suppress(FileNotFoundError):
        os.unlink(os.path.join(gd, key + ".glsl"))
    path = os.path.join(gd, key + ".json")
    with open(path + ".tmp", "wb") as f:
        f.write(meta)
    os.replace(path + ".tmp", path)
    fails.pop(key, None)


def translate(opts, jobs, fails, log=False, reuse=()):
    """Translate a representative of each input using the existing batches.
    The journal counts every key only after its outputs or failure are saved."""
    if not jobs:
        return
    os.makedirs(os.path.join(opts.work, "in"), exist_ok=True)
    reps = {}
    for j, signature, _code, _c1 in translation_inputs(opts, reuse):
        key = j["key"]
        if key in fails or (nonempty(glsl_gz(opts, key)) and nonempty(
                os.path.join(opts.work, "glsl", key + ".json"))):
            reps.setdefault(signature, key)
    step = BATCH * opts.j
    for b in range(0, len(jobs), step):
        batch = jobs[b:b + step]
        pending, aliases = [], []
        try:
            for j, signature, code, c1 in translation_inputs(opts, batch):
                key = j["key"]
                rep = reps.setdefault(signature, key)
                if rep == key:
                    pending.append(j)
                    write_inputs(j, code, c1)
                else:
                    aliases.append((rep, key))
            if pending:
                translate_batch(opts, pending, fails)
        finally:
            drop_inputs(pending)
        pack_all_glsl(opts, [j["key"] for j in pending])
        for rep, key in aliases:
            share_translation(opts, rep, key, fails)
        save_fails(opts, fails)
        if log:
            with open(os.path.join(opts.work, DONE_NAME), "a") as f:
                f.writelines(j["key"] + "\n" for j in batch)
        if len(jobs) > step:
            print("o2n_shbuild: %stranslated %d of %d" % (
                getattr(opts, "label", ""), min(b + step, len(jobs)), len(jobs)), flush=True)


def translate_batch(opts, jobs, fails):
    gd = os.path.join(opts.work, "glsl")
    os.makedirs(gd, exist_ok=True)
    n = min(opts.j, len(jobs))
    chunks = [jobs[i::n] for i in range(n)]

    def run(i, chunk):
        jp = os.path.join(opts.work, "xlate.%d.json" % i)
        with open(jp, "w") as f:
            json.dump(chunk, f)
        r = subprocess.run(xlate_argv(opts.xlate) + ["glsl", jp, gd] +
                           ([opts.host] if opts.host else []), capture_output=True, text=True)
        os.unlink(jp)
        out = {}
        for line in r.stderr.splitlines():
            if line.startswith("FAIL\t"):
                _f, key, _st, msg, where = (line.split("\t") + [""] * 5)[:5]
                out[key] = (msg, where)
        if r.returncode not in (0, 1) and not out:
            die("the translator failed: %s" % r.stderr.strip()[-500:])
        return out

    with cf.ThreadPoolExecutor(n) as ex:
        new = {}
        for out in ex.map(lambda a: run(*a), enumerate(chunks)):
            new.update(out)
    for j in jobs:
        fails.pop(j["key"], None)
    fails.update(new)


def save_fails(opts, fails):
    path = os.path.join(opts.work, "xlate_fails.tsv")
    with open(path + ".tmp", "w") as f:
        for key, (msg, where) in sorted(fails.items()):
            f.write("%s\t%s\t%s\n" % (key, msg.replace("\t", " "), where.replace("\t", " ")))
    os.replace(path + ".tmp", path)


def load_fails(opts):
    fails = {}
    p = os.path.join(opts.work, "xlate_fails.tsv")
    if os.path.exists(p):
        with open(p) as f:
            for line in f:
                key, msg, where = (line.rstrip("\n").split("\t") + ["", ""])[:3]
                fails[key] = (msg, where)
    return fails


def image_lines(path):
    """The '<key> <slot> 0x<NVN format> <texel buffer>' lines of a runtime
    logs/shader-images.txt, normalised."""
    out = set()
    with open(path) as f:
        for line in f:
            p = line.split()
            if len(p) >= 3 and KEY.fullmatch(p[0]):
                try:
                    out.add("%s %d 0x%x %s" % (p[0], int(p[1]), int(p[2], 16),
                                               p[3] if len(p) > 3 else "0"))
                except ValueError:
                    continue
    return out


def known_images(opts, rows):
    """Every image format line the extraction's shaders were ever bound with:
    <extract dir>/shader-images.txt plus the --images files. Lines of other
    games' shaders (the shared logs/ of older titles) are left out. New
    lines are added to the file, so a pack built later, in another work dir
    or without --images, still translates those loads with their formats.
    Returns (lines, how many were new)."""
    path = os.path.join(opts.extract, "shader-images.txt")
    have = image_lines(path) if os.path.exists(path) else set()
    given = set()
    for p in opts.images:
        given |= image_lines(p)
    given = {ln for ln in given if ln.split()[0] in rows}
    new = given - have
    if new:
        tmp = path + ".tmp"
        with open(tmp, "w") as f:
            f.write("".join(ln + "\n" for ln in sorted(have | new)))
        os.replace(tmp, path)
    return sorted(have | new), len(new)


def sph_masks(opts, k):
    """The generic attributes (bit = location) a Switch 2 shader's header says
    it writes (vertex, domain, geometry: output map at +0x36, 4 bits each) or
    reads (pixel: input map at +0x18, one byte each). Its code area starts
    with the 0x50-byte header."""
    st, part, off, nctl, _ncode = opts.rows[k]
    with open(os.path.join(opts.extract, "parts", part), "rb") as f:
        f.seek(off + nctl)
        h = f.read(0x50)
    if st == "ps":
        return sum(1 << i for i in range(32) if h[0x18 + i])
    return sum(1 << i for i in range(32) if (h[0x36 + i // 2] >> (i & 1) * 4) & 15)


def gs_programs(opts, rows):
    """{pass-through geometry shader key: the attributes it forwards}: over
    the programs of <extract dir>/programs.tsv it is in, what the stage
    before it (domain, else vertex) writes and the pixel shader reads. The
    hardware forwards what the program links; the translator, which sees one
    shader, copies all 32 attributes without this, which costs GPU time (one
    title's shadow pass: about 6 ms a frame of 41). One not in any program
    keeps all 32. Returns ({}, None) without programs.tsv (an extraction
    made before it was written)."""
    path = os.path.join(opts.extract, "programs.tsv")
    if not os.path.exists(path):
        return {}, None
    masks, cache = {}, {}

    def m(k):
        if k == "-" or k not in rows:
            return 0
        if k not in cache:
            cache[k] = sph_masks(opts, k)
        return cache[k]

    n = 0
    with open(path) as f:
        for line in f:
            w = line.split()
            if len(w) != 5 or w[0] == "vs" or w[3] == "-" or w[3] not in rows:
                continue
            st, part, off, nctl, _ncode = rows[w[3]]
            with open(os.path.join(opts.extract, "parts", part), "rb") as g:
                g.seek(off + nctl)
                if not struct.unpack("<I", g.read(4))[0] >> 24 & 1:
                    continue
            n += 1
            before = w[2] if w[2] != "-" else w[0]
            masks[w[3]] = masks.get(w[3], 0) | (m(before) & m(w[4]))
    return masks, n


def gs_stale(opts, jobs):
    """The geometry shader jobs translated with other gs_viewport_relative or
    gs_attributes than the job has now: translated again."""
    out = []
    for j in jobs:
        if j["stage"] != "gs":
            continue
        try:
            with open(os.path.join(opts.work, "glsl", j["key"] + ".json")) as f:
                r = json.load(f)
        except (OSError, ValueError):
            continue
        if bool(r.get("gs_viewport_relative")) != bool(j.get("gs_viewport_relative")) or \
                r.get("gs_attributes") != j.get("gs_attributes"):
            out.append(j)
    return out


def image_formats(opts, jobs):
    """The jobs whose image loads need the bound format: (key, slot) -> NVN
    formats from opts.image_lines (known_images); image slot r is translator
    handle 72 + 2r. Returns the jobs changed (to translate again) and notes."""
    seen = collections.defaultdict(set)
    for line in opts.image_lines:
        p = line.split()
        seen[(p[0], int(p[1]))].add(int(p[2], 16))
    byk = {j["key"]: j for j in jobs}
    changed, notes = {}, []
    for (key, slot), fmts in sorted(seen.items()):
        j = byk.get(key)
        data = read_glsl(opts, key) if j else None
        if data is None:
            continue
        handle = 72 + 2 * slot
        src = data.decode(errors="replace")
        m = re.search(r"layout \(binding = \d+(?:, (\w+))?\) uniform \w*image\w+ (\w*_i_tcb_%X_\w*);"
                      % handle, src)
        if not m or not re.search(r"image(?:Load|Atomic\w*)\(%s\b" % re.escape(m.group(2)), src):
            continue  # stores are converted from the descriptor's format
        names = {NVN_FMT.get(x) for x in fmts}
        if None in names:
            notes.append("%s image slot %d: NVN format(s) %s have no translator format" % (
                key, slot, ", ".join(hex(x) for x in sorted(fmts))))
            continue
        if len(names) > 1:
            notes.append("%s image slot %d: bound with %d formats (%s); one module cannot "
                         "load all of them" % (key, slot, len(names), ", ".join(sorted(names))))
            continue
        name = names.pop()
        if GLSL_FMT.get(name) == m.group(1):
            continue
        fm = j.setdefault("image_formats", {})
        if fm.get(str(handle)) != name:
            fm[str(handle)] = name
            changed[key] = j
            notes.append("%s image slot %d: declared %s, bound %s" % (key, slot, m.group(1), name))
    return list(changed.values()), notes


# --- compiling -------------------------------------------------------------------------

def read_json(path):
    """A work dir file's JSON, or None: missing, or cut short (empty or
    zeros after the machine stopped before it reached the disk)."""
    try:
        with open(path) as f:
            return json.load(f)
    except (OSError, ValueError):
        return None


def nonempty(path):
    try:
        return os.path.getsize(path) > 0
    except OSError:
        return False


def write_json(path, data):
    with open(path + ".tmp", "w") as f:
        json.dump(data, f)
    os.replace(path + ".tmp", path)


def scan_metadata(path, suffix, *, stats=True):
    """Snapshot the files used in this compile pass in one directory walk."""
    out = {}
    try:
        with os.scandir(path) as entries:
            for entry in entries:
                if entry.name.endswith(suffix):
                    with contextlib.suppress(FileNotFoundError):
                        out[entry.name] = entry.stat() if stats else None
    except FileNotFoundError:
        pass
    return out


def file_stamp(stat):
    return [stat.st_size, stat.st_mtime_ns, stat.st_ctime_ns] if stat is not None else None


class SourceManifest:
    """Uncompressed GLSL identities and previously published DKSH copies."""
    VERSION = 1

    def __init__(self, work):
        self.path = os.path.join(work, "glsl-manifest.json")
        doc = read_json(self.path)
        if not isinstance(doc, dict) or doc.get("version") != self.VERSION:
            doc = {}
        sources, modules = doc.get("sources"), doc.get("modules")
        self.sources = sources if isinstance(sources, dict) else {}
        self.modules = modules if isinstance(modules, dict) else {}
        self.dirty = False

    def info(self, opts, key, metadata):
        stamp = file_stamp(metadata.get(key + ".glsl.gz"))
        entry = self.sources.get(key)
        if stamp is not None and isinstance(entry, list) and len(entry) == 3:
            digest, size, old_stamp = entry
            if stamp == old_stamp and isinstance(digest, str) and re.fullmatch(r"[0-9a-f]{40}", digest) and \
                    isinstance(size, int) and size >= 0:
                return digest, size
        data = read_glsl(opts, key)
        if data is None:
            raise FileNotFoundError(glsl_gz(opts, key))
        digest, size = hashlib.sha1(data).hexdigest(), len(data)
        if stamp is not None:
            self.sources[key] = [digest, size, stamp]
            self.dirty = True
        return digest, size

    def save(self):
        if self.dirty:
            write_json(self.path, {"version": self.VERSION, "sources": self.sources,
                                   "modules": self.modules})
            self.dirty = False


def compile_memory(size):
    """Bytes one uam compile of a GLSL source of `size` bytes is counted as: peaks measured
    on the largest shaders of two games were 0.2 to 0.7 GB for 1 to 3 MB compute shaders and
    1.4 GB for a 1.9 MB pixel shader."""
    return (128 << 20) + size * 800


def free_memory():
    """MemAvailable in bytes, or 0 when unknown. macOS has no /proc: there it is
    vm_stat's free, inactive, speculative and purgeable pages, the ones the
    system hands out without swapping."""
    if sys.platform == "darwin":
        try:
            out = subprocess.run(["/usr/bin/vm_stat"], capture_output=True, text=True,
                                 timeout=10).stdout
            page = int(re.search(r"page size of (\d+) bytes", out).group(1))
            pages = dict(re.findall(r'^"?Pages (free|inactive|speculative|purgeable)"?:\s+(\d+)',
                                    out, re.M))
            return page * sum(int(n) for n in pages.values())
        except (OSError, subprocess.SubprocessError, AttributeError, ValueError):
            return 0
    try:
        with open("/proc/meminfo") as f:
            for line in f:
                if line.startswith("MemAvailable:"):
                    return int(line.split()[1]) * 1024
    except OSError:
        pass
    return 0


def admitted_compiles(ex, workers, budget, queue, compile_group):
    """Submit largest first, backfilling from the small end when blocked.
    Reserve the waiting job's memory and a worker slot for when older work
    drains. An oversized job runs alone."""
    pending = collections.deque(queue)
    running, backfill = {}, set()
    used = borrowed = 0
    while pending or running:
        while pending and len(running) < workers:
            need, group = pending[0]
            filling = budget > 0 and bool(running) and used + need > budget
            if filling:
                small, group = pending[-1]
                if len(backfill) >= workers - 1 or used + small > budget or borrowed + small > budget - need:
                    break
                pending.pop()
                need = small
            else:
                pending.popleft()
                backfill.clear()
                borrowed = 0
            future = ex.submit(compile_group, *group)
            running[future] = need
            used += need
            if filling:
                backfill.add(future)
                borrowed += need
        done, _ = cf.wait(running, return_when=cf.FIRST_COMPLETED)
        for future in done:
            need = running.pop(future)
            used -= need
            if future in backfill:
                backfill.remove(future)
                borrowed -= need
            yield future.result()


def module_stage(path):
    """Program type of a DKSH module, or None if it cannot be read."""
    try:
        with open(path, "rb") as f:
            header = f.read(24)
            if header[:4] == b"DKSH":
                f.seek(struct.unpack_from("<I", header, 16)[0])
                return struct.unpack("<I", f.read(4))[0]
    except (OSError, struct.error):
        pass
    return None


DKSH_PROGRAM_TYPE = {"vs": 0, "ps": 1, "gs": 2, "hs": 3, "ds": 4, "cs": 5}


class Compiler:
    def __init__(self, opts):
        self.opts = opts
        self.uam_hash = opts.tools["uam"]
        self.uam_id = opts.tools.get("uam_id", "")
        self.changes = UamChanges(opts.uam, self.uam_id, known=opts.tools.get("uam_ids"))
        self.kept = 0  # results of an earlier uam its changes do not reach
        self.kept_lock = threading.Lock()
        self.env = dict(os.environ)
        self.env.setdefault("UAM_RA_RETRIES", "16")
        self.prefix = ["setarch", "-R"] if shutil.which("setarch") else []
        self.budget = opts.mem if opts.mem else free_memory() - (2 << 30)
        self.options = (opts.timeout, self.prefix, tuple(sorted(
            (k, v) for k, v in self.env.items()
            if k.startswith(("O2N_UAM_", "UAM_", "NV50_PROG_", "GLSL_TO_TGSI_", "GALLIUM_")))))
        self.cache = os.path.join(opts.work, "comp", "by-source")
        os.makedirs(self.cache, exist_ok=True)
        self.scan()

    def scan(self):
        w = self.opts.work
        self.cached = scan_metadata(self.cache, ".dksh")
        self.memos = scan_metadata(self.cache, ".json", stats=False)
        self.legacy = scan_metadata(os.path.join(w, "comp"), ".json", stats=False)
        self.aliases = scan_metadata(os.path.join(w, "dksh"), ".dksh")
        self.manifest = SourceManifest(w)

    def source_key(self, job, digest):
        cap = self.opts.maxregs.get(job["key"], 0)
        return digest, job["stage"], cap

    def cache_key(self, signature):
        return hashlib.sha256(json.dumps((signature, self.options)).encode("ascii")).hexdigest()

    def cached_txq_failures(self, groups):
        """Recover textureSize failures from a build stopped before its retry."""
        failed = {}
        for name in self.memos:
            if name[:-5] + ".dksh" in self.cached:
                continue
            memo = read_json(os.path.join(self.cache, name))
            if isinstance(memo, dict) and memo.get("uam") == self.uam_hash and memo.get("rc") and \
                    "invalid swizzle" in (memo.get("err") or ""):
                failed[name[:-5]] = (memo["rc"], memo["err"], memo.get("secs", 0), memo.get("note", ""))
        if not failed:
            return {}
        return {j["key"]: failed[key] for sig, group in groups.items()
                if (key := self.cache_key(sig)) in failed for j in group}

    def run(self, st, dst, src, cap=0):
        """(rc, text): rc < 0 for a signal (crash) or a timeout. cap: the
        register limit (0: uam's own)."""
        env = self.env
        if cap:
            env = dict(env, O2N_UAM_MAXREG=str(cap))
        try:
            r = subprocess.run(self.prefix + [self.opts.uam, "-s", UAM_STAGE[st], "-o", dst,
                                              src], capture_output=True, text=True,
                               timeout=self.opts.timeout, env=env)
            return r.returncode, (r.stderr + r.stdout).strip()
        except subprocess.TimeoutExpired:
            return -1, "error: uam timeout after %d s" % self.opts.timeout

    def reusable(self, memo, signature, data, module, stat):
        digest, stage, cap = signature
        if not isinstance(memo, dict) or "rc" not in memo or memo.get("glsl") != digest or \
                memo.get("maxreg", 0) != cap or memo.get("stage", stage) != stage:
            return False
        if memo["rc"] == 0 and (stat is None or stat.st_size == 0):
            return False
        if memo.get("uam") == self.uam_hash:
            return True
        if memo["rc"] == 0 and not memo.get("note") and self.changes.keeps(memo, data(), module):
            with self.kept_lock:
                self.kept += 1
            return True
        return False

    def compile(self, signature, group):
        """Reuse or compile one source, then publish it under the shader keys."""
        digest, stage, cap = signature
        w = self.opts.work
        key = group[0]["key"]
        name = self.cache_key(signature)
        module = os.path.join(self.cache, name + ".dksh")
        memo = os.path.join(self.cache, name + ".json")
        stat = self.cached.get(name + ".dksh")

        @functools.lru_cache(maxsize=1)
        def data():
            return read_glsl(self.opts, key)

        m = read_json(memo) if name + ".json" in self.memos else None
        if not self.reusable(m, signature, data, module, stat):
            # Legacy memos have no compiler options. Use them with
            # the default options, checking the stage of successful modules.
            m = None
            if self.options == (3600, self.prefix, (("UAM_RA_RETRIES", "16"),)):
                for job in group:
                    k = job["key"]
                    if k + ".json" not in self.legacy:
                        continue
                    src = os.path.join(w, "dksh", k + ".dksh")
                    old = read_json(os.path.join(w, "comp", k + ".json"))
                    if isinstance(old, dict) and old.get("rc") == 0 and \
                            module_stage(src) != DKSH_PROGRAM_TYPE[stage]:
                        continue
                    if not self.reusable(old, signature, data, src, self.aliases.get(k + ".dksh")):
                        continue
                    m = dict(old, stage=stage)
                    with contextlib.suppress(FileNotFoundError):
                        os.unlink(memo)
                    if m["rc"] == 0:
                        shutil.copyfile(src, module + ".tmp")
                        os.replace(module + ".tmp", module)
                    else:
                        with contextlib.suppress(FileNotFoundError):
                            os.unlink(module)
                    write_json(memo, m)
                    break
            if m is None:
                m = self.build(key, stage, module, memo, digest, data(), cap)
            stat = os.stat(module) if m["rc"] == 0 else None

        for job in group:
            k = job["key"]
            target = os.path.join(w, "dksh", k + ".dksh")
            per_key = os.path.join(w, "comp", k + ".json")
            if m["rc"] == 0:
                record = [name, file_stamp(stat), file_stamp(self.aliases.get(k + ".dksh"))]
                if record[2] is not None and record == self.manifest.modules.get(k):
                    continue
                # Keep the canonical module independent of legacy per-key writes.
                with contextlib.suppress(FileNotFoundError):
                    os.unlink(per_key)
                shutil.copyfile(module, target + ".tmp")
                os.replace(target + ".tmp", target)
                self.manifest.modules[k] = [name, record[1], file_stamp(os.stat(target))]
                self.manifest.dirty = True
                if k == key:
                    write_json(per_key, m)
            elif k + ".dksh" in self.aliases:
                with contextlib.suppress(FileNotFoundError):
                    os.unlink(per_key)
                with contextlib.suppress(FileNotFoundError):
                    os.unlink(target)
        return group, m["rc"], m.get("err", ""), m.get("secs", 0), m.get("note", "")

    def build(self, key, stage, module, memo, digest, data, cap):
        src = os.path.join(self.opts.work, "tmp", key + ".glsl")
        dst = src + ".dksh"
        with contextlib.suppress(FileNotFoundError):
            os.unlink(dst)
        with open(src, "wb") as f:
            f.write(data)
        try:
            result = self._compile(key, stage, src, dst, digest, data, cap)
            with contextlib.suppress(FileNotFoundError):
                os.unlink(memo)
            if result["rc"] == 0:
                os.replace(dst, module)
            else:
                with contextlib.suppress(FileNotFoundError):
                    os.unlink(module)
            write_json(memo, result)
            return result
        finally:
            os.unlink(src)
            with contextlib.suppress(FileNotFoundError):
                os.unlink(dst)

    def _compile(self, key, st, src, dst, h, data, cap):
        t0 = time.time()
        rc, err = self.run(st, dst, src, cap)
        note = ""
        if rc < 0:
            npsrc = os.path.join(self.opts.work, "tmp", key + ".np.glsl")
            with open(npsrc, "w") as g:
                g.write(PRECISE.sub("", data.decode(errors="replace")))
            try:
                rc2, err2 = self.run(st, dst, npsrc, cap)
            finally:
                os.unlink(npsrc)
            if rc2 == 0:
                last = err.splitlines()[-1] if err.strip() else "no message"
                rc, note = 0, "compiled without 'precise' (%s)" % last[:120]
            else:
                err = err + "; without precise: " + err2[:300]
        if rc != 0 and os.path.exists(dst):
            os.unlink(dst)
        out = {"glsl": h, "stage": st, "uam": self.uam_hash, "rc": rc, "err": err[:2000],
               "secs": round(time.time() - t0, 2), "note": note}
        if self.uam_id:
            out["uam_id"] = self.uam_id
        if cap:
            out["maxreg"] = cap
        return out


def compile_all(opts, comp, todo, *, resume_retry=None):
    """Each distinct GLSL source, stage and register cap once, largest first."""
    if not todo:
        return set()
    c = Compiler(opts)
    os.makedirs(os.path.join(opts.work, "tmp"), exist_ok=True)
    sources = scan_metadata(os.path.join(opts.work, "glsl"), ".glsl.gz")
    groups, sizes = collections.defaultdict(list), {}
    for j in todo:
        digest, size = c.manifest.info(opts, j["key"], sources)
        signature = c.source_key(j, digest)
        groups[signature].append(j)
        sizes[signature] = size
    c.manifest.save()
    retried = set()
    if resume_retry is not None:
        failed = c.cached_txq_failures(groups)
        if failed:
            retried = resume_retry(failed)
            if retried:
                comp.update((key, failed[key]) for key in retried)
                groups = {sig: [j for j in group if j["key"] not in retried]
                          for sig, group in groups.items()}
                c.scan()
    queue = [(compile_memory(sizes[sig]), (sig, groups[sig]))
             for sig in sorted(groups, key=sizes.get, reverse=True) if groups[sig]]
    lab = getattr(opts, "label", "")
    print("o2n_shbuild: %s%d shaders, %d distinct GLSL sources (compiled once each; earlier "
          "results with the same source and uam are reused)" % (lab, len(todo), len(queue)),
          flush=True)
    done, shown = 0, time.monotonic()
    print("o2n_shbuild: %scompiled 0 of %d" % (lab, len(queue)), flush=True)
    with cf.ThreadPoolExecutor(opts.j) as ex:
        for group, rc, err, secs, note in admitted_compiles(ex, opts.j, c.budget, queue, c.compile):
            for i, j in enumerate(group):
                comp[j["key"]] = (rc, err, 0.0 if i else secs, note)
            done += 1
            now = time.monotonic()
            if done == len(queue) or now - shown >= 2:
                shown = now
                print("o2n_shbuild: %scompiled %d of %d" % (lab, done, len(queue)), flush=True)
    c.manifest.save()
    save_learned(opts, c.changes.learned)
    if c.kept:
        print("o2n_shbuild: %s%d of %d sources kept from an earlier uam: its changes do not "
              "reach them (tools/shaders/uam/changes.json)" % (lab, c.kept, len(queue)),
              flush=True)
    return retried


def txq_retry(opts, jobs, comp, fails, rounds=4):
    """uam rejects textureSize(sampler2D).b when the texture is really 3D: the
    translator could not know (TXQ has no type) and took 2D. The handle is
    typed as the shader's image of that handle, else Texture3D, and the
    shader translated again, up to `rounds` times."""
    byk = {j["key"]: j for j in jobs}
    gd = os.path.join(opts.work, "glsl")
    retried = set()
    journal = os.path.join(opts.work, "txq_pending.json")
    pending = read_json(journal)
    if not isinstance(pending, dict):
        pending = {}

    def retry(todo):
        # Record the options before publishing GLSL. A stop between the
        # translation, jobs.json and the compile can replay this pass.
        pending.update((j["key"], j["sampler_types"]) for j in todo)
        write_json(journal, pending)
        translate(opts, todo, fails)
        save_jobs(opts, jobs)
        ok = [j for j in todo if j["key"] not in fails]
        compile_all(opts, comp, ok)
        for j in todo:
            key = j["key"]
            retried.add(key)
            del pending[key]
        if pending:
            write_json(journal, pending)
        else:
            os.unlink(journal)
        return ok

    interrupted = [j for j in jobs if j["key"] in pending]
    if interrupted:
        for j in interrupted:
            j["sampler_types"] = pending[j["key"]]
        retry(interrupted)
    for rnd in range(rounds):
        todo = []
        for k, (rc, err, _s, _n) in list(comp.items()):
            if rc == 0 or "invalid swizzle" not in err:
                continue
            elines = [int(m.group(1)) - 1
                      for m in re.finditer(r"0:(\d+)\(\d+\): error: invalid swizzle", err)]
            if not elines:
                continue
            lines = read_glsl(opts, k).decode(errors="replace").splitlines()
            img_type = {}
            try:
                with open(os.path.join(gd, k + ".json")) as f:
                    for im in json.load(f).get("images", []):
                        img_type[str(im["handle"])] = im["type"]
            except (OSError, ValueError, KeyError):
                pass
            j = byk[k]
            types = j.setdefault("sampler_types", {})
            added = False
            for ln in elines:
                for _name, hx in TXQ_NAME.findall(lines[ln] if ln < len(lines) else ""):
                    hk = str(int(hx, 16))
                    want = img_type.get(hk, "Texture3D")
                    if want.startswith("Texture2D") and "Array" not in want:
                        want = "Texture3D"
                    if types.get(hk) != want:
                        types[hk] = want
                        added = True
            if added:
                todo.append(j)
        if not todo:
            break
        ok = retry(todo)
        print("o2n_shbuild: textureSize retry %d: %d translated again, %d compile now" % (
            rnd + 1, len(todo), sum(comp[j["key"]][0] == 0 for j in ok)), flush=True)
    return retried


# --- second version (without the predicated block step) --------------------------

def warps(gprs):
    """Warps of a shader on an SM by its registers (uam's own estimate)."""
    g = (max(gprs, 4) + 7) & ~7
    return 4 * min(16, 16384 // (g * 32))


def dksh_cost(path):
    """(local memory per warp, -warps, code bytes) of a single-program uam
    module: the smaller, the better."""
    with open(path, "rb") as f:
        b = f.read(4096)
    _magic, _hs, _cs, codes, poff, _np = struct.unpack_from("<6I", b, 0)
    _type, _entry, gprs, _c1off, _c1size, scratch = struct.unpack_from("<6I", b, poff)
    return scratch, -warps(gprs), codes


def second_version(opts, jobs, comp, fails, redo):
    """Translates jobs again without the predicated block step in <work>/b,
    compiles each GLSL that differs from the first version's and picks the
    better module (see "Second version" above). redo: keys the first version
    translated in this run (their second version is made again too).
    Returns {key: why} of the modules taken, linked into b/pick/; a shader
    only the second version builds moves from fails to comp."""
    bo = Opts.__new__(Opts)
    bo.__dict__.update(opts.__dict__)
    bo.work, bo.label = os.path.join(opts.work, "b"), "second version: "
    for sub in ("glsl", "dksh", "comp"):
        os.makedirs(os.path.join(bo.work, sub), exist_ok=True)
    host = dict(opts.host_answers)
    host[HOIST_OFF] = False
    bo.host = os.path.join(bo.work, "host.json")
    if read_json(bo.host) != host:
        with open(bo.host + ".tmp", "w") as f:
            json.dump(host, f, sort_keys=True)
        os.replace(bo.host + ".tmp", bo.host)
    bo.tools = tool_hashes(bo)
    ind = os.path.join(bo.work, "in")
    shutil.rmtree(ind, ignore_errors=True)
    bjobs = []
    for j in jobs:
        c = dict(j, code=os.path.join(ind, j["key"] + ".code"))
        if "c1" in j:
            c["c1"] = os.path.join(ind, j["key"] + ".c1")
        bjobs.append(c)
    stamp = os.path.join(bo.work, "tools.json")
    before = read_json(stamp)
    known_uams(bo.tools, before)
    bfails = load_fails(bo)
    gd = os.path.join(bo.work, "glsl")
    stamped = before.get("xlate") if isinstance(before, dict) else None
    new, bfails, resumed = translation_plan(
        bo.work, bjobs, bo.tools["xlate"], stamped, bfails,
        lambda j: j["key"] in redo or
        (not os.path.exists(os.path.join(gd, j["key"] + ".json")) and j["key"] not in bfails))
    print("o2n_shbuild: second version (without the predicated block step): %d to translate%s" %
          (len(new), " (%d done before a stop)" % resumed if resumed else ""), flush=True)
    done = read_done(bo.work)[1] if resumed else set()
    translate(bo, new, bfails, log=stamped != bo.tools["xlate"],
              reuse=[j for j in bjobs if j["key"] in done])
    finish_translation(bo.work, bo.tools)

    def same(j):  # a GLSL equal to the first version's is not kept
        k = j["key"]
        b = read_glsl(bo, k)
        if b is not None and k not in fails and b == read_glsl(opts, k):
            for p in (glsl_gz(bo, k), os.path.join(bo.work, "dksh", k + ".dksh"),
                      os.path.join(bo.work, "comp", k + ".json")):
                with contextlib.suppress(OSError):
                    os.unlink(p)
    with cf.ThreadPoolExecutor(opts.j) as ex:  # all of them: the first version may have changed too
        list(ex.map(same, [j for j in bjobs if j["key"] not in bfails and
                           os.path.exists(glsl_gz(bo, j["key"]))]))
    todo = [j for j in bjobs if j["key"] not in bfails and os.path.exists(glsl_gz(bo, j["key"]))]
    bcomp = {}
    compile_all(bo, bcomp, todo)
    pick_dir = os.path.join(bo.work, "pick")
    shutil.rmtree(pick_dir, ignore_errors=True)
    os.makedirs(pick_dir)
    picked = {}
    for j in todo:
        k = j["key"]
        if bcomp[k][0] != 0 or (bcomp[k][3] and k not in fails and comp.get(k, (1,))[0] == 0):
            continue  # failed, or built only without 'precise' where the first version did not need that
        bd = os.path.join(bo.work, "dksh", k + ".dksh")
        ad = os.path.join(opts.work, "dksh", k + ".dksh")
        if k in fails or comp.get(k, (1,))[0] != 0 or not nonempty(ad):
            why = "only this version builds"
        else:
            ca, cb = dksh_cost(ad), dksh_cost(bd)
            if cb >= ca:
                continue
            why = ("less local memory" if cb[0] < ca[0] else "more warps" if cb[1] < ca[1]
                   else "fewer instructions")
        try:
            os.link(bd, os.path.join(pick_dir, k + ".dksh"))
        except OSError:
            shutil.copyfile(bd, os.path.join(pick_dir, k + ".dksh"))
        picked[k] = why
        if why == "only this version builds":
            fails.pop(k, None)
            comp[k] = bcomp[k]
    opts.second_stats = (len(todo), len(bjobs))
    for sub in ("in", "tmp"):
        with contextlib.suppress(OSError):
            os.rmdir(os.path.join(bo.work, sub))
    return picked


def norm(msg):
    msg = re.sub(r"0x[0-9a-fA-F]+|\b[0-9a-f]{16}\b|\b\d+\b", "N", msg)
    return re.sub(r"'[^']*'", "'X'", msg)[:160]


def main():
    # A build reads from every extraction part with wanted shaders, all open
    # at once (make_jobs, write_inputs), one part per large RomFS file with
    # any, or per batch of small ones: more than the 256 files macOS allows by
    # default on a large dump. The hard limit can be
    # unlimited there while setrlimit refuses more than kern.maxfilesperproc,
    # hence the cap.
    try:
        import resource
        soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
        want = 10240 if hard == resource.RLIM_INFINITY else min(hard, 10240)
        if soft != resource.RLIM_INFINITY and soft < want:
            resource.setrlimit(resource.RLIMIT_NOFILE, (want, hard))
    except (ImportError, ValueError, OSError):
        pass  # Windows has no resource module; a refused raise keeps the limit
    opts = Opts(sys.argv[1:])
    for sub in ("glsl", "dksh", "comp"):
        os.makedirs(os.path.join(opts.work, sub), exist_ok=True)
    rows = load_extract(opts.extract)
    keys, unknown = wanted(opts, rows)
    if unknown:
        print("o2n_shbuild: %d listed key(s) are not in the extraction (first: %s)" % (
            len(unknown), unknown[0]), flush=True)
    opts.rows = rows
    opts.image_lines, img_new = known_images(opts, rows)
    if opts.image_lines:
        print("o2n_shbuild: %d image format line(s) known for this extraction (%d new; "
              "%s)" % (len(opts.image_lines), img_new,
                       os.path.join(opts.extract, "shader-images.txt")), flush=True)
    opts.gs_masks, nprog = gs_programs(opts, rows)
    if nprog is None:
        print("o2n_shbuild: no programs.tsv in the extraction (made before it was written): "
              "pass-through geometry shaders copy all 32 attributes; extract again",
              flush=True)
    elif opts.gs_masks:
        print("o2n_shbuild: %d pass-through geometry shader(s) forward what %d program(s) of "
              "programs.tsv pass on" % (len(opts.gs_masks), nprog), flush=True)
    jobs = make_jobs(opts, rows, keys)
    # Inputs are written per batch; ones left by a stopped run go.
    shutil.rmtree(os.path.join(opts.work, "in"), ignore_errors=True)
    opts.tools = tool_hashes(opts)
    stamp = os.path.join(opts.work, "tools.json")
    before = read_json(stamp)
    if not isinstance(before, dict):  # none, or one that cannot be read: built again
        before = {}
    known_uams(opts.tools, before)
    fails = load_fails(opts)
    gd = os.path.join(opts.work, "glsl")
    new_xlate = before.get("xlate") != opts.tools["xlate"]
    new, fails, resumed = translation_plan(
        opts.work, jobs, opts.tools["xlate"], before.get("xlate"), fails,
        lambda j: not os.path.exists(os.path.join(gd, j["key"] + ".json")) and j["key"] not in fails)
    if resumed:
        print("o2n_shbuild: going on with the translation a stopped build began (%d shaders "
              "done)" % resumed, flush=True)
    elif new_xlate and before:
        print("o2n_shbuild: the translator changed since this work dir was built: every "
              "shader is translated again", flush=True)
    if before and before.get("uam") != opts.tools["uam"]:
        ch = UamChanges(opts.uam, opts.tools["uam_id"], known=opts.tools["uam_ids"])
        if ch.steps(ch.id_of(before.get("uam"), before.get("uam_id"))) is None:
            print("o2n_shbuild: uam changed since this work dir was built: every source is "
                  "compiled again", flush=True)
        else:
            print("o2n_shbuild: uam changed since this work dir was built: a source is "
                  "compiled again where its changes reach it (tools/shaders/uam/changes.json)",
                  flush=True)
    print("o2n_shbuild: %d shaders, %d to translate" % (len(jobs), len(new)), flush=True)
    done = read_done(opts.work)[1] if resumed else set()
    translate(opts, new, fails, log=new_xlate, reuse=[j for j in jobs if j["key"] in done])
    redo = {j["key"] for j in new}
    finish_translation(opts.work, opts.tools)
    plain = scan_metadata(gd, ".glsl", stats=False)  # from older runs
    pack_all_glsl(opts, [j["key"] for j in jobs if j["key"] + ".glsl" in plain])
    stale = gs_stale(opts, [j for j in jobs if j["key"] not in fails])
    if stale:
        print("o2n_shbuild: %d geometry shader(s) translated again with their new layer or "
              "attribute fields" % len(stale), flush=True)
        translate(opts, stale, fails)
        redo.update(j["key"] for j in stale)
    again, img_notes = image_formats(opts, jobs)
    if again:
        print("o2n_shbuild: %d shader(s) translated again with their bound image formats" %
              len(again), flush=True)
        translate(opts, again, fails)
        redo.update(j["key"] for j in again)
        save_jobs(opts, jobs)
    comp = {}
    retried = txq_retry(opts, jobs, comp, fails, rounds=0)
    retried.update(compile_all(opts, comp, [j for j in jobs if j["key"] not in fails and
                                           j["key"] not in retried],
                               resume_retry=lambda cached: txq_retry(opts, jobs, cached, fails)))
    retried.update(txq_retry(opts, jobs, comp, fails))
    picked = second_version(opts, jobs, comp, fails, redo | retried) if opts.second else {}
    jobs = jobs + build_swaps(opts, jobs, comp, fails)

    stat = collections.defaultdict(collections.Counter)
    xclass, cclass = collections.Counter(), collections.Counter()
    no_precise = []
    with open(os.path.join(opts.work, "results.tsv"), "w") as f, \
            open(os.path.join(opts.work, "failed.txt"), "w") as bad:
        f.write("key\tstage\tresult\tdetail\n")
        for j in jobs:
            k, st = j["key"], j["stage"]
            if k in fails:
                res, det = "translate_failed", "%s @ %s" % fails[k]
                xclass[(st, norm(fails[k][0]))] += 1
            else:
                rc, err, secs, note = comp[k]
                if rc == 0:
                    extra = [note] if note else []
                    if j.get("swap_of"):
                        extra.append("replaces %s (shader_swap)" % j["swap_of"])
                    if k in retried:
                        extra.append("textureSize types %s" % json.dumps(j.get("sampler_types")))
                    if j.get("image_formats"):
                        extra.append("image formats %s" % json.dumps(j["image_formats"]))
                    if k in picked:
                        extra.append("second version: %s" % picked[k])
                    res, det = "ok", "; ".join(["uam %.1f s" % secs] + extra)
                    if note:
                        no_precise.append(k)
                else:
                    first = next((ln for ln in err.splitlines() if "rror" in ln), err[:200])
                    res, det = "uam_failed", first
                    cclass[(st, norm(first))] += 1
            stat[st][res] += 1
            det = det.replace("\t", " ").replace("\n", " ")
            f.write("%s\t%s\t%s\t%s\n" % (k, st, res, det))
            if res != "ok":
                bad.write("%s\t%s\t%s\t%s\n" % (k, st, res, det))
    lines = []
    if unknown:
        lines.append("listed keys not in the extraction: %d" % len(unknown))
    tot = collections.Counter()
    for st in sorted(stat):
        c = stat[st]
        n = sum(c.values())
        tot.update(c)
        lines.append("%s: %d, ok %d, translation failed %d, uam failed %d" % (
            st, n, c["ok"], c["translate_failed"], c["uam_failed"]))
    lines.append("all: %d, ok %d, failed %d (failed.txt)" % (
        sum(tot.values()), tot["ok"], sum(tot.values()) - tot["ok"]))
    if opts.second:
        why = collections.Counter(picked.values())
        lines.append("second version (without the predicated block step): %d of %d shaders "
                     "differ; taken for %d (%s)" % (
                         opts.second_stats[0], opts.second_stats[1], len(picked),
                         ", ".join("%s %d" % (w, why[w]) for w in (
                             "less local memory", "more warps", "fewer instructions",
                             "only this version builds")) or "none"))
    if no_precise:
        lines.append("compiled without 'precise' after a uam crash or timeout: %d (%s)" % (
            len(no_precise), " ".join(no_precise[:20])))
    if img_notes:
        lines.append("image formats:")
        lines += ["  " + n for n in img_notes]
    if xclass:
        lines.append("translation failures:")
        lines += ["  %5d %s %s" % (c, st, m) for (st, m), c in xclass.most_common(40)]
    if cclass:
        lines.append("uam failures:")
        lines += ["  %5d %s %s" % (c, st, m) for (st, m), c in cclass.most_common(40)]
    with open(os.path.join(opts.work, "summary.txt"), "w") as f:
        f.write("\n".join(lines) + "\n")
    print("\n".join(lines), flush=True)

    for sub in ("in", "tmp"):
        with contextlib.suppress(OSError):
            os.rmdir(os.path.join(opts.work, sub))

    if opts.pack:
        os.makedirs(os.path.dirname(os.path.abspath(opts.pack)), exist_ok=True)
        cmd = [sys.executable, "-I", SHPACK]
        if opts.part_mib:
            cmd += ["--part-mib", opts.part_mib]
        if opts.fix_pack:
            cmd.append("--fix-pack")
        cmd.append(opts.pack)
        if picked:  # the second version's modules taken, ahead of the first version's
            cmd.append("%s:%s" % (os.path.join(opts.work, "b", "pick"),
                                  os.path.join(opts.work, "b", "glsl")))
        cmd.append("%s:%s" % (os.path.join(opts.work, "dksh"), gd))
        r = subprocess.call(cmd)
        if r:
            die("o2n_shpack.py failed (%d)" % r)
        write_uam_record(opts.pack, opts.tools)
        # The pass-through geometry shaders the replay can fold into plain
        # draws, beside the pack (entries for shaders not in this work dir
        # stay).
        r = subprocess.call([sys.executable, "-I", GSFOLD, "--update",
                             os.path.join(os.path.dirname(os.path.abspath(opts.pack)), "shaders.gsfold"),
                             gd])
        if r:
            die("o2n_gsfold.py failed (%d)" % r)
    # Everything written to the disk now: a machine that stops soon after
    # (WSL shutting down when its last program ends) would otherwise lose
    # the newest files and leave them empty.
    os.sync()
    return 0 if tot["ok"] == sum(tot.values()) else 1


if __name__ == "__main__":
    sys.exit(main())
