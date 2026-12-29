#!/usr/bin/env python3
"""The HUD a mod's script draws (src/game/vcs_lua*.cpp, vcs_hud_parts.cpp; docs/MODS.md "HUD mods in Lua").

    python tools/luahud_check.py [OUT] [--mod examples/lua/HUD-VI] [--port 47910] [--rhi vulkan] [--size 1920x1080]

Three hidden games at once - a bare script, the mod, the example as the repository has it: what the script reads against the game's memory, the pieces of the
game's HUD put away and back, the shapes on the screen, the mod's switches, nothing of it over the pause menu, no fault. Pictures in OUT
(build/luahud)."""
import argparse
import os
import shutil
import struct
import sys
import time

import rig
import toolchain as tc

PED = 0x4E4910
BARE = 'hud.with_game(true)\nevents.on("frame", function() hud.rect(20, 20, 40, 40, {r=255, g=0, b=255, anchor="left"}) ' \
       'hud.circle(100, 40, 20, {r=255, g=128, b=0, anchor="left"}) hud.poly({140, 20, 180, 20, 160, 60}, {r=255, g=255, b=0, anchor="left"}) ' \
       'hud.image("p.png", 200, 20, 40, 40, {anchor="left"}) end)\n'


class Run:
    def __init__(self, a, name, mod, port):
        self.a, self.name, self.failed = a, name, []
        mods = os.path.join(os.path.abspath(a.out), "mods_" + name)
        shutil.rmtree(mods, ignore_errors=True)
        self.mod = os.path.basename(mod) if mod else "Bare"
        if mod:
            shutil.copytree(mod, os.path.join(mods, self.mod))
        else:
            os.makedirs(os.path.join(mods, "Bare", "scripts"))
            with open(os.path.join(mods, "Bare", "scripts", "main.lua"), "w") as f:
                f.write(BARE)
            green_png(os.path.join(mods, "Bare", "p.png"))
        self.g = rig.Game.start(save=rig.default_save(), name="luahud_" + name, port=port, seconds=200,
                                env={"VCS_RHI": a.rhi, "VCS_MENU_LANG": "en", "VCS_ASPECT": "169", "VCS_PERF_OVERLAY": "0",
                                     "VCS_TEST_MODS": "1", "VCS_MODLOADER_DIR": mods,
                                     "PS2X_HIDDEN_WINDOW": a.size, "PS2X_CAPTURE_SIZE": a.size})

    def check(self, what, ok, detail=""):
        print("%s %s: %s%s" % ("ok  " if ok else "FAIL", self.name, what, "" if ok else "  " + str(detail)), flush=True)
        if not ok:
            self.failed.append(what)

    def shot(self, name):
        path = os.path.abspath(os.path.join(self.a.out, "%s_%s.png" % (self.name, name)))
        self.g.cmd("screenshot " + path)
        return path

    def lua(self, code):
        return self.g.cmd("lua exec %s %s" % (self.mod, code))

    def ready(self):
        self.g.wait_ingame()
        self.g.prime()
        self.g.set_time(12, 0)
        self.g.invincible(False)
        time.sleep(1.5)

    def reads(self):
        """What the script reads is what the game's memory has."""
        self.g.cmd("trainer weapon 19")
        time.sleep(1.0)
        ped = self.g.u32(PED)
        slot = self.g.peek(ped + 0x789, 1)[0]
        kind, _, clip, total = struct.unpack("<4i", self.g.peek(ped + 0x578 + slot * 0x1C, 16))
        self.lua("local k, s, c, t = player.weapon(); assert(k == %d and s == %d and c == %d and t == %d, k)" % (kind, slot, clip, total))
        self.check("the weapon in use", kind == 19, kind)
        self.lua("player.set_wanted(2)")
        time.sleep(1.0)
        self.lua("assert(player.wanted() == %d and player.wanted() == 2)" % self.g.u32(ped + 0x920))
        self.check("the wanted level", True)

    def alive(self):
        listed = self.g.cmd("lua list")
        self.check("the script runs without a fault", self.mod + ":ok" in listed, listed)


