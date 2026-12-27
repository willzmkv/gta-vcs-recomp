#!/usr/bin/env python3
"""The global menu's backdrop out of the player's own disc: the pause menu's palms (texture `frontend_background`).

    python tools/menu_art.py [ISO] [--out DIR] [--force]     DIR/palms.svg and palms.png (default: menu_art/ next to vcs.exe)
    python tools/menu_art.py [ISO] --dump DIR                every texture of the menu's dictionary as it is, for a look

tools/build.py runs it after building the game. The result is the game's data: it stays in the build folder, never in
git or a release (docs/game-internals.md 6m). PS2/GAME.DTZ is a zlib stream; the image inside holds the frontend's texture
dictionary as a second zlib stream, which the game inflates each time the menu opens.

The texture is 256x256, far too small for the screen, so the palms are drawn again as smooth curves (tools/vectorise.py):
palms.svg. palms.png is that drawing for the menu: white, its alpha the distance to the outline (0.5 on it), which the
menu's shader turns into a sharp edge at any resolution, in the menu's own colours. The black strip under the original's
picture (behind its tab bar) is left out.
"""
import argparse
import os
import sys
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import toolchain as tc  # noqa: E402
import txd2xtx  # noqa: E402
import vcs_disc  # noqa: E402
import vectorise  # noqa: E402

TEXTURE = "frontend_background"
WIDTH, HEIGHT = 1600, 900  # the atlas slot it goes to (launcher/render/draw.cpp, MenuBackdrop)
REACH = 4  # palms.png pixels from the outline to alpha 0 / 1 (src/menu/screen.cpp, kPalmsReach)
VERSION = "2"  # raise it when palms.png changes


def dictionary(iso_path):
    """The frontend's texture dictionary, inflated."""
    iso = vcs_disc.IsoImage(iso_path)
    image = zlib.decompressobj().decompress(iso.read_file(iso.find("PS2/GAME.DTZ")))
    at = image.find(b"\x78\xda")
    while at >= 0:
        try:
            data = zlib.decompressobj().decompress(image[at:])
            if data[:4] == b"xet\0" and TEXTURE.encode() in data:
                return data
        except zlib.error:
            pass  # two bytes that only look like a stream
        at = image.find(b"\x78\xda", at + 1)
    raise ValueError("no %s in GAME.DTZ" % TEXTURE)


def mask(rows):
    """The palms' alpha, 0..1, one list per row, without the black strip at the bottom."""
    luma = [[p[0] + p[1] + p[2] for p in row] for row in rows]
    ground = luma[0][0]  # the plain colour behind the palms
    used = len(luma)
    while used and max(luma[used - 1]) < ground * 0.9:
        used -= 1
    luma = luma[:used - 3]  # (the rows at the strip are blended with it)
    dark = min(min(row) for row in luma)
    return [[min(1.0, max(0.0, (ground - v) / (ground - dark))) for v in row] for row in luma]


def make(iso_path, out_dir, force=False):
    """palms.svg and palms.png in out_dir unless they are there already. Returns palms.png's path."""
    path, stamp = os.path.join(out_dir, "palms.png"), os.path.join(out_dir, "version.txt")
    if not force and os.path.isfile(path) and os.path.isfile(stamp) and open(stamp).read().strip() == VERSION:
        return path
    textures = {t["name"]: t for t in txd2xtx.read_xtx(dictionary(iso_path))}
    os.makedirs(out_dir, exist_ok=True)
    alpha = mask(textures[TEXTURE]["rows"])
    shapes = vectorise.trace(alpha)
    sx, sy = WIDTH / len(alpha[0]), HEIGHT / len(alpha)
    vectorise.write_svg(os.path.join(out_dir, "palms.svg"), shapes, WIDTH, HEIGHT, sx, sy)
    rows = vectorise.distance_rows(shapes, WIDTH, HEIGHT, sx, sy, REACH)
    txd2xtx.png(path, [[(255, 255, 255, a) for a in row] for row in rows])
    with open(stamp, "w") as f:
        f.write(VERSION + "\n")
    print("[build] the menu's backdrop from your disc: " + tc.show(path))
    return path


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("iso", nargs="?")
    ap.add_argument("--out", default=os.path.join(os.path.dirname(tc.VCS_EXE), "menu_art"))
    ap.add_argument("--force", action="store_true")
    ap.add_argument("--dump")
    a = ap.parse_args()
    iso = tc.find_iso(a.iso)
    if a.dump:
        os.makedirs(a.dump, exist_ok=True)
        for t in txd2xtx.read_xtx(dictionary(iso)):
            txd2xtx.png(os.path.join(a.dump, t["name"] + ".png"), t["rows"])
        return 0
    make(iso, a.out, a.force)
    return 0


if __name__ == "__main__":
    sys.exit(main())
