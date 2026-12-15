"""Reads game profiles (docs/profile.md) for scripts/pack-game.py and
scripts/sdftp.py.

A profile is a folder, games/<folder>/ in the repository:

  profile.ini        the title keys (name, title ID, save sizes) and the
                     game's own keys (memory, switches)
  patches/*.ini      more of the game's keys: patches, option sets, sizes;
                     read in name order, which is the order of the settings
                     app's rows
  local.ini          git-ignored: the paths on this machine (the dump's
                     ExeFS, the icon, the shader and movie packs)

A profile made for several updates of the game keeps what belongs to one
update in versions/<version>/ (0: the base game): version.ini (its
module_id lines, and keys of its own), patches/*.ini (a file named like a
shared one takes its place), asm/ and custom_shaders/. profile.ini then
names no version: the files are read for the version of the chosen dump
(chosen_version), as if profile.ini said `version = <version>`.

The files read as one, in that order. One .ini file not named profile.ini
holding all of it is a profile too.
"""
import os
import re
import struct

PROFILE_NAME = "profile.ini"
LOCAL_NAME = "local.ini"
PATCH_DIR = "patches"
VERSIONS_DIR = "versions"  # versions/<version>/ of a profile of several updates
VERSION_NAME = "version.ini"
# The title keys a version's version.ini may hold (the others are shared).
VERSION_TITLE_KEYS = ("module_id", "game_version")
# games/local.ini.template: what local.ini holds, with comments; copied by
# hand for a game already in games/, filled in by pack-game.py new.
TEMPLATE = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
                        "games", LOCAL_NAME + ".template")
# Only in profile.ini of a profile folder: make game reads them.
TITLE_KEYS = ("name", "folder", "title_id", "version", "author", "display_version",
              "save_size", "save_journal_size", "module_id", "game_version", "experimental",
              "overclocking")
# overclocking = required: the game needs the console overclocked to play
# well (the desktop app lists such games apart); the default not_required.
OVERCLOCKING = ("not_required", "required")
# Only in local.ini of a profile folder: paths on this machine, the
# handheld clocks asked for on this console (game.ini's handheld_clocks) and
# how the movies are re-encoded (the desktop app's Movies row).
PATH_KEYS = ("exefs", "icon", "shader_pack", "movie_pack")
CLOCKS = ("retail", "memory_1600", "system")  # the first is the default
MOVIE_DEFAULTS = {"movie_size": "1280x720", "movie_fps": "30"}
MOVIE_MAX = (1280, 720)  # the largest movie_size (o2n_movies.py --max)
LOCAL_KEYS = PATH_KEYS + ("handheld_clocks", "movie_size", "movie_fps")
# Local keys older desktop apps wrote: still taken, no longer read (the app
# always re-encodes to MOVIE_DEFAULTS).
UNUSED_LOCAL_KEYS = ("movie_size", "movie_fps")
# Profile keys that are gone, and what replaced them; a line with one is
# refused. The runtime refuses those a game.ini could carry too (k_gone in
# src/common/config.c).
GONE_KEYS = {
    "reclaim_own": "the runtime gives back what the game maps itself on its own now",
    "gpu_compute_order": "the runtime no longer adds those barriers",
    "movie_max_rate": "the movie bitrate cap follows the chosen size and frame rate now",
}


def movie_problem(k, v):
    """Why v is not a value of movie_size or movie_fps, or None."""
    if k == "movie_size":
        m = re.fullmatch(r"(\d+)x(\d+)", v)
        if not m or not all(16 <= int(x) <= mx for x, mx in zip(m.groups(), MOVIE_MAX)):
            return "movie_size must be WIDTHxHEIGHT, at most %dx%d, such as 960x540" % MOVIE_MAX
    elif k == "movie_fps":
        if v != "original" and not (v.isdigit() and 1 <= int(v) <= 240):
            return "movie_fps must be a frame rate (such as 30) or original"
    return None


class ProfileError(Exception):
    pass


def profile_folder(path):
    """The profile folder of `path` (a folder or its profile.ini), or None
    for a profile of one file."""
    if os.path.isdir(path):
        return path
    return os.path.dirname(path) if os.path.basename(path) == PROFILE_NAME else None


