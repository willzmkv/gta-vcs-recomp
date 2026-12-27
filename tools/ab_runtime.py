#!/usr/bin/env python3
"""ABBA anti-noise runtime comparison runner (Master Plan Task 6.5).

Alternates variants in A-B-B-A order to cancel thermal drift and background noise.
    python tools/ab_runtime.py --cmd "python tools/bench.py {out}" --a VCS_FOO=0 --b VCS_FOO=1 [--pairs 2]
"""
import argparse
import json
import os
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import slots  # noqa: E402
import toolchain as tc  # noqa: E402


def parse_env(items: list[str]) -> dict[str, str]:
    out: dict[str, str] = {}
    for it in items:
        if "=" in it:
            k, v = it.split("=", 1)
            out[k.strip()] = v.strip()
    return out


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--cmd", required=True, help="Command template (may contain {out})")
    ap.add_argument("--a", action="append", default=[], help="KEY=VAL for variant A")
    ap.add_argument("--b", action="append", default=[], help="KEY=VAL for variant B")
    ap.add_argument("--pairs", type=int, default=1, help="Number of ABBA quartets (default 1 = 4 runs)")
    ap.add_argument("--out", default=os.path.join(tc.BUILD, "ab_runtime"))
    a = ap.parse_args()

    slots.acquire("game")
    os.makedirs(a.out, exist_ok=True)
    env_a = parse_env(a.a)
    env_b = parse_env(a.b)
    order = ["A", "B", "B", "A"] * max(1, a.pairs)
    records = []
    for idx, label in enumerate(order):
        run_dir = os.path.join(a.out, f"{idx:02d}_{label}")
        os.makedirs(run_dir, exist_ok=True)
        env = dict(os.environ)
        env.update(env_a if label == "A" else env_b)
        cmd = a.cmd.replace("{out}", run_dir)
        t0 = time.monotonic()
        r = subprocess.run(cmd, shell=True, cwd=tc.ROOT, env=env)
        dt = time.monotonic() - t0
        records.append({"idx": idx, "variant": label, "rc": r.returncode, "seconds": round(dt, 3)})
        print(f"[ab_runtime] #{idx} {label}: rc={r.returncode} ({dt:.2f}s)")
        if r.returncode != 0:
            return r.returncode

    with open(os.path.join(a.out, "summary.json"), "w", encoding="utf-8") as f:
        json.dump({"env_a": env_a, "env_b": env_b, "runs": records}, f, indent=2)
    print(f"[ab_runtime] ok ({len(records)} ABBA runs saved in {a.out})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
