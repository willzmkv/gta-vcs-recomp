#!/usr/bin/env python3
"""The global menu's check (src/menu, src/ui/global_menu.cpp): opened over the running game on each renderer, walked with
the keyboard and the mouse, settings changed through it.

    python tools/gmenu_check.py [OUT] [--backends d3d12,vulkan,d3d11] [--port 47700] [--boot]

Hidden runs from the rig's card, side by side, one per renderer. Each checks what "gmenu state" answers after every
press and that a setting changed in the menu is the setting changed ("setting KEY"); hidden runs never write vcs.ini.
Pictures of every page go to OUT/<renderer>/ - two of the first page, seconds apart: contents the GPU loses after a frame
show in the second one only. One more run ("pause", skipped with --boot) checks the menu in the pause menu's place: Escape,
Start and a key bound to Start, silence while it is open, a cutscene left alone, the game's own pages through it. --boot: over the loading screens, without waiting for the card's game. Default OUT:
build/gmenu_check. Exit code 0 = pass.
"""
import argparse
import array
import math
import os
import re
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
os.environ.setdefault("VCS_GAME_SLOTS", "4")
import rig  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SIZES = {"d3d11": "1280x960", "vulkan": "3840x2160"}  # one narrower than 16:9 (the layout is centred there), one 4K


def state(g):
    text = g.cmd("gmenu state")
    out = {k: a or b for k, a, b in re.findall(r'(\w+)=(?:"([^"]*)"|(\S+))', text)}
    out["open"] = "closed" not in text
    return out


def run(backend, out, port, boot, results):
    checks = []
    folder = os.path.join(out, backend)
    os.makedirs(folder, exist_ok=True)

    def check(name, ok, detail=""):
        checks.append((name, bool(ok), str(detail)))

    def shot(g, name):
        g.cmd("screenshot " + os.path.abspath(os.path.join(folder, name + ".png")))

    g = None
    size = SIZES.get(backend, "1920x1080")
    try:
        g = rig.Game.start(save=rig.default_save(), name="gmenu_" + backend, port=port,
                           env={"VCS_RHI": backend, "VCS_ASPECT": "", "PS2X_RHI_DEBUG": "1", "VCS_PERF_OVERLAY": "0",
                                "PS2X_HIDDEN_WINDOW": size, "PS2X_CAPTURE_SIZE": size})
        if boot:
            time.sleep(8)
        else:
            g.wait_ingame()

        def press(key):
            g.cmd("press " + key)
            time.sleep(0.25)
            return state(g)

        check("closed at first", not state(g)["open"])
        press("f1")
        time.sleep(1.0)
        s = state(g)
        check("F1 opens the hub", s["open"] and s.get("page") == "hub", s)
        clock = lambda: g.u32(0x4CD104)  # noqa: E731 - CTimer's milliseconds: still while the game is paused
        if not boot:
            a = clock()
            time.sleep(0.5)
            check("the game is paused", clock() == a and g.peek(0x4CD2AC, 1)[0] == 1, (a, clock()))
        shot(g, "01_hub")
        time.sleep(2.0)
        shot(g, "02_hub_later")
        press("down")
        press("down")
        s = press("return")
        check("Enter opens Settings", s.get("page") == "settings" and s.get("rows", "0") != "0", s)
        time.sleep(0.6)
        shot(g, "03_settings")
        first = s.get("tab")
        check("Down moves the row", press("down").get("row") == "1")
        check("Up moves it back", press("up").get("row") == "0")
        seen = [first]
        for k in range(12):
            s = press("e")
            if s.get("tab") == first:
                break
            seen.append(s.get("tab"))
            shot(g, "tab_%02d_%s" % (k + 2, re.sub(r"\W+", "_", s.get("tab", "?"))))
        check("E goes through the tabs and around", s.get("tab") == first and len(seen) > 3, seen)

        # a setting changed with Right, then put back with Left
        changed = None
        for tab in seen:
            g.cmd("gmenu settings:" + tab)
            time.sleep(0.4)
            for _ in range(int(state(g).get("rows", "0"))):
                before = state(g)
                after = press("right")
                if after.get("value") != before.get("value"):
                    changed = (before["key"], before["value"], after["value"], g.cmd("setting " + before["key"]).split()[-1])
                    back = press("left")
                    check("Left puts it back", back.get("value") == before.get("value"), (changed, back.get("value")))
                    break
                press("down")
            if changed:
                break
        check("Right changes the setting itself", changed and changed[2] == changed[3], changed)

        s = press("escape")
        check("Escape goes back to the hub", s["open"] and s.get("page") == "hub", s)
        for page in ("mods", "map", "brief", "stats", "game", "trainer", "quit"):
            g.cmd("gmenu " + page)
            time.sleep(0.7)
            check("page " + page, state(g).get("page") == page)
            shot(g, "30_" + page)
        press("escape")
        check("Escape closes it", not press("escape")["open"])
        shot(g, "40_closed")
        check("the game still runs", g.alive() and not state(g)["open"])
        if not boot:
            a = clock()
            time.sleep(0.5)
            check("and goes on", clock() > a + 200 and g.peek(0x4CD2AC, 1)[0] == 0, (a, clock()))
            press("f1")
            check("F1 opens and closes it", state(g)["open"] and not press("f1")["open"])
            press("escape")
            time.sleep(1.5)
            check("the game's own pause menu is as before", "open=1" in g.cmd("menustate") and not press("f1")["open"])
            press("escape")
        g.quit()
        with open(g.log_path, errors="replace") as f:
            bad = [line.strip() for line in f if re.search(r"\[gmenu\]|\[rhi\].*\b(error|corruption)\b|VUID", line, re.I)
                   and not re.search(r"validation (layer|on|enabled)", line, re.I)]
        check("no renderer or menu errors in the log", not bad, bad[:3])
    except Exception as e:  # noqa: BLE001 - one renderer's failure must not hide the others
        check("run", False, repr(e))
        if g and g.alive():
            try:
                g.quit()
            except Exception:  # noqa: BLE001
                pass
    results[backend] = checks