def green_png(path):
    import zlib
    chunk = lambda k, d: struct.pack(">I", len(d)) + k + d + struct.pack(">I", zlib.crc32(k + d))
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">2I5B", 8, 8, 8, 2, 0, 0, 0)) +
                chunk(b"IDAT", zlib.compress((b"\0" + b"\0\xff\0" * 8) * 8)) + chunk(b"IEND", b""))


def pixels(path):
    from PIL import Image
    return Image.open(path).convert("RGB")


def at(im, x, y):
    """The pixel at x, y of the 640x448 HUD, from the left edge"""
    return im.getpixel((int(x * im.height / 480), int(y * im.height / 448)))


def differs(a, b, box):
    from PIL import ImageChops
    d = ImageChops.difference(a.crop(box), b.crop(box)).convert("L")
    return sum(d.histogram()[48:])


def bare(a):
    r = Run(a, "bare", None, a.port)
    try:
        r.ready()
        r.reads()
        shapes = {"rect": (40, 40, (255, 0, 255)), "circle": (100, 40, (255, 128, 0)), "poly": (160, 32, (255, 255, 0)), "image": (220, 40, (0, 255, 0))}
        im = pixels(r.shot("shapes"))
        for what, (x, y, colour) in shapes.items():
            got = at(im, x, y)
            r.check(what + " on the screen", all(abs(p - q) < 12 for p, q in zip(got, colour)), got)
        r.g.health(60)
        r.lua("player.set_armour(50)")
        # each piece changes the picture's top right corner when it goes; all back, it is as it was
        for piece in ("money", "weapon", "wanted", "health", "armour", "clock"):
            r.lua('for _, p in ipairs({"money", "weapon", "wanted", "health", "armour", "clock"}) do hud.hide(p, p ~= "%s") end' % piece)
            time.sleep(0.4)
            only = pixels(r.shot("only_" + piece))
            r.lua('hud.hide("%s")' % piece)
            time.sleep(0.4)
            none = pixels(r.shot("no_" + piece))
            w, h = only.size
            n = differs(only, none, (int(w * 0.6), 0, w, int(h * 0.35)))
            print("     %s: %d pixels" % (piece, n))
            r.check(piece + " put away", n > 60, n)
        option = r.g.u32(0x48F3D0) + 0x28
        r.g.cmd("poke 0x%x 00000000" % option)
        time.sleep(0.6)
        off = pixels(r.shot("hud_off"))
        r.check("nothing with the HUD switched off", all(sum(abs(p - q) for p, q in zip(at(off, x, y), c)) > 60 for x, y, c in shapes.values()))
        r.g.cmd("poke 0x%x 01000000" % option)
        time.sleep(0.6)
        r.check("back with the HUD", all(sum(abs(p - q) for p, q in zip(at(pixels(r.shot("hud_on")), x, y), c)) < 36 for x, y, c in shapes.values()))
        r.g.cmd("press Escape")
        time.sleep(2.5)
        paused = pixels(r.shot("paused"))
        r.check("nothing over the pause menu", all(sum(abs(p - q) for p, q in zip(at(paused, x, y), c)) > 60 for x, y, c in shapes.values()))
        r.g.cmd("press Escape")
        time.sleep(2.0)
        r.alive()
    finally:
        r.g.quit()
    return r.failed


