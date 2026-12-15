#!/usr/bin/env python3
"""Generate or validate launcher/offline_manifest.json for offline builds (Master Plan Task 6.3 / 6.4).

    python tools/gen_offline_setup.py             # write launcher/offline_manifest.json
    python tools/gen_offline_setup.py --check     # verify launcher/offline_manifest.json matches tools/deps.py
"""
import argparse
import json
import os
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import deps  # noqa: E402
import toolchain as tc  # noqa: E402

MANIFEST_PATH = os.path.join(ROOT, "launcher", "offline_manifest.json")


def build_manifest() -> dict:
    win_deps, win_ffmpeg = deps.declared("windows")
    return {
        "schema": 1,
        "windowsToolchainDefault": getattr(tc, "WINDOWS_TOOLCHAIN_DEFAULT", "mingw"),
        "depsDir": "deps",
        "dependencies": win_deps,
        "windowsFfmpeg": win_ffmpeg,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--check", action="store_true")
    a = ap.parse_args()
    manifest = build_manifest()
    text = json.dumps(manifest, indent=2) + "\n"
    if a.check:
        if not os.path.isfile(MANIFEST_PATH):
            print(f"[offline] missing {MANIFEST_PATH}", file=sys.stderr)
            return 1
        with open(MANIFEST_PATH, "r", encoding="utf-8") as f:
            cur = f.read()
        if cur != text:
            print("[offline] launcher/offline_manifest.json is stale; run python tools/gen_offline_setup.py", file=sys.stderr)
            return 1
        print(f"[offline] manifest ok ({len(manifest['dependencies'])} dependencies)")
        return 0
    with open(MANIFEST_PATH, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
    print(f"[offline] wrote {MANIFEST_PATH} ({len(manifest['dependencies'])} dependencies)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