def loudness(path, start, end):
    """The output's RMS between two byte positions of the wave dump (PS2X_AUDIO_DUMP)."""
    with open(path, "rb") as f:
        f.seek(start // 4 * 4)
        x = array.array("h", f.read((end - start) // 4 * 4))
    return math.sqrt(sum(v * v for v in x) / max(1, len(x)))


def run_pause(out, port, results):
    checks = []
    folder = os.path.join(out, "pause")
    os.makedirs(folder, exist_ok=True)
    wav = os.path.abspath(os.path.join(folder, "sound.wav"))

    def check(name, ok, detail=""):
        checks.append((name, bool(ok), str(detail)))

    g = None
    try:
        g = rig.Game.start(save=rig.default_save(), name="gmenu_pause", port=port,
                           env={"VCS_NEW_PAUSE_MENU": "1", "VCS_PERF_OVERLAY": "0", "PS2X_AUDIO_DUMP": wav})
        g.wait_ingame()
        clock = lambda: g.u32(0x4CD104)  # noqa: E731
        own = lambda: "open=1" in g.cmd("menustate")  # noqa: E731 - the game's own pause menu

        def tap(key, wait=0.8, hold=0.2):
            g.cmd("key %s down" % key)
            time.sleep(hold)
            g.cmd("key %s up" % key)
            time.sleep(wait)

        def pad(button, wait=0.8):
            g.cmd("gamepad %s 1" % button)
            time.sleep(0.2)
            g.cmd("gamepad %s 0" % button)
            time.sleep(wait)

        def listen(seconds):
            a = os.path.getsize(wav)
            time.sleep(seconds)
            return loudness(wav, a, os.path.getsize(wav))

        playing = listen(2.0)
        tap("escape", hold=0.6)  # still held when the menu is up: it opens, and does not go back
        s = state(g)
        check("Escape opens the menu", s["open"] and s.get("page") == "hub" and not own(), s)
        a = clock()
        silent = listen(2.0)
        check("the game stands still", clock() == a)
        check("the sound stands still", playing > 20 and silent == 0, (playing, silent))
        g.cmd("screenshot " + os.path.abspath(os.path.join(folder, "1_escape.png")))
        tap("escape")
        a = clock()
        check("Escape closes it", not state(g)["open"] and not own())
        after = listen(2.0)
        check("game and sound go on", clock() > a + 1000 and after > 20, after)

        g.cmd("gamepad on")
        pad("start")
        check("Start opens it", state(g)["open"] and not own())
        g.cmd("gmenu close")
        time.sleep(0.6)
        g.cmd("gamepad off")

        old = g.cmd("setting keys.start").split()[-1]
        g.cmd("setting keys.start 80")  # P
        time.sleep(0.3)
        tap("p")
        opened = state(g)["open"]
        g.cmd("gmenu settings")
        time.sleep(0.4)
        tap("p")
        check("a key bound to Start opens it, and closes it from any page", opened and not state(g)["open"])
        g.cmd("setting keys.start " + old)
        time.sleep(0.3)

        for page, tab in (("Map", "MAP_PAGE"), ("Game", "LOAD_PAGE")):
            tap("escape")
            if page == "Game":
                g.cmd("press down")
                time.sleep(0.3)
            g.cmd("press return")
            time.sleep(2.5)
            where = g.cmd("menustate")
            check("%s opens the game's own page" % page, own() and tab in where and "tabbar=0" in where and not state(g)["open"], where[:90])
            g.cmd("screenshot " + os.path.abspath(os.path.join(folder, "2_%s.png" % page.lower())))
            for _ in range(4):  # the page, then the tab bar: the menu closes
                if own():
                    tap("escape", 1.2)
            check("and Escape leaves it", not own() and not state(g)["open"])

        g.mission(50)  # Shakedown: its opening cutscene
        t0, shown = time.time(), 0
        while time.time() - t0 < 40 and not shown:
            at = g.u32(0x48F820)
            shown = g.u32(at + 0x1C) if 0x10000 <= at < 0x1FFFF00 else 0
            time.sleep(0.5)
        time.sleep(3)
        tap("escape")
        check("in a cutscene Escape is the game's", shown and not state(g)["open"], shown)
        check("still running", g.alive())
        g.quit()
    except Exception as e:  # noqa: BLE001
        check("run", False, repr(e))
        if g and g.alive():
            try:
                g.quit()
            except Exception:  # noqa: BLE001
                pass
    if os.path.isfile(wav):
        os.remove(wav)
    results["pause"] = checks


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("out", nargs="?", default=os.path.join(ROOT, "build", "gmenu_check"))
    p.add_argument("--backends", default="d3d12,vulkan,d3d11" if os.name == "nt" else "vulkan")
    p.add_argument("--port", type=int, default=47700)
    p.add_argument("--boot", action="store_true")
    a = p.parse_args()
    results, threads = {}, []
    for i, b in enumerate(a.backends.split(",")):
        t = threading.Thread(target=run, args=(b, a.out, a.port + i, a.boot, results))
        t.start()
        threads.append(t)
        time.sleep(1)
    if not a.boot:
        t = threading.Thread(target=run_pause, args=(a.out, a.port + 9, results))
        t.start()
        threads.append(t)
    for t in threads:
        t.join()
    failed = 0
    for b, checks in results.items():
        for name, ok, detail in checks:
            failed += not ok
            print("%s %-7s %s%s" % ("ok  " if ok else "FAIL", b, name, "" if ok else ": " + detail))
    print("[gmenu_check] %d checks, %d failed; pictures in %s" % (sum(map(len, results.values())), failed, a.out))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