def versions(path):
    """The versions a profile folder holds in versions/<version>/, in order;
    [] for a profile made for one version (profile.ini's version)."""
    folder = profile_folder(path)
    vdir = os.path.join(folder, VERSIONS_DIR) if folder else None
    try:
        names = os.listdir(vdir) if vdir else []
    except OSError:
        return []
    return sorted(int(n) for n in names
                  if n.isdigit() and os.path.isdir(os.path.join(vdir, n)))


def version_dir(path, version=None):
    """versions/<version>/ of the version the profile is read for, or None
    for a profile of one version."""
    v = chosen_version(path) if version is None else version
    folder = profile_folder(path)
    return None if v is None or not folder else os.path.join(folder, VERSIONS_DIR, str(v))


def game_versions(path):
    """The game's own name of each version the profile is made for
    (game_version, such as 1.1.1), {version: name}; a version without one is
    left out."""
    out = {}
    for v in versions(path) or [None]:
        keys = {}
        for _at, line in lines(path, v):
            k, val = [x.strip() for x in line.split("=", 1)]
            keys[k] = val.split(" #", 1)[0].strip()
        try:
            ver = int(keys.get("version", ""), 0)
        except ValueError:
            continue
        if keys.get("game_version"):
            out[ver] = keys["game_version"]
    return out


def local_exefs(path):
    """The exefs path local.ini names, or ""."""
    folder = profile_folder(path)
    try:
        with open(os.path.join(folder, LOCAL_NAME)) as f:
            for line in f:
                k, _, v = line.partition("=")
                if k.strip() == "exefs":
                    return v.split(" #", 1)[0].strip()
    except (OSError, TypeError):
        pass
    return ""


def dump_version(exefs):
    """The version an exefs path names (<root>/base/exefs: 0,
    <root>/updates/<n>/exefs: n), or None."""
    e = os.path.abspath(os.path.expanduser(exefs)).rstrip("/\\")
    up = os.path.dirname(e)
    if os.path.basename(e) != "exefs":
        return None
    if os.path.basename(up) == "base":
        return 0
    if os.path.basename(up).isdigit() and os.path.basename(os.path.dirname(up)) == "updates":
        return int(os.path.basename(up))
    return None


# A build keeps the version it started with while the choice changes
# (O2N_PROFILE_VERSION=<folder>:<version>, set by the desktop app's engine
# for itself and the tools it starts).
PIN_ENV = "O2N_PROFILE_VERSION"


def chosen_version(path):
    """The version a profile of several versions is read for: the pinned
    one (PIN_ENV), else the chosen dump's (local_version). None for a
    profile of one version."""
    vs = versions(path)
    if not vs:
        return None
    folder, _, v = os.environ.get(PIN_ENV, "").rpartition(":")
    if folder and folder == os.path.basename(os.path.normpath(profile_folder(path))) and \
            v.isdigit() and int(v) in vs:
        return int(v)
    return local_version(path)


def local_version(path):
    """The version of the dump local.ini chooses, for a profile of several
    versions (version_for), else None."""
    return version_for(path, local_exefs(path)) if versions(path) else None


def version_for(path, exefs):
    """The version a profile of several versions is read for with the dump
    at `exefs`: its updates/<n> or base folder's, else the one whose
    module_id lines its code matches, else the newest."""
    vs = versions(path)
    v = matching_version(path, os.path.expanduser(exefs)) if exefs else None
    return vs[-1] if v is None else v


def matching_version(path, exefs):
    """The version of a profile of several versions that the dump at `exefs`
    is: its updates/<n> or base folder's, else the one whose module_id
    lines its code matches (a code it can read), else None."""
    vs = versions(path)
    v = dump_version(exefs)
    if v in vs:
        return v
    for v in reversed(vs):
        ids = [m for m, _ in module_ids(path, v) if not m.startswith("nro")]
        if ids and dump_mismatch(path, exefs, v) is None and \
                any(nso_module_id(os.path.join(exefs, m)) is not None for m in ids):
            return v
    return None


