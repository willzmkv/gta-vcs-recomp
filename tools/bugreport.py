#!/usr/bin/env python3
"""Scrubbed bug report helper (byte-for-byte parity with src/debug/scrub.cpp).

    python tools/bugreport.py --check-scrub        # self-test PII scrubbing rules
    python tools/bugreport.py [DIR] [OUT.zip]      # bundle a capture/crash directory with scrubbing
"""
import argparse
import os
import re
import sys
import zipfile

BLOCKED_EXTS = (
    ".iso", ".bin", ".cue", ".mdf", ".mds", ".chd", ".elf", ".irx", ".img",
    ".exe", ".dll", ".so", ".dylib", ".pdb", ".psu", ".ps2", ".max", ".mdl",
    ".xtx", ".dff", ".txd", ".scm", ".gxt", ".wav", ".vb", ".raw", ".sdt",
)

_EMAIL_RE = re.compile(r"[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z0-9.-]+")


def home_spellings(home: str) -> list[str]:
    out: list[str] = []

    def add(s: str) -> None:
        s = s.strip().rstrip("/\\")
        if len(s) <= 1:
            return
        for cand in (s, s.replace("\\", "/"), s.replace("/", "\\")):
            if cand not in out:
                out.append(cand)

    if home:
        add(home)
        try:
            add(os.path.realpath(home))
        except OSError:
            pass
    out.sort(key=len, reverse=True)
    return out


def env_rules() -> tuple[list[str], str]:
    home = os.environ.get("USERPROFILE") or os.environ.get("HOME") or ""
    user = os.environ.get("USERNAME") or os.environ.get("USER") or os.environ.get("LOGNAME") or ""
    return home_spellings(home), user


def _replace_ci(src: str, needle: str, repl: str) -> str:
    if not needle:
        return src
    low_src = src.lower()
    low_needle = needle.lower()
    parts: list[str] = []
    pos = 0
    n = len(needle)
    while pos < len(src):
        hit = low_src.find(low_needle, pos)
        if hit < 0:
            parts.append(src[pos:])
            break
        parts.append(src[pos:hit])
        parts.append(repl)
        pos = hit + n
    return "".join(parts)


def iso_paths_from_ini(text: str) -> list[str]:
    out: list[str] = []
    for raw in text.splitlines():
        t = raw.strip()
        if "=" not in t:
            continue
        k, v = t.split("=", 1)
        if k.strip().lower() in ("iso", "disc") and v.strip():
            out.append(v.strip())
    return out


def scrub_text(text: str, homes: list[str] | None = None, user: str | None = None,
               iso_paths: list[str] | None = None, redact_emails: bool = True) -> str:
    if homes is None or user is None:
        eh, eu = env_rules()
        if homes is None:
            homes = eh
        if user is None:
            user = eu
    out = text
    for iso in sorted(iso_paths or [], key=len, reverse=True):
        if len(iso) < 4:
            continue
        out = _replace_ci(out, iso, "<disc image>")
        fwd = iso.replace("\\", "/")
        if fwd != iso:
            out = _replace_ci(out, fwd, "<disc image>")
    for h in sorted(homes, key=len, reverse=True):
        if len(h) <= 1:
            continue
        out = _replace_ci(out, h, "~")
    if redact_emails:
        out = _EMAIL_RE.sub("<email>", out)
    if len(user) >= 3:
        out = _replace_ci(out, user, "<user>")
    return out


def scrub_ini(text: str, homes: list[str] | None = None, user: str | None = None,
              iso_paths: list[str] | None = None) -> str:
    extra = list(iso_paths or []) + iso_paths_from_ini(text)
    lines: list[str] = []
    for raw in text.splitlines():
        t = raw.strip()
        if "=" in t:
            k = t.split("=", 1)[0].strip().lower()
            if k in ("iso", "disc"):
                lines.append(f"{k}=<disc image>")
                continue
        lines.append(raw.rstrip("\r"))
    return scrub_text("\n".join(lines) + "\n", homes=homes, user=user, iso_paths=extra)


def allowed_name(path: str) -> bool:
    norm = path.lower().replace("\\", "/")
    if ("/mc0/" in norm or norm.startswith("mc0/") or
            "/generated/" in norm or norm.startswith("generated/") or
            "baslus-21590" in norm or "slus_215" in norm):
        return False
    return not any(norm.endswith(ext) for ext in BLOCKED_EXTS)


def self_test() -> int:
    homes = home_spellings(r"C:\Users\Alice")
    sample = "iso=D:\\Games\\VCS.iso\npath=C:\\Users\\Alice\\Docs\\Alice.txt\nmail=alice@example.com\n"
    got = scrub_ini(sample, homes=homes, user="Alice")
    want = "iso=<disc image>\npath=~\\Docs\\<user>.txt\nmail=<email>\n"
    assert got == want, f"scrub mismatch:\nGOT : {got!r}\nWANT: {want!r}"
    assert not allowed_name("mc0/BASLUS-21590GTA40001/1 Soldier")
    assert not allowed_name("vcs.iso")
    assert allowed_name("logs/game-20261215.log")
    print("[bugreport] scrub self-test ok")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--check-scrub", action="store_true")
    ap.add_argument("folder", nargs="?")
    ap.add_argument("out", nargs="?")
    a = ap.parse_args()
    if a.check_scrub:
        return self_test()
    if not a.folder:
        ap.print_help()
        return 1
    out = a.out or (a.folder.rstrip("/\\") + ".zip")
    homes, user = env_rules()
    with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as z:
        for root, _, files in os.walk(a.folder):
            for fn in sorted(files):
                full = os.path.join(root, fn)
                rel = os.path.relpath(full, a.folder).replace(os.sep, "/")
                if not allowed_name(rel):
                    continue
                ext = os.path.splitext(fn)[1].lower()
                if ext == ".png":
                    z.write(full, rel, compress_type=zipfile.ZIP_STORED)
                elif ext in (".ini", ".txt", ".log", ".json", ".csv", ".md"):
                    with open(full, "r", encoding="utf-8", errors="replace") as f:
                        txt = f.read()
                    scrubbed = scrub_ini(txt, homes=homes, user=user) if ext == ".ini" else scrub_text(txt, homes=homes, user=user)
                    z.writestr(rel, scrubbed.encode("utf-8"))
    print(f"[bugreport] wrote {out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
