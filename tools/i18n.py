#!/usr/bin/env python3
"""Extract and validate launcher/lang/*.lang translation files (Master Plan Task 6.3).

    python tools/i18n.py --check          # verify all .lang files have valid headers & matching placeholders
    python tools/i18n.py --extract        # list strings found in tr()/trf()/trn()/TR_NOOP() calls
"""
import argparse
import glob
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LANG_DIR = os.path.join(ROOT, "launcher", "lang")
LAUNCHER_DIR = os.path.join(ROOT, "launcher")

_TR_RE = re.compile(r'\b(?:tr|trf|TR_NOOP)\s*\(\s*"((?:[^"\\]|\\.)*)"')
_PLACEHOLDER_RE = re.compile(r"\{(\d+)\}")


def parse_lang(path: str) -> tuple[dict[str, str], dict[str, str], list[str]]:
    meta: dict[str, str] = {}
    entries: dict[str, str] = {}
    errors: list[str] = []
    with open(path, "r", encoding="utf-8") as f:
        for idx, raw in enumerate(f, 1):
            line = raw.rstrip("\r\n")
            if not line or line.startswith("#"):
                continue
            if line.startswith("@code "):
                meta["code"] = line[6:].strip()
            elif line.startswith("@name "):
                meta["name"] = line[6:].strip()
            elif "\t" in line:
                k, v = line.split("\t", 1)
                if k in entries:
                    errors.append(f"{os.path.basename(path)}:{idx}: duplicate key {k!r}")
                entries[k] = v
                src_ph = set(_PLACEHOLDER_RE.findall(k))
                dst_ph = set(_PLACEHOLDER_RE.findall(v))
                if src_ph != dst_ph:
                    errors.append(f"{os.path.basename(path)}:{idx}: placeholder mismatch {src_ph} vs {dst_ph} in {k!r}")
            else:
                errors.append(f"{os.path.basename(path)}:{idx}: missing tab separator")
    if not meta.get("code"):
        errors.append(f"{os.path.basename(path)}: missing @code header")
    if not meta.get("name"):
        errors.append(f"{os.path.basename(path)}: missing @name header")
    return meta, entries, errors


def check_all() -> int:
    files = sorted(glob.glob(os.path.join(LANG_DIR, "*.lang")))
    if not files:
        print("[i18n] no .lang files found in launcher/lang/")
        return 1
    all_errors: list[str] = []
    en_keys: set[str] = set()
    parsed: list[tuple[str, dict[str, str], dict[str, str]]] = []
    for path in files:
        meta, entries, errs = parse_lang(path)
        all_errors.extend(errs)
        parsed.append((path, meta, entries))
        if meta.get("code") == "en":
            en_keys = set(entries.keys())
    for path, meta, entries in parsed:
        code = meta.get("code", "?")
        missing = sorted(en_keys - set(entries.keys()))
        print(f"[i18n] {os.path.basename(path)} ({code}): {len(entries)} strings, {len(missing)} missing")
        if missing and code != "en":
            for m in missing:
                all_errors.append(f"{os.path.basename(path)}: missing translation for {m!r}")
    if all_errors:
        for e in all_errors:
            print(f"[i18n] ERROR: {e}", file=sys.stderr)
        return 1
    print(f"[i18n] ok ({len(files)} language files checked)")
    return 0


def extract_keys() -> int:
    found: set[str] = set()
    for root, _, files in os.walk(LAUNCHER_DIR):
        for fn in files:
            if not fn.endswith((".h", ".cpp")):
                continue
            with open(os.path.join(root, fn), "r", encoding="utf-8", errors="replace") as f:
                for m in _TR_RE.finditer(f.read()):
                    found.add(m.group(1))
    for k in sorted(found):
        print(k)
    print(f"[i18n] extracted {len(found)} unique key(s)", file=sys.stderr)
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--check", action="store_true")
    ap.add_argument("--extract", action="store_true")
    a = ap.parse_args()
    if a.extract:
        return extract_keys()
    return check_all()


if __name__ == "__main__":
    raise SystemExit(main())
