#!/usr/bin/env python3
"""Automated UI hit-box & overlap audit for VCSLauncher (--screenshot --hits; Master Plan Task 6.5).

    python tools/ui_audit.py [--screens home,setup:disc,sheet:saves,sheet:settings,sheet:help,gallery]
"""
import argparse
import os
import re
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import toolchain as tc  # noqa: E402

_HIT_RE = re.compile(
    r"hit:\s+id=(\d+)\s+x=([-\d.]+)\s+y=([-\d.]+)\s+w=([-\d.]+)\s+h=([-\d.]+)\s+layer=(\d+)\s+enabled=(\d+)\s+focusable=(\d+)"
)


def _is_scrim(h: dict, width: int, height: int) -> bool:
    return (not h["focusable"]) and (h["w"] * h["h"] >= 0.5 * width * height)


def audit_hits(hits: list[dict], width: int, height: int) -> list[str]:
    issues: list[str] = []
    for h in hits:
        if h["w"] <= 0 or h["h"] <= 0:
            issues.append(f"zero-sized widget id={h['id']}")
        if h["x"] < -2 or h["y"] < -2 or h["x"] + h["w"] > width + 2 or h["y"] + h["h"] > height + 2:
            issues.append(f"out-of-bounds widget id={h['id']} ({h['x']},{h['y']},{h['w']}x{h['h']})")
    # Check same-layer enabled widgets for accidental overlap (excluding full-viewport modal scrims).
    for i in range(len(hits)):
        a = hits[i]
        if not a["enabled"] or _is_scrim(a, width, height):
            continue
        for j in range(i + 1, len(hits)):
            b = hits[j]
            if not b["enabled"] or a["layer"] != b["layer"] or _is_scrim(b, width, height):
                continue
            ox = min(a["x"] + a["w"], b["x"] + b["w"]) - max(a["x"], b["x"])
            oy = min(a["y"] + a["h"], b["y"] + b["h"]) - max(a["y"], b["y"])
            if ox > 2 and oy > 2:
                issues.append(f"overlap layer={a['layer']} ids={a['id']},{b['id']} ({ox:.1f}x{oy:.1f})")
    return issues


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--screens", default="home,setup:disc,sheet:saves,sheet:settings,sheet:help,gallery")
    ap.add_argument("--size", default="1100x700")
    a = ap.parse_args()

    exe = os.path.join(tc.ROOT, "VCSLauncher.exe" if tc.IS_WINDOWS else "VCSLauncher")
    if not os.path.isfile(exe):
        print(f"[ui_audit] launcher binary not found at {exe}; build with python tools/build.py --launcher", file=sys.stderr)
        return 1

    base_w, base_h = [int(x) for x in a.size.lower().split("x", 1)]
    failures = 0
    with tempfile.TemporaryDirectory(prefix="vcs_ui_audit_") as tmp:
        for scr in [s.strip() for s in a.screens.split(",") if s.strip()]:
            w, h = (base_w, max(base_h, 820)) if scr == "gallery" else (base_w, base_h)
            size_str = f"{w}x{h}"
            png = os.path.join(tmp, scr.replace(":", "_") + ".png")
            out = os.path.join(tmp, scr.replace(":", "_") + ".txt")
            r = subprocess.run([exe, "--screenshot", png, "--screen", scr, "--size", size_str, "--hits", "--out", out], cwd=tc.ROOT)
            if r.returncode != 0:
                print(f"[ui_audit] FAIL {scr}: exit {r.returncode}", file=sys.stderr)
                failures += 1
                continue
            txt = open(out, encoding="utf-8", errors="replace").read() if os.path.isfile(out) else ""
            hits = [
                {"id": int(m.group(1)), "x": float(m.group(2)), "y": float(m.group(3)),
                 "w": float(m.group(4)), "h": float(m.group(5)), "layer": int(m.group(6)),
                 "enabled": m.group(7) == "1", "focusable": m.group(8) == "1"}
                for m in _HIT_RE.finditer(txt)
            ]
            issues = audit_hits(hits, w, h)
            if issues:
                print(f"[ui_audit] FAIL {scr} ({len(hits)} hits): " + "; ".join(issues[:5]), file=sys.stderr)
                failures += 1
            else:
                print(f"[ui_audit] ok   {scr} ({len(hits)} hits)")
    return 0 if failures == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
