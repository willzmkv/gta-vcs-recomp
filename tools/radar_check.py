#!/usr/bin/env python3
"""The radar's map and blips stand where the game puts them, to a sixteenth of a pixel (src/game/vcs_hud.cpp's
radarCorners, game-internals.md 6f).

    python tools/radar_check.py [OUT] [--port 47640] [--rhi vulkan]

A car driven through the city by the AI from the Fort Baxter card, the radar turning and sliding (hidden, ~1 minute).
VCS_TRACE_RADAR logs, for every map tile and blip, the whole pixels of 640x448 Im2D was given and the floats the game had.
For each corner followed from one frame to the next: how far its step is from the step the game asked for - with the whole pixels
(the PS2, VCS_RADAR_EXACT=0) and as sent to the renderer now. The renderer counts what it draws of them: corners between
whole pixels, and corners it moved. Passes when every primitive was placed, no step is more than an eighth of a pixel off,
and the renderer drew corners between pixels and moved none. What it guards (the player's report, 2026-12-26): the map trembling by a pixel while driving.
Results: OUT/result.json, pictures of the radar's corner (default OUT: build/radar_check/<date-time>). Exit code 0 = pass.
"""
import argparse
import json
import math
import os
import re
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rig  # noqa: E402
import spots  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LAYER = re.compile(r"\[radar\] layer: (\d+) draws, (\d+) corners between pixels, (\d+) moved")
LINE = re.compile(r"\[radar\] (\d+) (tile|blip) ([0-9a-f]{6}) whole (\S+ \S+ \S+ \S+) exact (\S+ \S+ \S+ \S+)(.*)")


def corners(text):
    return [tuple(float(v) for v in pair.split(",")) for pair in text.split()]


def read(log):
    """{frame: [(kind, whole corners, exact corners)]}, primitives seen, the ones left at whole pixels, the renderer's
    count [draws, corners between pixels, corners moved]"""
    frames, seen, left, layer = {}, {"tile": 0, "blip": 0}, [], [0, 0, 0]
    with open(log, errors="replace") as f:
        for line in f:
            m = LAYER.search(line)
            if m:
                layer = [int(v) for v in m.groups()]
            m = LINE.search(line)
            if "[radar] a packet not placed" in line:
                left.append(line.strip())
            if not m:
                continue
            seen[m.group(2)] += 1
            if m.group(6).strip():
                left.append(line.strip()[:200])
            frames.setdefault(int(m.group(1)), []).append((m.group(2), corners(m.group(4)), corners(m.group(5))))
    return frames, seen, left, layer


def steps(frames):
    """Per kind, (whole, sent): each followed corner's step minus the step the game asked for, in pixels of 640x448"""
    out = {"tile": ([], []), "blip": ([], [])}
    for n in sorted(frames):
        for kind, whole, exact in frames[n]:
            best = min((p for p in frames.get(n - 1, []) if p[0] == kind), default=None,
                       key=lambda p: math.hypot(p[2][0][0] - exact[0][0], p[2][0][1] - exact[0][1]))
            if not best or any(math.hypot(a[0] - b[0], a[1] - b[1]) > 6 for a, b in zip(best[2], exact)):
                continue
            for i in range(4):
                for c in range(2):
                    asked = exact[i][c] - best[2][i][c]
                    if asked == 0:
                        continue
                    out[kind][0].append(whole[i][c] - best[1][i][c] - asked)
                    out[kind][1].append((round(exact[i][c] * 16) - round(best[2][i][c] * 16)) / 16 - asked)
    return out


def summary(errors):
    if not errors:
        return {"steps": 0}
    return {"steps": len(errors), "rms": round(math.sqrt(sum(e * e for e in errors) / len(errors)), 4),
            "worst": round(max(abs(e) for e in errors), 4)}


def check(out, port=None, rhi=None):
    os.makedirs(out, exist_ok=True)
    env = {"VCS_TRACE_RADAR": "60000", "VCS_FPS": "60"}
    if rhi:
        env["VCS_RHI"] = rhi
    g = rig.Game.start(save=rig.default_save(), name="radar_check", port=port, env=env,
                       data_dir=os.path.join(out, "data"))
    try:
        g.wait_ingame()
        spots.wait_after_load()
        g.invincible(True)
        g.prime()
        spots.put(g, "police")
        g.autodrive(speed=30.0)
        for i in range(5):
            time.sleep(4)
            g.cmd("screenshot " + os.path.join(out, "drive%d.png" % i))
    finally:
        g.quit()
    frames, seen, left, layer = read(g.log_path)
    moved = steps(frames)
    res = {"frames": len(frames), "seen": seen, "left at whole pixels": len(left), "examples": left[:5],
           "whole pixels": {k: summary(v[0]) for k, v in moved.items()},
           "sent": {k: summary(v[1]) for k, v in moved.items()},
           "renderer": dict(zip(("draws", "corners between pixels", "corners moved"), layer))}
    res["pass"] = (not left and layer[0] > 0 and layer[1] > 0 and layer[2] == 0 and
                   all(res["sent"][k]["steps"] > 200 and res["sent"][k]["worst"] <= 0.125
                                    for k in ("tile", "blip")))
    with open(os.path.join(out, "result.json"), "w") as f:
        json.dump(res, f, indent=1)
    print(json.dumps(res, indent=1))
    print("PASS" if res["pass"] else "FAIL")
    return res["pass"]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("out", nargs="?", default=os.path.join(ROOT, "build", "radar_check", time.strftime("%Y%m%d-%H%M%S")))
    ap.add_argument("--port", type=int, default=47640)
    ap.add_argument("--rhi")
    a = ap.parse_args()
    sys.exit(0 if check(os.path.abspath(a.out), a.port, a.rhi) else 1)


if __name__ == "__main__":
    main()
