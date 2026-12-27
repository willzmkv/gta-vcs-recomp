#!/usr/bin/env python3
"""The global menu's map and its icons: the HD HUD's, or the game's own.

    python tools/menu_map.py [ISO] [--out DIR] [--force]     DIR/map.png, DIR/icons.png (default: menu_art/ next to vcs.exe)
    python tools/menu_map.py [ISO] --radar DIR               the disc's 64 radar tiles joined, for a look

tools/build.py runs it after building the game. What it writes stays in the build folder, never in git or a release.

map.png is the pause menu's map (gta3_pause_map) as a texture pack among the player's mods has it, else the project's HD HUD
(assets/map: 4096x4096), copied as it is; without either, the radar's tiles from the disc laid out the same way. Its alpha is the PS2's
(128: opaque). icons.png is 8 x 7 cells of 128 pixels, the radar's icons by the game's number for them; the few the packs do not
have are the disc's 16x16 ones enlarged. docs/game-internals.md 6m has the numbers and where the map lies in the world.
"""
import argparse
import mmap
import os
import shutil
import struct
import sys
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import toolchain as tc  # noqa: E402
import txd2xtx  # noqa: E402
import vcs_disc  # noqa: E402

VERSION = "4"  # raise it when what is written changes
CELL, COLUMNS, ROWS = 128, 8, 7
OWN = os.path.join(tc.ROOT, "assets", "map")
MAP = "d9b6d82c4afcf5db"  # a pack's file: the start of its PCSX2 name (the texture's hash)
# number -> (the game's name, a pack's file)
ICONS = {
    2: ("arrow", None), 3: ("radar_north", "f4b244d8be2a66e0"), 4: ("gun", "d7f99fe15ed9a9a2"), 5: ("gun", "d7f99fe15ed9a9a2"),
    6: ("radar_save", "819d9bdf4a11acbf"), 7: ("property", None), 8: ("spray", "2b176dd78166d39c"), 9: ("phone", None),
    10: ("radar_bomb", "8ed5e1f62e312829"), 11: ("radar_cshop", None), 12: ("radar_powerup", None), 13: ("mp_base", None),
    14: ("mp_checkpoint", None), 15: ("mp_player", None), 16: ("mp_objective", None), 17: ("mp_car", None), 18: ("mp_tank", None),
    19: ("mp_carlockup", None), 20: ("mp_targetplayer", None), 29: ("radar_empire", "ef6e8bd2a62e5a7a"),
    30: ("radar_empire_dam", "a4bb1dcd8ae534a4"), 31: ("radar_empire_con", "8d2a988069791fab"), 32: ("emipreattack01", None),
    33: ("emipreattack02", None), 34: ("emipreattack03", None), 35: ("radar_bryan", "1fe93ce83c0d7b0c"),
    36: ("radar_gonz", "d789ab008c9755ff"), 37: ("radar_lance", "f35715401acfdbf9"), 38: ("radar_louise", "57ee4024d554ad66"),
    39: ("radar_marty", "aa18fa2975607467"), 40: ("radar_phil", "d5823163550a5ac8"), 41: ("radar_reni", "c578205c54e82685"),
    42: ("radar_diaz", "d1f4569bfbc088be"), 43: ("radar_jerry", "3550c591f7aa8894"), 44: ("radar_mendez", "1d6cf599de438a9a"),
    45: ("radar_umberto", "b569fe1da99957b1"), 46: ("radar_plane", "7102291cea5fdded"), 47: ("radar_gunshop", "4623bf9831ed8d05"),
    48: ("radar_usj", "fa67bf040d5df219"), 49: ("radar_rampage", None), 50: ("radar_balloon", "c7537c2e599c527f"),
}
ICONS.update({21 + i: ("arrow_%02d" % i, file) for i, file in enumerate((  # the player: up, then clockwise
    "d9fd71b215ec0293", "b22f2b8a63cd03bf", "b064a6503779ee28", "db0edcc2af6207db",
    "442b99f27828b534", "49b8fdb5d56c1ddd", "de400b7b85f2e9fa", "2def32d165a8f56f"))})
TILES, TILE = 8, 128  # the radar's tiles: 8 x 8 for the world from -2000 to 2000
# the pause map: u = x * SCALE + LEFT, v = TOP - y * SCALE (src/menu/map_page.cpp)
SCALE, LEFT, TOP = 0.00027482, 0.61511, 0.46507


