#!/usr/bin/env python3
"""The speaker's name before the subtitles' lines (Enhancements > Subtitles > Speaker's name; src/game/vcs_subtitle_names.cpp).

    python tools/subnames_check.py [OUT] [--port 47900] [--rhi vulkan] [--size 1280x720]

Three hidden games side by side. "queue": the game's own texts put into its message queue: a named line, a line spoken by nobody
known, an instruction; the text the HUD gets (CHud +0x1C) and, on the screen, the name's colour beside
the line's, in the game's letters, in Oswald and with Subtitle colour: White; Brief. "long": lines that
need one more row with the name than without. "story": a new game from an empty card, the
first cutscene's and the first mission's own lines. Pictures go to OUT (build/subnames). No text of the game is printed."""
import argparse
import os
import re
import struct
import sys
import threading
import time

import rig
import toolchain as tc

QUEUE, MESSAGES, NOW, HUD, TEXTS, OPTIONS = 0x741210, 0x72CB70, 0x4CD104, 0x48F374, 0x48A2A0, 0x48F3D0
SCRATCH = 0x70000  # the text mods' room for a text (vcs_textmod.cpp); none is on here
NONE = 0xFFFFFFFF


def speakers():
    """{key: name} of src/game/speakers.inc"""
    with open(os.path.join(tc.ROOT, "src", "game", "speakers.inc"), encoding="utf-8") as f:
        rows = re.findall(r'\{"([^"]*)",((?:\s*"[^"]*")+)\}', f.read())
    return {k: name for name, keys in rows for k in "".join(re.findall(r'"([^"]*)"', keys)).split()}


def short(name):
    return name if name == "Phil Collins" else name.split(" ")[0]


def utf16(g, a):
    return g.peek(a, 512).decode("utf-16-le", "replace").split("\0")[0]


def table(g, mission=False):
    """{key: address} of the texts loaded"""
    at = g.u32(TEXTS) + (0x10 if mission else 0)
    entries, count = g.u32(at), g.u32(at + 4)
    if not 0 < count < 20000:
        return {}
    raw = b"".join(g.peek(entries + i, min(4092, count * 12 - i)) for i in range(0, count * 12, 4092))
    return {raw[i + 4:i + 12].split(b"\0")[0].decode("latin-1"): struct.unpack_from("<I", raw, i)[0] for i in range(0, len(raw), 12)}


class Run:
    def __init__(self, a, name, port, save):
        self.a, self.name, self.failed, self.who = a, name, [], speakers()
        self.g = rig.Game.start(save=save, name="subnames_" + name, port=port, seconds=150,
                                env={"VCS_RHI": a.rhi, "VCS_MENU_LANG": "en", "VCS_ASPECT": "169",
                                     "VCS_PERF_OVERLAY": "0", "PS2X_HIDDEN_WINDOW": a.size, "PS2X_CAPTURE_SIZE": a.size})

    def check(self, name, ok, detail=""):
        print("%s %s: %s%s" % ("ok  " if ok else "FAIL", self.name, name, "" if ok else "  " + str(detail)), flush=True)
        if not ok:
            self.failed.append(name)

    def shot(self, name):
        path = os.path.abspath(os.path.join(self.a.out, "%s_%s.png" % (self.name, name)))
        self.g.cmd("screenshot " + path)
        return path

    def shown(self):
        return utf16(self.g, self.g.u32(HUD) + 0x1C)

    def put(self, address, big=0):
        """The text into the queue's first place for ten seconds; what the HUD then has."""
        slot = struct.pack("<IHHII6IIB", address, 1, 0, 10000, self.g.u32(NOW), *(NONE,) * 6, 0, big)
        self.g.cmd("poke 0x%x %s" % (QUEUE, slot.hex()))
        time.sleep(0.5)
        return self.shown()

    def subtitles_on(self):
        """The names, and the game's own option for the subtitles (off on a new card)."""
        self.setting("subtitle_names", 1)
        self.g.cmd("poke 0x%x 01000000" % (self.g.u32(OPTIONS) + 0xC))

    def setting(self, key, value):
        self.g.cmd("setting enhance.%s %s" % (key, value))
        time.sleep(0.4)


