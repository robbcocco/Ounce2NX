#!/usr/bin/env python3
"""Lists the frame pacing summaries of a runtime log, one window a row.

usage: python3 -I scripts/pacing.py [--from FRAME] <log> [...]

For each summary window (600 frames): the frames, ms between presents, the
frames of 34 ms or more, presents at interval 2 and 3 (30 and 20 fps), GPU
busy and the GPU's gap from a frame's end to the next one's first submit (ms
a frame), window texture waits (ms a frame), the game threads' other waits for the GPU
("fence", the display's wait taken out) and what is left of the frame
("path": ms - window - fence, the CPU side), and, when the log has them,
gpu_frame_ahead's state (on/off), its early answers and the service calls
that waited for the GPU first (a frame), compressed chunks brought back (ms a
frame), starvation relief pauses, the GPU clock against the CPU clock
(the smallest and largest GPU end minus present, ms), and lock_spin's state
with its checking time on all threads (ms a frame). A field the log lacks is
"-". With gpu_frame_ahead = alternate, the on and off rows compare the same
play; lock_spin = alternate switches every 600 frames, frame ahead every
1200, so compare rows where only one of the two differs.
Run it on two logs to compare them.
"""

import re
import sys

HEAD = re.compile(r"frame pacing: frames (\d+)-(\d+): ([\d.]+) ms between presents on average; "
                  r"under 20 ms (\d+), 20-34 (\d+), 34-50 (\d+), 50-67 (\d+), 67-100 (\d+), "
                  r"100-200 (\d+), 200 or more (\d+)")
FIELDS = {
    "int": re.compile(r"presents by interval: 1 (\d+), 2 (\d+), 3 (\d+)"),
    "gpu": re.compile(r"frame pacing: GPU busy ([\d.]+) ms a frame \("),
    "gap": re.compile(r"([\d.]+) from a frame's end to the next one's first submit"),
    "gw": re.compile(r"game threads waited [\d.]+ ms a frame in service calls, ([\d.]+) ms for the "
                     r"GPU or the display"),
    "win": re.compile(r"waits for a window texture \(gpu_present_wait game\): ([\d.]+) ms a frame"),
    "fa": re.compile(r"frame fence waits answered before the GPU had passed their fence ([\d.]+) a "
                     r"frame \(sync (\d+)\).*?; ([\d.]+) service\s+calls a frame waited for that GPU "
                     r"work first.*?it was (on|off) in these frames"),
    "clk": re.compile(r"GPU clock: a frame's GPU end minus its present on the CPU clock "
                      r"(-?[\d.]+) to (-?[\d.]+) ms"),
    "ls": re.compile(r"([\d.]+) ms a frame checking on all threads; it was (on|off) in these "
                     r"frames"),
    "zr": re.compile(r"compressed chunks brought back \(([\d.]+) ms a frame\), (\d+) starvation "
                     r"relief pauses"),
}


def read(path, first):
    rows = []
    cur = None
    with open(path, errors="replace") as f:
        for line in f:
            m = HEAD.search(line)
            if m:
                if cur:
                    rows.append(cur)
                g = m.groups()
                cur = {"from": int(g[0]), "to": int(g[1]), "ms": g[2],
                       "slow": sum(int(x) for x in g[5:])}
                continue
            if not cur:
                continue
            for k, rx in FIELDS.items():
                if k not in cur:
                    m = rx.search(line)
                    if m:
                        cur[k] = m.groups()
    if cur:
        rows.append(cur)
    return [r for r in rows if r["to"] >= first]


def show(path, rows):
    print(path)
    print("%-13s %6s %5s %5s %5s %6s %6s %6s %6s %6s %4s %6s %6s %6s %6s %15s %9s" %
          ("frames", "ms", "34+", "30fps", "20fps", "GPU", "gap", "win", "fence", "path", "fa",
           "early", "settle", "restor", "relief", "GPU clock", "lock spin"))
    for r in rows:
        i = r.get("int")
        fa = r.get("fa")
        zr = r.get("zr")
        ck = r.get("clk")
        ls = r.get("ls")
        fence = path = "-"
        if "gw" in r and "win" in r:
            fw = float(r["gw"][0]) - float(r["win"][0])
            fence = "%.1f" % fw
            path = "%.1f" % (float(r["ms"]) - float(r["win"][0]) - fw)
        print("%-13s %6s %5d %5s %5s %6s %6s %6s %6s %6s %4s %6s %6s %6s %6s %15s %9s" % (
            "%d-%d" % (r["from"], r["to"]), r["ms"], r["slow"],
            i[1] if i else "-", i[2] if i else "-",
            r["gpu"][0] if "gpu" in r else "-", r["gap"][0] if "gap" in r else "-",
            r["win"][0] if "win" in r else "-", fence, path,
            fa[3] if fa else "-", fa[0] if fa else "-", fa[2] if fa else "-",
            zr[0] if zr else "-", zr[1] if zr else "-",
            "%s..%s" % ck if ck else "-", "%s %s" % (ls[1], ls[0]) if ls else "-"))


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
    if not paths:
        print(__doc__.strip().splitlines()[2], file=sys.stderr)
        return 2
    for p in paths:
        show(p, read(p, first))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
