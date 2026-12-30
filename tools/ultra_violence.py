#!/usr/bin/env python3
"""Puts the player's own download of the Ultra Violence mod (San Andreas) where the game reads it. Standard library only.

    python tools/ultra_violence.py install FILE.zip [--modloader DIR]

Only what the game reads leaves the zip, into modloader/Ultra Violence/: the executions' animations, cameras, tables and
sounds (manhunt/, manhunt2/). Nothing that is already there is replaced; the zip stays as it is.
"""
import argparse
import os
import re
import shutil
import sys
import zipfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import toolchain as c  # noqa: E402

WANTED = re.compile(r"(?:.*/)?(manhunt2?)/([^/\\:]+\.(?:ini|ifp|root|hands)|sounds/[^/\\:]+\.wav)", re.I)
MOST = 64 << 20  # bytes of one file: the largest real one is a fraction of it


def contents(archive):
    """{path in the mod's folder: entry}, or None if this is not the mod."""
    found = {}
    for info in archive.infolist():
        name = info.filename.replace("\\", "/")
        if info.is_dir() or info.file_size > MOST or ".." in name.split("/"):
            continue
        if m := WANTED.fullmatch(name):
            found[m[1].lower() + "/" + m[2]] = info
    return found if any(p.lower().endswith("/executions.ini") for p in found) else None


def install(path, modloader):
    target = os.path.join(modloader, "Ultra Violence")
    part = os.path.join(modloader, ".ultra-violence.part")
    shutil.rmtree(part, ignore_errors=True)  # ours, from an install that was cut short
    try:
        with zipfile.ZipFile(path) as archive:
            files = contents(archive)
            if files is None:
                c.fail("This file is not the Ultra Violence mod: " + os.path.basename(path), "not_the_mod")
            for rel, info in files.items():
                out = os.path.join(part, *rel.split("/"))
                os.makedirs(os.path.dirname(out), exist_ok=True)
                with archive.open(info) as src, open(out, "wb") as dst:  # the zip's own checksums are verified
                    shutil.copyfileobj(src, dst)
        os.makedirs(target, exist_ok=True)
        for name in sorted(os.listdir(part)):
            if not os.path.exists(os.path.join(target, name)):
                os.replace(os.path.join(part, name), os.path.join(target, name))
    except (OSError, zipfile.BadZipFile, EOFError, RuntimeError) as e:
        c.fail("The mod could not be installed: " + str(e), "mod_failed")
    finally:
        shutil.rmtree(part, ignore_errors=True)
    print("%d files in %s" % (len(files), target))
    c.event(result="ultra_violence", files=len(files))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    one = sub.add_parser("install")
    one.add_argument("file")
    one.add_argument("--modloader", default=os.path.join(c.ROOT, "modloader"))
    a = ap.parse_args()
    install(a.file, a.modloader)


if __name__ == "__main__":
    main()
