#!/usr/bin/env python3
"""Puts a runtime log's memory stall, CPU and probe lines in one short report.

usage: python3 -I scripts/runlines.py [--from FRAME] <log>

Sections, each only when the log has its lines:
- GPU maps of new memory that took 20 ms or more: how many, their time in
  all, the service thread's own pass and the waits after it, and the map
  itself (made at once or not).
- Urgent memory passes of 20 ms or more, by who ran them: how many, their
  time, and its parts (zero-page scan, zero pages, finalized pools' data,
  RAM compression) in all and in percent, and the MiB each part gave back.
- The last memory status figures: least free, quick GPU maps, game thread
  waits for memory.
- Per frame pacing window (with --from, from that frame on): ms between
  presents, presents by interval, game threads by console core, the
  runtime threads, the fencing thread, and the probes hit.
"""

import re
import sys

PREFIX = re.compile(r"^([A-Z]) ([^:]+):( {3})?(.*)$")


def joined(path):
    """The log's lines with wrapped continuations ("<tag>:   ...") joined to
    the line before when that line has the same tag and is not complete."""
    out = []
    with open(path, errors="replace") as f:
        for raw in f:
            line = raw.rstrip("\n")
            m = PREFIX.match(line)
            if (m and m.group(3) and out and out[-1][0] == m.group(2) and
                    not START.search(line)):
                out[-1] = (out[-1][0], out[-1][1] + " " + m.group(4))
                continue
            out.append((m.group(2) if m else "", line))
    return [t for _, t in out]


# Lines that begin a record even though they start with three spaces.
START = re.compile(r"frame pacing:   (game threads by console cores|runtime threads, ms a "
                   r"frame|of those, waits)")

SLOW_WAIT = re.compile(r"memory pool (\d+): a GPU map of new memory waited (\d+) ms: (\d+) KiB "
                       r"needed with (\d+) KiB free; the service thread's own pass (\d+) ms, "
                       r"then (\d+) waits; (\d+) pieces mapped meanwhile; (mapped|still no room)")
SLOW_MAP = re.compile(r"memory pool (\d+): mapping (\d+) KiB of new memory for the GPU itself "
                      r"took (\d+) ms \((\d+) KiB free at the start(, made at once)?")
PASS = re.compile(r"memory reclaim: an urgent pass (.+?) took (\d+) ms: scan (\d+) ms \((\d+) "
                  r"chunks, (\d+) memory queries, (\d+) runs of zero pages\), zero pages (\d+) ms "
                  r"\((\d+) MiB\), finalized pools' data (\d+) ms \((\d+) MiB\), RAM compression "
                  r"(\d+) ms \((\d+) MiB\)(; stopped early)?")
LEAST = re.compile(r"memory: least free (\d+) MiB since the last status line \(at (\d+) frames")
QUICK = re.compile(r"(\d+) small GPU maps made at once \(gpu_map_quick\), (\d+) of them refused")
WAITS = re.compile(r"game threads waited (\d+) x 5 ms for memory")
WIN = re.compile(r"frame pacing: frames (\d+)-(\d+): ([\d.]+) ms between presents")
INTERVAL = re.compile(r"presents by interval: 1 (\d+), 2 (\d+), 3 (\d+)")
BYCORE = re.compile(r"game threads by console cores and the game core asked for, ms a frame "
                    r"\(threads\): (.*)")
OWN = re.compile(r"runtime threads, ms a frame: (.*?); game yields")
FENCE = re.compile(r"the fencing thread ran ([\d.]+) ms a frame on the CPU, ([\d.]+) in its "
                   r"SVCs; ready without a core .*? at least ([\d.]+)")
PROBES = re.compile(r"frame pacing: probes hit in these \d+ frames: (.*)")