def colours(path, top=7):
    """(pink pixels, white pixels) below `top` tenths of the picture"""
    w, h, rows = tc.read_png(path)
    pink = white = 0
    for row in rows[h * top // 10:]:
        step = len(row) // w
        for x in range(w // 6 * step, w * 5 // 6 * step, step):
            r, g, b = row[x], row[x + 1], row[x + 2]
            pink += r > 210 and 100 < g < 160 and 150 < b < 210
            white += r > 245 and g > 245 and b > 245
    return pink, white


def queue(run):
    g = run.g
    g.wait_ingame()
    g.set_time(23, 0)
    run.subtitles_on()
    texts = table(g)
    said = {k: a for k, a in texts.items() if k in run.who}
    named = "LAC1_02" if "LAC1_02" in said else next(k for k in said if run.who[k])
    line, name = utf16(g, said[named]), short(run.who[named])
    plain = re.sub("^~w~", "", line)
    lead = "~y~%s: ~w~" % name
    got = run.put(said[named])
    run.check("a named line", got == lead + line, (named, len(got), len(line)))
    unnamed = next((k for k in said if not run.who[k]), None)
    if unnamed:
        run.check("a line of nobody known", run.put(said[unnamed]) == utf16(g, said[unnamed]), unnamed)
    # an instruction: neither spoken nor with a control or a number in it, for those the game writes itself
    other = next(k for k, a in texts.items() if k not in run.who and 20 < len(utf16(g, a)) < 90 and "~" not in utf16(g, a))
    run.check("an instruction", run.put(texts[other]) == utf16(g, texts[other]), other)
    run.setting("subtitle_names", 0)
    run.check("off", run.put(said[named]) == line and run.put(said[named], 1) == line)
    before = colours(run.shot("off"))
    run.setting("subtitle_names", 1)
    for font, colour, label in ((0, 0, "game"), (1, 0, "oswald"), (1, 1, "oswald_white")):
        run.setting("subtitle_font", font)
        run.setting("subtitle_colour", colour)
        for big in (0, 1):
            run.put(said[named], big)
            pink, white = colours(run.shot("%s_%d" % (label, big)))
            run.check("the name's colour beside the line's, %s, kind %d" % (label, big), pink > before[0] + 60 and white > 200,
                      (before, pink, white))
    # Brief keeps the speaker apart from the line, once
    g.cmd("poke 0x%x %s" % (MESSAGES, struct.pack("<9I", said[named], *(NONE,) * 6, 0, 0).hex()))
    g.cmd("gmenu brief")
    time.sleep(1)
    rows = [r.split("\t") for r in g.cmd("gmenu rows").removeprefix("ok").strip(" \n").split(" | ")]
    run.check("Brief", len(rows) == 1 and rows[0][1] == "dialogue:" + run.who[named] and rows[0][0].strip() == plain.replace("~n~", " ").strip(),
              [r[1:] for r in rows])


def long_lines(run):
    """Lines of our own under a named line's key: with the name, nothing of them may be lost below the screen."""
    g = run.g
    g.wait_ingame()
    g.set_time(23, 0)
    run.subtitles_on()
    texts = table(g)
    named = next(k for k in texts if run.who.get(k))
    entry = g.u32(g.u32(TEXTS)) + 12 * list(texts).index(named)
    words = ("Nobody in this town ever told me just how long a sentence may be before its end falls off the screen, and that is a real pity, "
             "so here is one more of them for you")
    for font, length, size in ((0, 139, 100), (0, 155, 100), (1, 139, 100), (1, 155, 100), (1, 95, 150)):
        g.cmd("poke 0x%x %s" % (SCRATCH, (words[:length - 5].rstrip() + " END.\0").encode("utf-16-le").hex()))
        g.cmd("poke 0x%x %s" % (entry, struct.pack("<I", SCRATCH).hex()))
        run.setting("subtitle_font", font)
        run.setting("subtitle_size", size)
        white = []
        for names in (0, 1):
            run.setting("subtitle_names", names)
            run.put(SCRATCH)
            white.append(colours(run.shot("%d_%d_%d_%s" % (font, length, size, "on" if names else "off")), 5)[1])
        run.check("%d letters, whole with the name, font %d at %d %%" % (length, font, size), white[1] > white[0] * 0.98 > 500, white)


def story(run):
    """Every line of the intro and of the mission's start against its text's key."""
    g, t0, seen, wrong = run.g, time.time(), {}, []
    known, shots = {}, 0
    run.setting("subtitle_font", 1)
    while not g.u32(OPTIONS) and time.time() - t0 < 60:
        time.sleep(0.2)
    run.subtitles_on()
    while time.time() - t0 < run.a.story:
        time.sleep(0.25)
        try:
            address = g.u32(QUEUE)
            if not address:
                continue
            if address not in known:
                known = {a: k for k, a in {**table(g), **table(g, True)}.items()}
            text, key = run.shown(), known.get(address)
            if g.u32(QUEUE) != address or not text:
                continue
        except (RuntimeError, OSError, ValueError):
            continue
        name = run.who.get(key)
        ok = text.startswith("~y~%s: ~w~" % short(name)) if name else not text.startswith("~y~")
        if key in seen:
            seen[key] = seen[key] or ok  # (read while the line changed)
            continue
        time.sleep(0.3)
        seen[key] = ok
        if name and shots < 12:
            shots += 1
            run.shot("line%02d_%s" % (shots, key))
    wrong = [k for k, ok in seen.items() if not ok]
    named = [k for k in seen if run.who.get(k)]
    print("     story, %.0f s: %d messages, %d with a name (%s)" % (time.time() - t0, len(seen), len(named), " ".join(map(str, seen))))
    run.check("the story's own lines have their speakers", len(named) >= 3 and not wrong, (len(named), wrong))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("out", nargs="?", default=os.path.join(tc.BUILD, "subnames"))
    ap.add_argument("--port", type=int, default=47900)
    ap.add_argument("--rhi", default="d3d12" if tc.IS_WINDOWS else "vulkan")
    ap.add_argument("--size", default="1280x720")
    ap.add_argument("--story", type=float, default=60, help="seconds of the new game")
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    os.environ.setdefault("VCS_GAME_SLOTS", "3")  # all games at once
    runs = [(queue, Run(a, "queue", a.port, rig.default_save())),
            (long_lines, Run(a, "long", a.port + 2, rig.default_save())),
            (story, Run(a, "story", a.port + 1, None))]

    def go(what, run):
        try:
            what(run)
            run.check("still running", run.g.alive())
        except Exception as e:  # noqa: BLE001
            run.check("run", False, repr(e))
        finally:
            if run.g.alive():
                run.g.quit()

    threads = [threading.Thread(target=go, args=r) for r in runs]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    failed = sum(len(r.failed) for _, r in runs)
    print("%d failed" % failed)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