def pack_files():
    """{the start of a PCSX2 name: its PNG}: the packs the player has - the mods beside vcs.exe first, then the source
    folder's -, then the project's own copy of the HD HUD (assets/map, by the game's names)."""
    wanted = {MAP} | {f for _, f in ICONS.values() if f}
    found = {}
    for base in (os.path.dirname(tc.VCS_EXE), tc.ROOT):
        for name in ("modloader", "textures", "SLUS-21590"):
            for folder, dirs, files in os.walk(os.path.join(base, name)):
                dirs[:] = sorted(d for d in dirs if d.lower() != "dumps")
                for f in sorted(files):
                    key = f.split("-")[0].lower()
                    if key in wanted and f.lower().endswith(".png"):
                        found.setdefault(key, os.path.join(folder, f))
    for name, key in [("map", MAP)] + [i for i in ICONS.values() if i[1]]:
        path = os.path.join(OWN, name + ".png")
        if os.path.isfile(path):
            found.setdefault(key, path)
    return found


# ---- the disc ----
def tiles(iso_path):
    """The radar's 64 texture dictionaries (GTA3PS2.IMG has no directory of its own: they are found by name)."""
    iso = vcs_disc.IsoImage(iso_path)
    img = next(r for p, r in iso.walk() if p.upper().endswith("GTA3PS2.IMG"))
    start, out = img["lba"] * vcs_disc.SECTOR, []
    with open(iso_path, "rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as m:
        at = start
        for n in range(TILES * TILES):
            name = m.find(b"radar%02d\0" % n, at, start + img["size"])
            head = m.rfind(b"xet\0", max(start, name - 64 * vcs_disc.SECTOR), name) if name >= 0 else -1
            if head < 0 or (head - start) % vcs_disc.SECTOR:
                raise ValueError("no radar%02d in GTA3PS2.IMG" % n)
            out.append(bytes(m[head:head + struct.unpack_from("<I", m, head + 8)[0]]))
            at = name + 1
    return out


def radar(iso_path):
    """The tiles joined: 1024 rows of 1024 (r, g, b, a)."""
    rows = [[] for _ in range(TILES * TILE)]
    for n, data in enumerate(tiles(iso_path)):
        for y, row in enumerate(txd2xtx.read_xtx(data)[0]["rows"]):
            rows[n // TILES * TILE + y] += row
    return rows


def pause_map(iso_path, size=2048):
    """The tiles where the pause menu's map has them, the sea left out: RGBA rows with the PS2's alpha."""
    source = radar(iso_path)
    sea = {p for row in source for p in row if p[2] > p[0] + 40}
    packed = [[b"\0\0\0\0" if p in sea else bytes(p[:3]) + b"\x80" for p in row] for row in source]
    side = TILES * TILE

    def pixel(at, first, sign):  # of the tiles, for a pixel of the map
        world = sign * ((at + 0.5) / size - first) / SCALE
        return int((world * sign + 2000) * side / 4000)
    columns = [pixel(x, LEFT, 1) for x in range(size)]
    out = []
    for y in range(size):
        r = pixel(y, TOP, -1)
        out.append(b"".join(packed[r][c] if 0 <= c < side else b"\0\0\0\0" for c in columns) if 0 <= r < side else bytes(size * 4))
    return out


def disc_icons(iso_path, names):
    """{name: rows of (r, g, b, a 0..255)} out of PS2/GAME.DTZ: the dictionary radar_north is in."""
    iso = vcs_disc.IsoImage(iso_path)
    d = zlib.decompressobj().decompress(iso.read_file(iso.find("PS2/GAME.DTZ")))
    word = lambda a: struct.unpack_from("<I", d, a)[0]  # noqa: E731
    first = d.index(b"radar_north\0") - 16
    dictionary, link, out = word(first + 4), first + 8, {}
    for _ in range(400):
        node = link - 8
        name = d[node + 16:node + 48].split(b"\0")[0].decode("latin1")
        if word(node + 4) == dictionary and name in names:
            raster = word(node)
            texels, flags = word(raster + 8), word(raster + 12)
            w, h, depth = 1 << (flags & 63), 1 << (flags >> 6 & 63), flags >> 12 & 63
            n = w * h * depth // 8
            index = [v for b in d[texels:texels + n] for v in (b & 15, b >> 4)] if depth == 4 else list(d[texels:texels + n])
            palette = [tuple(d[texels + n + 4 * i:texels + n + 4 * i + 4]) for i in range(16 if depth == 4 else 256)]
            if depth == 8:
                palette = [palette[txd2xtx._csm1(i)] for i in range(256)]
            out[name] = [[palette[index[y * w + x]][:3] + (min(255, palette[index[y * w + x]][3] * 2),) for x in range(w)]
                         for y in range(h)]
        link = word(link)
        if link == first + 8:
            break
    return out


def enlarged(rows, size=CELL):
    """A small icon of few colours at `size`: each colour's share around a point, the strongest wins, so that the steps
    of the outlines become curves and the areas stay flat."""
    h, w = len(rows), len(rows[0])
    colours, kinds = [], []
    for row in rows:
        line = []
        for p in row:
            p = p if p[3] >= 40 else (0, 0, 0, 0)
            best = min(range(len(colours)), key=lambda i: sum((a - b) ** 2 for a, b in zip(p, colours[i])), default=-1)
            if best < 0 or sum((a - b) ** 2 for a, b in zip(p, colours[best])) > 900:
                best = len(colours)
                colours.append(p)
            line.append(best)
        kinds.append(line)
    count = len(colours)

    def weights(n):  # per output pixel: [(input pixel, its share)], a Gaussian
        out = []
        for i in range(size):
            at = (i + 0.5) * n / size - 0.5
            near = [(k, 2.718281828 ** (-(k - at) ** 2 / (2 * 0.55 ** 2))) for k in range(int(at) - 2, int(at) + 4)]
            total = sum(v for _, v in near)
            out.append([(k, v / total) for k, v in near])
        return out
    across, down = weights(w), weights(h)
    empty = [0.0] * count
    wide = []
    for line in kinds:
        out = []
        for near in across:
            share = list(empty)
            for k, v in near:
                if 0 <= k < w:
                    share[line[k]] += v
            out.append(share)
        wide.append(out)
    result = []
    for near in down:
        used = [(wide[k], v) for k, v in near if 0 <= k < h]
        out = []
        for x in range(size):
            share = [sum(r[x][c] * v for r, v in used) ** 9 for c in range(count)]
            total = sum(share) or 1
            alpha = sum(s * c[3] for s, c in zip(share, colours)) / total
            solid = sum(s * c[3] for s, c in zip(share, colours)) or 1
            out.append(tuple(int(sum(s * c[3] * c[i] for s, c in zip(share, colours)) / solid + 0.5) for i in range(3)) + (int(alpha + 0.5),))
        result.append(out)
    return result


# ---- pictures ----
def read_rgba(path):
    """An 8-bit RGBA, RGB, grey or palette PNG: rows of (r, g, b, a)."""
    data, at, idat, palette, clear = open(path, "rb").read(), 8, b"", b"", b""
    while at < len(data):
        n, kind = struct.unpack_from(">I4s", data, at)
        body = data[at + 8:at + 8 + n]
        at += 12 + n
        if kind == b"IHDR":
            width, height, depth, colour, _, _, interlaced = struct.unpack(">2I5B", body)
            if depth != 8 or interlaced:
                raise ValueError("%s: only plain 8-bit PNGs are read" % path)
        elif kind == b"PLTE":
            palette = body
        elif kind == b"tRNS":
            clear = body
        elif kind == b"IDAT":
            idat += body
    size = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}[colour]
    raw, stride, before, rows = zlib.decompress(idat), width * size, bytearray(width * size), []
    for y in range(height):
        kind, line = raw[y * (stride + 1)], bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for x in range(stride) if kind else ():
            a, b, c = (line[x - size] if x >= size else 0), before[x], (before[x - size] if x >= size else 0)
            if kind == 4:
                p = a + b - c
                a = a if abs(p - a) <= abs(p - b) and abs(p - a) <= abs(p - c) else b if abs(p - b) <= abs(p - c) else c
            line[x] = (line[x] + (a if kind in (1, 4) else b if kind == 2 else (a + b) // 2)) & 255
        before = line
        px = [bytes(line[x:x + size]) for x in range(0, stride, size)]
        if colour == 3:
            px = [palette[3 * p[0]:3 * p[0] + 3] + (clear[p[0]:p[0] + 1] or b"\xff") for p in px]
        elif colour in (0, 4):
            px = [p[:1] * 3 + (p[1:] or b"\xff") for p in px]
        rows.append([tuple(p) + (255,) * (4 - len(p)) for p in px])
    return rows


def fitted(rows, size=CELL):
    """In a square cell: larger ones averaged down to it, smaller ones doubled, in the middle."""
    h, w = len(rows), len(rows[0])
    step = max(1, (max(w, h) + size - 1) // size)
    if step > 1:
        def mean(y, x):
            px = [rows[j][i] for j in range(y, min(h, y + step)) for i in range(x, min(w, x + step))]
            solid = sum(p[3] for p in px) or 1
            return tuple(sum(p[i] * p[3] for p in px) // solid for i in range(3)) + (sum(p[3] for p in px) // len(px),)
        rows = [[mean(y, x) for x in range(0, w, step)] for y in range(0, h, step)]
    elif max(w, h) * 2 <= size:
        rows = enlarged(rows, size) if w == h else rows
    h, w = len(rows), len(rows[0])
    left, top, none = (size - w) // 2, (size - h) // 2, (0, 0, 0, 0)
    out = [[none] * size for _ in range(size)]
    for y, row in enumerate(rows):
        out[top + y][left:left + w] = row
    return out


def write_png(path, width, rows):
    def chunk(kind, body):
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body) & 0xFFFFFFFF)
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">2I5B", width, len(rows), 8, 6, 0, 0, 0)) +
                chunk(b"IDAT", zlib.compress(b"".join(b"\0" + r for r in rows), 6)) + chunk(b"IEND", b""))


