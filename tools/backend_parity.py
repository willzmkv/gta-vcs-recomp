#!/usr/bin/env python3
"""Automated hidden backend parity check: D3D11 vs D3D12 vs Vulkan (Master Plan Task 6.5).

    python tools/backend_parity.py [OUT_DIR] [--backends d3d11,d3d12,vulkan] [--threshold 4.5]
"""
import argparse
import json
import os
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import slots  # noqa: E402
import toolchain as tc  # noqa: E402


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("out", nargs="?", default=os.path.join(tc.BUILD, "backend_parity"))
    ap.add_argument("--backends", default="d3d11,d3d12,vulkan" if tc.IS_WINDOWS else "vulkan")
    ap.add_argument("--threshold", type=float, default=4.5)
    a = ap.parse_args()

    slots.acquire("game")
    backends = [b.strip() for b in a.backends.split(",") if b.strip()]
    os.makedirs(a.out, exist_ok=True)
    captures: dict[str, str] = {}
    for bk in backends:
        dst = os.path.join(a.out, bk)
        env = dict(os.environ, VCS_RHI=bk, PS2X_RHI_DEBUG="1")
        print(f"[backend_parity] capturing scenes on {bk} (hidden)...")
        r = subprocess.run([sys.executable, tc.tool("scenes.py"), "capture", dst, "--hidden"], cwd=tc.ROOT, env=env)
        if r.returncode != 0:
            print(f"[backend_parity] FAIL: capture failed on {bk}", file=sys.stderr)
            return 1
        captures[bk] = dst

    ref = backends[0]
    failures = 0
    results = []
    for bk in backends[1:]:
        print(f"[backend_parity] comparing {ref} vs {bk}...")
        r = subprocess.run([sys.executable, tc.tool("scenes.py"), "compare", captures[ref], captures[bk]],
                           cwd=tc.ROOT, capture_output=True, text=True)
        print(r.stdout)
        ok = r.returncode == 0
        results.append({"ref": ref, "cand": bk, "ok": ok})
        if not ok:
            print(r.stderr, file=sys.stderr)
            failures += 1

    with open(os.path.join(a.out, "result.json"), "w", encoding="utf-8") as f:
        json.dump({"backends": backends, "results": results, "passed": failures == 0}, f, indent=2)
    print(f"[backend_parity] {'PASS' if failures == 0 else 'FAIL'}")
    return 0 if failures == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