def files(path, version=None):
    """The profile's files in reading order: [(file, kind)], kind 'single',
    'title', 'version', 'patches' or 'local'. A profile of several versions
    is read for `version`, else the chosen one (chosen_version)."""
    if os.path.isdir(path):
        path = os.path.join(path, PROFILE_NAME)
    if os.path.basename(path) != PROFILE_NAME:
        return [(path, "single")]
    folder = os.path.dirname(path)
    out = [(path, "title")]
    vdir = version_dir(path, version) if versions(path) else None
    if vdir:
        out.append((os.path.join(vdir, VERSION_NAME), "version"))
    # Shared patches, and the version's (a file of the same name replaces
    # the shared one), in name order: the order of the settings app's rows.
    patch = {}
    for d in [os.path.join(folder, PATCH_DIR)] + ([os.path.join(vdir, PATCH_DIR)] if vdir else []):
        if os.path.isdir(d):
            patch.update((n, os.path.join(d, n)) for n in os.listdir(d)
                         if n.endswith(".ini") and not n.startswith("."))
    out += [(patch[n], "patches") for n in sorted(patch)]
    local = os.path.join(folder, LOCAL_NAME)
    if os.path.exists(local):
        out.append((local, "local"))
    return out


def lines(path, version=None):
    """The profile's key lines in reading order: [(at, line)], line stripped,
    at '<file> line <n>' for messages. A key in the wrong file of a profile
    folder raises ProfileError. A profile of several versions gets a line
    `version = <version>` for the version it is read for."""
    out = []
    several = bool(versions(path)) and profile_folder(path) is not None
    for fpath, kind in files(path, version):
        if kind == "version":
            v = os.path.basename(os.path.dirname(fpath))
            out.append(("%s (the folder's name)" % os.path.dirname(fpath), "version = %s" % v))
            if not os.path.exists(fpath):
                continue  # a version may have no keys of its own
        try:
            with open(fpath) as f:
                text = f.read().splitlines()
        except OSError as e:
            raise ProfileError("cannot read profile %s (%s)" % (fpath, e))
        for n, line in enumerate(text, 1):
            line = line.strip()
            if not line or line[0] in "#;" or "=" not in line:
                continue
            at = "%s line %d" % (fpath, n)
            k = line.split("=", 1)[0].strip()
            if k in GONE_KEYS:
                raise ProfileError("%s: %s is gone: %s. Delete the line (docs/profile.md)" %
                                   (at, k, GONE_KEYS[k]))
            if kind == "local" and k not in LOCAL_KEYS:
                raise ProfileError("%s: %s does not go in %s, which holds only this machine's "
                                   "paths and choices (%s)" % (at, k, LOCAL_NAME,
                                                               ", ".join(LOCAL_KEYS)))
            if kind in ("title", "patches") and k in LOCAL_KEYS:
                raise ProfileError("%s: %s is %s: put it in %s next to %s (git-ignored)" %
                                   (at, k, "a path on this machine" if k in PATH_KEYS
                                    else "a choice for this console", LOCAL_NAME, PROFILE_NAME))
            if k == "experimental":
                v = line.split("=", 1)[1].split(" #", 1)[0].strip().lower()
                if v not in ("0", "1", "yes", "no", "true", "false", "on", "off"):
                    raise ProfileError("%s: experimental must be 1 or 0" % at)
            if k == "overclocking":
                v = line.split("=", 1)[1].split(" #", 1)[0].strip()
                if v not in OVERCLOCKING:
                    raise ProfileError("%s: overclocking must be %s or %s" %
                                       (at, OVERCLOCKING[0], OVERCLOCKING[1]))
            if k == "handheld_clocks":
                v = line.split("=", 1)[1].split(" #", 1)[0].strip()
                if v not in CLOCKS:
                    raise ProfileError("%s: handheld_clocks must be %s or %s" %
                                       (at, ", ".join(CLOCKS[:-1]), CLOCKS[-1]))
            if k in MOVIE_DEFAULTS:
                problem = movie_problem(k, line.split("=", 1)[1].split(" #", 1)[0].strip())
                if problem:
                    raise ProfileError("%s: %s" % (at, problem))
            if kind == "patches" and k in TITLE_KEYS:
                raise ProfileError("%s: %s goes in %s" % (at, k, PROFILE_NAME))
            if kind == "title" and several and k in ("version",) + VERSION_TITLE_KEYS:
                raise ProfileError("%s: %s goes in %s/<version>/%s of a profile with %s/ "
                                   "(the version is the folder's name)" % (
                                       at, k, VERSIONS_DIR, VERSION_NAME, VERSIONS_DIR))
            if kind == "version" and k in TITLE_KEYS and k not in VERSION_TITLE_KEYS:
                raise ProfileError("%s: %s goes in %s (shared by the versions)" % (
                    at, k, PROFILE_NAME))
            out.append((at, line))
    return out