def report(path, first=1):
    lines = joined(path)
    waits, maps, least, quick, gw = [], [], [], None, None
    passes = {}
    wins = []
    cur = None
    for t in lines:
        m = SLOW_WAIT.search(t)
        if m:
            waits.append([int(x) if x.isdigit() else x for x in m.groups()])
            continue
        m = SLOW_MAP.search(t)
        if m:
            maps.append((int(m.group(2)), int(m.group(3)), int(m.group(4)), bool(m.group(5))))
            continue
        m = PASS.search(t)
        if m:
            g = m.groups()
            p = passes.setdefault(g[0], [0] * 10)
            p[0] += 1
            for k, i in enumerate((1, 2, 6, 7, 8, 9, 10, 11), start=1):
                p[k] += int(g[i])
            p[9] += 1 if g[12] else 0
            continue
        m = LEAST.search(t)
        if m:
            least.append((int(m.group(1)), int(m.group(2))))
            continue
        m = QUICK.search(t)
        if m:
            quick = (int(m.group(1)), int(m.group(2)))
        m = WAITS.search(t)
        if m:
            gw = int(m.group(1))
        m = WIN.search(t)
        if m:
            cur = {"w": "%s-%s" % (m.group(1), m.group(2)), "to": int(m.group(2)),
                   "ms": m.group(3)}
            wins.append(cur)
            continue
        if cur is None:
            continue
        for key, rx in (("int", INTERVAL), ("by", BYCORE), ("own", OWN), ("fence", FENCE),
                        ("probes", PROBES)):
            if key not in cur:
                m = rx.search(t)
                if m:
                    cur[key] = m.groups()
    out = []
    if waits:
        tot = sum(w[1] for w in waits)
        own = sum(w[4] for w in waits)
        out.append("GPU maps that waited 20 ms or more: %d, %d ms in all; the service thread's "
                   "own pass %d ms of it; %d still had no room" %
                   (len(waits), tot, own, sum(1 for w in waits if w[7] != "mapped")))
        for w in sorted(waits, key=lambda w: -w[1])[:5]:
            out.append("  pool %d: %d ms, %d KiB needed, %d KiB free, pass %d ms, %d waits" %
                       (w[0], w[1], w[2], w[3], w[4], w[5]))
    if maps:
        out.append("GPU maps whose map itself took 20 ms or more: %d, %d ms in all (%d made at "
                   "once); longest %d ms" % (len(maps), sum(m[1] for m in maps),
                                             sum(1 for m in maps if m[3]),
                                             max(m[1] for m in maps)))
    for who, p in sorted(passes.items()):
        tot = p[1] or 1
        out.append("urgent passes %s: %d, %d ms in all%s" %
                   (who, p[0], p[1], "; %d stopped early" % p[9] if p[9] else ""))
        out.append("  scan %d ms (%d%%), zero pages %d ms (%d%%, %d MiB), finalized data %d ms "
                   "(%d%%, %d MiB), compression %d ms (%d%%, %d MiB)" %
                   (p[2], 100 * p[2] // tot, p[3], 100 * p[3] // tot, p[4], p[5],
                    100 * p[5] // tot, p[6], p[7], 100 * p[7] // tot, p[8]))
    if least:
        lo = min(least)
        out.append("least free: %d MiB (status line at frame %d)" % lo)
    if quick:
        out.append("small GPU maps made at once: %d, %d of them refused and made after waiting" %
                   quick)
    if gw is not None:
        out.append("game threads waited %d x 5 ms for memory (outside4: 286)" % gw)
    for w in wins:
        if w["to"] < first:
            continue
        i = w.get("int")
        out.append("frames %s: %s ms%s" % (w["w"], w["ms"],
                                           "; presents at interval 1/2/3: %s/%s/%s" % i
                                           if i else ""))
        if "by" in w:
            out.append("  by core: %s" % w["by"][0])
        if "own" in w:
            out.append("  runtime threads: %s" % w["own"][0])
        if "fence" in w:
            out.append("  fencing thread: %s ms CPU, %s in SVCs, ready without a core at least "
                       "%s" % w["fence"])
        if "probes" in w:
            out.append("  probes: %s" % w["probes"][0])
    return out


def main(argv):
    first = 1
    paths = []
    i = 1
    while i < len(argv):
        if argv[i] == "--from" and i + 1 < len(argv):
            first = int(argv[i + 1])
            i += 2
            continue
        paths.append(argv[i])
        i += 1
    if len(paths) != 1:
        print(__doc__.strip().splitlines()[2], file=sys.stderr)
        return 2
    for line in report(paths[0], first):
        print(line)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