def icon_sheet(iso_path, packs):
    disc = disc_icons(iso_path, {n for n, f in ICONS.values() if f not in packs})
    made, sheet = {}, [[bytes(CELL * 4)] * COLUMNS for _ in range(ROWS * CELL)]
    for number, (name, file) in ICONS.items():
        if name not in made:
            if file in packs:
                made[name] = fitted([[p[:3] + (min(255, p[3] * 2),) for p in row] for row in read_rgba(packs[file])])
            elif name in disc:
                made[name] = enlarged(disc[name])
        for y, row in enumerate(made.get(name, ())):
            sheet[number // COLUMNS * CELL + y][number % COLUMNS] = b"".join(bytes(p) for p in row)
    return [b"".join(r) for r in sheet]


def make(iso_path, out_dir, force=False):
    """map.png and icons.png in out_dir unless they are there already, from the same pack."""
    packs = pack_files()
    source = "%s %s" % (VERSION, " ".join("%s:%d" % (k, os.path.getsize(p)) for k, p in sorted(packs.items())))
    paths, stamp = [os.path.join(out_dir, n) for n in ("map.png", "icons.png")], os.path.join(out_dir, "map_version.txt")
    if not force and all(map(os.path.isfile, paths)) and os.path.isfile(stamp) and open(stamp).read().strip() == source.strip():
        return
    os.makedirs(out_dir, exist_ok=True)
    if MAP in packs:
        shutil.copyfile(packs[MAP], paths[0])
    else:
        rows = pause_map(iso_path)
        write_png(paths[0], len(rows), rows)
    write_png(paths[1], CELL * COLUMNS, icon_sheet(iso_path, packs))
    with open(stamp, "w") as f:
        f.write(source + "\n")
    print("[build] the menu's map: %s; %d of its icons from there too" %
          (tc.show(packs[MAP]) if MAP in packs else "your disc's radar", len(packs) - (MAP in packs)))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("iso", nargs="?")
    ap.add_argument("--out", default=os.path.join(os.path.dirname(tc.VCS_EXE), "menu_art"))
    ap.add_argument("--force", action="store_true")
    ap.add_argument("--radar")
    a = ap.parse_args()
    iso = tc.find_iso(a.iso)
    if a.radar:
        os.makedirs(a.radar, exist_ok=True)
        txd2xtx.png(os.path.join(a.radar, "map.png"), radar(iso))
        return 0
    make(iso, a.out, a.force)
    return 0


if __name__ == "__main__":
    sys.exit(main())