def mod(a):
    r = Run(a, "mod", os.path.abspath(a.mod), a.port + 1)
    try:
        r.ready()
        r.shot("calm")
        r.reads()
        r.lua("player.set_armour(80)")
        r.g.cmd("trainer money 12345")
        time.sleep(0.6)
        r.shot("all")
        r.g.health(70)
        time.sleep(0.15)
        im = pixels(r.shot("hit"))
        near = lambda x, y, c: all(abs(p - q) < 40 for p, q in zip(im.getpixel((int(x * im.height / 1080), int(y * im.height / 1080))), c))
        r.check("the health bar starts beside its icon", near(75, 45, (245, 172, 198)), im.getpixel((75, 45)))
        star = im.getpixel((im.width - int(45.2 * im.height / 1080), int(44.4 * im.height / 1080)))
        r.check("a lit star at the right edge", min(star) > 200, star)
        r.g.health(20)
        time.sleep(1.0)
        r.shot("low")
        for kind in (1, 17, 24, 29, 30, 32, 34):
            r.g.cmd("trainer weapon %d" % kind)
            time.sleep(0.5)
            r.shot("weapon%d" % kind)
        time.sleep(4.0)
        r.shot("later")
        r.g.cmd("press Escape")
        time.sleep(2.5)
        r.shot("paused")
        r.g.cmd("press Escape")
        time.sleep(1.5)
        r.alive()
        with open(r.g.log_path, errors="replace") as f:
            bad = [l for l in f if "[lua" in l and "error" in l or "font not usable" in l]
        r.check("no error in the log", not bad, bad[:2])
    finally:
        r.g.quit()
    return r.failed


def plain(a):
    """The example as it is in the repository (no fonts; one picture made here), each switch off, then a script that fails."""
    r = Run(a, "plain", os.path.join(tc.ROOT, "examples", "lua", "HUD-VI"), a.port + 2)
    folder = os.path.join(os.path.abspath(a.out), "mods_plain", r.mod)
    os.makedirs(os.path.join(folder, "icons"))
    green_png(os.path.join(folder, "icons", "colt45.png"))  # the pistol's; without one the game's own icon stays
    main, values = os.path.join(folder, "scripts", "main.lua"), {"always": "1"}

    def switch(key, value):  # as the settings menu saves it; the script starts again and reads it
        values[key] = value
        with open(os.path.join(folder, "settings.ini"), "w") as f:
            f.write("[settings]\n" + "".join("%s=%s\n" % kv for kv in values.items()))
        os.utime(main)
        time.sleep(1.3)

    try:
        r.ready()
        r.lua("player.set_wanted(3)")
        r.g.cmd("trainer weapon 19")
        switch("always", "1")
        r.lua("player.set_armour(50)")
        r.g.cmd("trainer money 500")
        time.sleep(0.8)
        before = pixels(r.shot("on"))
        w, h = before.size
        left, right = (0, 0, int(w * 0.18), int(h * 0.055)), (int(w * 0.6), 0, w, int(h * 0.35))
        for key, where in (("bars", left), ("stars", right), ("weapon", right), ("money", right), ("clock", right)):
            switch(key, "1" if key == "clock" else "0")
            after = pixels(r.shot("switch_" + key))
            n = differs(before, after, where)
            r.check("the switch " + key, n > 60, n)
            before = after
        r.alive()
        with open(main, "w") as f:
            f.write('for _, p in ipairs({"health", "armour", "wanted", "money", "weapon", "clock"}) do hud.hide(p) end\n'
                    'wait(3000)\nerror("on purpose")\n')
        time.sleep(2.5)
        hidden = pixels(r.shot("hidden"))
        time.sleep(3.0)
        r.check("a script that fails is stopped", r.mod + ":fault" in r.g.cmd("lua list"))
        back = pixels(r.shot("fault"))
        r.check("the game's HUD comes back after it", differs(hidden, back, right) > 2000, differs(hidden, back, right))
    finally:
        r.g.quit()
    return r.failed


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("out", nargs="?", default=os.path.join(tc.ROOT, "build", "luahud"))
    ap.add_argument("--mod", default=os.path.join(tc.ROOT, "examples", "lua", "HUD-VI"))
    ap.add_argument("--port", type=int, default=47910)
    ap.add_argument("--rhi", default="vulkan")
    ap.add_argument("--size", default="1920x1080")
    ap.add_argument("--only", choices=("bare", "mod", "plain"))
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    os.environ.setdefault("VCS_GAME_SLOTS", "3")
    from concurrent.futures import ThreadPoolExecutor
    runs = [f for f in (bare, mod, plain) if a.only in (None, f.__name__)]
    with ThreadPoolExecutor(3) as pool:
        failed = sum(pool.map(lambda f: f(a), runs), [])
    print("%d failed" % len(failed))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