def local_from_template(exefs):
    """local.ini's text: the template with its exefs line filled in."""
    with open(TEMPLATE) as f:
        lines = f.read().splitlines(keepends=True)
    hits = [i for i, l in enumerate(lines) if l.startswith("# exefs = ")]
    if len(hits) != 1:
        raise ProfileError("%s has no single '# exefs = ' line" % TEMPLATE)
    lines[hits[0]] = "exefs = %s\n" % exefs
    return "".join(lines)


def where_local(path):
    """Where a profile's paths go, for messages."""
    fs = files(path)
    if fs[0][1] == "single":
        return fs[0][0]
    return os.path.join(os.path.dirname(fs[0][0]), LOCAL_NAME)


# --- where the outputs go ---------------------------------------------------
# O2N_OUTPUT, when set, is one folder for what is made per game: titles in
# titles/<name>.nsp and the shader packs the desktop app builds in
# packs/<folder>/shaders.pack (a folder each: the fix pack and the storage
# table sit beside a pack under fixed names). Unset, titles go to
# <repo>/build/games and packs stay where they are built. The runtime and
# the settings app are Ounce2NX's own and stay in <repo>/build.
OUTPUT_ENV = "O2N_OUTPUT"


def in_wsl():
    """Whether this runs in WSL (Linux on Windows)."""
    if os.environ.get("WSL_DISTRO_NAME"):
        return True
    try:
        with open("/proc/sys/kernel/osrelease") as f:
            return "microsoft" in f.read().lower()
    except OSError:
        return False


WIN_DRIVE_RE = re.compile(r"^([A-Za-z]):(?:[\\/](.*))?$")
WSL_SHARE_RE = re.compile(r"^[\\/]{2}wsl(?:\$|\.localhost)[\\/][^\\/]+(?:[\\/](.*))?$", re.I)


def user_path(text, wsl=None):
    """A path as a person typed or pasted it, made usable: spaces and one
    pair of quotes around it dropped (Windows' "Copy as path" adds them), ~
    expanded, and in WSL a Windows path turned into its Linux one
    (C:\\Games\\prod.keys -> /mnt/c/Games/prod.keys,
    \\\\wsl.localhost\\Ubuntu\\srv\\dumps -> /srv/dumps). "" stays "". wsl: None
    to look (in_wsl)."""
    p = (text or "").strip()
    if len(p) >= 2 and p[0] == p[-1] and p[0] in "\"'":
        p = p[1:-1].strip()
    if not p:
        return ""
    if wsl is None:
        wsl = os.name != "nt" and in_wsl()
    if wsl:
        m = WIN_DRIVE_RE.match(p)
        if m:
            rest = (m.group(2) or "").replace("\\", "/").strip("/")
            return "/mnt/%s/%s" % (m.group(1).lower(), rest) if rest else \
                "/mnt/%s" % m.group(1).lower()
        m = WSL_SHARE_RE.match(p)
        if m:
            return "/" + (m.group(1) or "").replace("\\", "/").strip("/")
    return os.path.expanduser(p)


def output_root():
    """The chosen output folder, or None."""
    o = user_path(os.environ.get(OUTPUT_ENV, ""))
    return os.path.abspath(o) if o else None


def title_name(name, folder):
    """The title's file name (without .nsp) from the profile's name."""
    return re.sub(r"[^A-Za-z0-9 ._()\-]", "", name).strip() or folder


def nsp_path(repo, name, folder):
    root = output_root()
    d = os.path.join(root, "titles") if root else os.path.join(repo, "build", "games")
    return os.path.join(d, title_name(name, folder) + ".nsp")


def pack_path(folder, version=None):
    """Where a game's shader pack is built into the output folder, or None
    (packs/<folder>/<version>/ for one version of a profile of several)."""
    root = output_root()
    if not root:
        return None
    d = os.path.join(root, "packs", folder)
    return os.path.join(d if version is None else os.path.join(d, str(version)), "shaders.pack")


# --- the dump's update --------------------------------------------------------
# module_id = <module> <hex> in profile.ini names a module the profile's words
# are made for: a boot module (rtld, main, sdk, subsdk0..9) by its build ID
# (the start of the NSO header's module ID; the runtime logs 16 bytes), a
# module the game loads at run time (nro<n>) by its SHA-256, which the game's
# NRR in the romfs lists. Another update has other builds, so its dump is
# refused before anything goes to the console (whose boot would refuse the
# words). What cannot be read (no such file, no NSO, no NRR) does not count.
MODULE_ID_RE = re.compile(r"(rtld|main|sdk|subsdk[0-9]|nro[0-9]{1,2})\s+([0-9a-fA-F]+)")
NRR_MAX = 16 << 20


