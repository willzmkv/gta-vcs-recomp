#!/usr/bin/env python3
"""Audit VCS_* and PS2X_* environment switches across src/ (Master Plan Task 6.5, Rule 1).

    python tools/env_switch_check.py [--strict]
"""
import argparse
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
_ENV_RE = re.compile(r'"((?:VCS|PS2X)_[A-Z0-9_]+)"')
_SELFTEST_SYNTHETIC = {
    "VCS_OK",
    "VCS_SELFTEST_ENV_A",
    "VCS_SELFTEST_ENV_B",
    "VCS_SELFTEST_ENV_C",
    "VCS_SELFTEST_UNSET_ZZ",
}


def scan_switches() -> dict[str, set[str]]:
    found: dict[str, set[str]] = {}
    for folder in ("src",):
        base = os.path.join(ROOT, folder)
        for dirpath, _, files in os.walk(base):
            for fn in files:
                if not fn.endswith((".h", ".hpp", ".cpp")):
                    continue
                fp = os.path.join(dirpath, fn)
                rel = os.path.relpath(fp, ROOT).replace(os.sep, "/")
                with open(fp, "r", encoding="utf-8", errors="replace") as f:
                    for m in _ENV_RE.finditer(f.read()):
                        name = m.group(1)
                        if rel == "src/debug/selftest.cpp" and name in _SELFTEST_SYNTHETIC:
                            continue
                        found.setdefault(name, set()).add(rel)
    return found


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--strict", action="store_true", help="Fail if any switch is undocumented in docs/PROGRESS.md")
    a = ap.parse_args()

    found = scan_switches()
    progress = open(os.path.join(ROOT, "docs", "PROGRESS.md"), encoding="utf-8", errors="replace").read()
    undoc = sorted(k for k in found if k not in progress)
    print(f"[env_switch_check] discovered {len(found)} VCS_*/PS2X_* switches in src/ ({len(undoc)} not mentioned in PROGRESS.md)")
    if a.strict and undoc:
        for k in undoc[:40]:
            print(f"  undocumented: {k} ({', '.join(sorted(found[k]))})", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
