#!/usr/bin/env python3
"""The pictures and fonts of your own copy of the "GTA6 HUD" mod (San Andreas), for the HUD-VI example.

    python -I tools/hud_vi_assets.py "GTA6 HUD" modloader/HUD-VI

Reads gta6hud_icons.txd and two of fonts/, writes icons/<name>.png, fonts/label.ttf and fonts/money.ttf into the mod's folder.
Those files are their author's: for your own game, not for this repository."""
import argparse
import re
import shutil
import struct
from pathlib import Path

from PIL import Image

NATIVE, D3D9_A8R8G8B8 = 0x15, 21


def icons(data):
    """(name, picture or None) of each texture of a San Andreas (D3D9) dictionary; None: not a 32-bit one"""
    at = 28  # the dictionary's header and its struct
    while at + 12 <= len(data):
        kind, size = struct.unpack_from("<II", data, at)
        body = data[at + 24:at + 12 + size]
        at += 12 + size
        if kind != NATIVE or len(body) < 92:
            continue
        name = body[8:40].split(b"\0")[0].decode("ascii", "replace")
        colours, width, height = struct.unpack_from("<IHH", body, 76)
        pixels = body[92:92 + width * height * 4]
        whole = colours == D3D9_A8R8G8B8 and width and height and len(pixels) == width * height * 4
        yield name, Image.frombytes("RGBA", (width, height), pixels, "raw", "BGRA") if whole else None


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("source", type=Path)
    ap.add_argument("mod", type=Path)
    a = ap.parse_args()
    for folder in ("icons", "fonts"):
        (a.mod / folder).mkdir(parents=True, exist_ok=True)
    done, left = 0, []
    for name, picture in icons((a.source / "gta6hud_icons.txd").read_bytes()):
        plain = re.fullmatch(r"(\w+)icon", name)
        if picture and plain:
            picture.save(a.mod / "icons" / (plain[1] + ".png"))
            done += 1
        else:
            left.append(name)
    for source, name in (("GTAArtDeco-Medium.ttf", "label.ttf"), ("pricedown.ttf", "money.ttf")):
        shutil.copyfile(a.source / "fonts" / source, a.mod / "fonts" / name)
    print("%d icons, 2 fonts%s" % (done, "; left out: " + ", ".join(left) if left else ""))


if __name__ == "__main__":
    main()