def module_ids(path, version=None):
    """The profile's module_id lines: [(module, hex)], hex in lower case (of
    `version`, else the chosen one, for a profile of several versions)."""
    out, seen = [], set()
    for at, line in lines(path, version):
        k, v = line.split("=", 1)
        if k.strip() != "module_id":
            continue
        m = MODULE_ID_RE.fullmatch(v.split(" #", 1)[0].strip())
        if not m:
            raise ProfileError("%s: module_id must be <module> <hex>: a boot module (main, "
                               "sdk, ...) and its build ID, or nro<n> and its SHA-256" % at)
        mod, hexs = m.group(1), m.group(2).lower()
        want = (64, 64) if mod.startswith("nro") else (16, 64)
        if not want[0] <= len(hexs) <= want[1] or len(hexs) % 2:
            raise ProfileError("%s: module_id %s needs %s" % (
                at, mod, "a SHA-256 (64 hex digits)" if mod.startswith("nro")
                else "a build ID of 8 to 32 bytes in hex"))
        if mod in seen:
            raise ProfileError("%s: a second module_id for %s" % (at, mod))
        seen.add(mod)
        out.append((mod, hexs))
    return out


def nso_module_id(path):
    """The NSO's module ID (32 bytes), or None when path is not an NSO."""
    try:
        with open(path, "rb") as f:
            head = f.read(0x60)
    except OSError:
        return None
    return head[0x40:0x60] if len(head) == 0x60 and head[:4] == b"NSO0" else None


def nso_cut_short(path):
    """(bytes the file has, bytes its header says it holds) when the NSO at
    path ends before its segments do, as a copy that did not finish does,
    else None (also when path is not an NSO). Reads only the header."""
    try:
        with open(path, "rb") as f:
            head = f.read(0x70)
            have = os.fstat(f.fileno()).st_size
    except OSError:
        return None
    if len(head) < 0x70 or head[:4] != b"NSO0":
        return None
    need = max(struct.unpack_from("<I", head, 0x10 + 0x10 * i)[0] +
               struct.unpack_from("<I", head, 0x60 + 4 * i)[0] for i in range(3))
    return (have, need) if have < need else None


def nrr_hashes(romfs):
    """The SHA-256s (hex) the NRRs in romfs/.nrr list, or None without one."""
    d = os.path.join(romfs, ".nrr")
    try:
        names = sorted(os.listdir(d))
    except OSError:
        return None
    out, found = set(), False
    for n in names:
        p = os.path.join(d, n)
        try:
            if not os.path.isfile(p) or os.path.getsize(p) > NRR_MAX:
                continue
            with open(p, "rb") as f:
                data = f.read()
        except OSError:
            continue
        if len(data) < 0x4c8 or data[:4] != b"NRR0":
            continue
        # Switch 2 NRRs have byte 5 = 1 and the hash table's offset and
        # count at 0x4c0 (Switch 1: 0x340).
        off, count = struct.unpack_from("<II", data, 0x4c0 if data[5] == 1 else 0x340)
        if off + 32 * count > len(data):
            continue
        found = True
        out.update(data[off + 32 * i:off + 32 * i + 32].hex() for i in range(count))
    return out if found else None


def dump_mismatch(path, exefs, version=None):
    """The first module of the profile's module_id lines (of `version`, for a
    profile of several versions) that this dump holds in another build, or
    None."""
    romfs = os.path.join(os.path.dirname(os.path.normpath(exefs)), "romfs")
    listed = False  # read once
    for mod, want in module_ids(path, version):
        if mod.startswith("nro"):
            if listed is False:
                listed = nrr_hashes(romfs)
            if listed is not None and want not in listed:
                return mod
        else:
            have = nso_module_id(os.path.join(exefs, mod))
            if have is not None and have[:len(want) // 2].hex() != want:
                return mod
    return None


def wrong_update(version):
    """What is said about a dump of another update."""
    if version:
        return "This dump is not update %d, the one the profile is made for." % version
    return "This dump is not the base game, which the profile is made for."
