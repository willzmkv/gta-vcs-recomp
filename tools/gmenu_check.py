#!/usr/bin/env python3
"""The global menu's check (src/menu, src/ui/global_menu.cpp): opened over the running game on each renderer, walked with
the keyboard and the mouse, settings changed through it.

    python tools/gmenu_check.py [OUT] [--backends d3d12,vulkan,d3d11] [--port 47700] [--boot] [--only map]

Hidden runs from the rig's card, side by side, one per renderer. Each checks what "gmenu state" answers after every
press and that a setting changed in the menu is the setting changed ("setting KEY"); hidden runs never write vcs.ini.
Pictures of every page go to OUT/<renderer>/ - two of the first page, seconds apart: contents the GPU loses after a frame
show in the second one only. One more run ("pause", skipped with --boot) checks the menu in the pause menu's place: Escape,
Start and a key bound to Start, silence while it is open, a cutscene left alone; and one ("pages") the keys bound and
cleared, a page reset, the trainer's rows and a script mod's settings; a third ("saves"), on a copy of the card, saves, replaces, deletes and
loads a game, starts a new one and quits; a fourth ("records") reads Brief and Stats against the game's memory and its own pages; a fifth ("map") the map, its
destination and its legend; a sixth ("texts") the languages: every text the menu shows translated, and none too long for its place.
--boot: over the loading screens, without waiting for the card's game. Default OUT:
build/gmenu_check. Exit code 0 = pass.
"""
import argparse
import array
import math
import os
import re
import struct
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
os.environ.setdefault("VCS_GAME_SLOTS", "4")
import rig  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PED_VEHICLE = 0x480  # trainer_check.py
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
                   and not re.search(r"validation (layer|on|enabled)|the game's text is in", line, re.I)]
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

        tap("escape")
        g.cmd("press return")
        time.sleep(2)
        check("Map is its first page, the game's own menu shut", state(g).get("page") == "map" and not own(), state(g))
        g.cmd("gmenu close")
        time.sleep(1)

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


def run_pages(out, port, results):
    checks = []
    folder = os.path.join(out, "pages")
    mod = os.path.join(folder, "modloader", "Menu test")
    os.makedirs(os.path.join(mod, "scripts"), exist_ok=True)
    with open(os.path.join(mod, "mod.ini"), "w") as f:
        f.write("[settings]\nlights.default = 1\nlights.type = toggle\nlights.label = Lights\nlights.help = Test.\n"
                "amount.default = 5\namount.type = number\namount.min = 0\namount.max = 10\namount.step = 1\namount.label = Amount\n"
                "hotkey.default = F7\nhotkey.type = key\nhotkey.label = Hotkey\n")
    with open(os.path.join(mod, "scripts", "main.lua"), "w") as f:
        f.write("-- nothing: the menu's check\n")
    ini = os.path.join(mod, "settings.ini")
    if os.path.isfile(ini):
        os.remove(ini)

    def check(name, ok, detail=""):
        checks.append((name, bool(ok), str(detail)))

    g = None
    try:
        g = rig.Game.start(save=rig.default_save(), name="gmenu_pages", port=port,
                           env={"VCS_MENU_LANG": "en", "VCS_NEW_PAUSE_MENU": "1", "VCS_PERF_OVERLAY": "0", "VCS_TEST_MODS": "1",
                                "PS2X_HIDDEN_WINDOW": "1280x720", "PS2X_CAPTURE_SIZE": "1280x720",
                                "VCS_MODLOADER_DIR": os.path.abspath(os.path.dirname(mod))})
        g.wait_ingame()
        value = lambda key: int(g.cmd("setting " + key).split()[-1])  # noqa: E731

        def press(key, wait=0.3):
            g.cmd("press " + key)
            time.sleep(wait)
            return state(g)

        def shot(name):
            time.sleep(0.4)
            g.cmd("screenshot " + os.path.abspath(os.path.join(folder, name + ".png")))

        def go(page):
            g.cmd("gmenu " + page)
            time.sleep(0.5)

        def row(field, text):  # Down until the row's `field` is `text`
            s = state(g)
            for _ in range(int(s.get("rows", "0"))):
                if s.get(field) == text:
                    return True
                s = press("down", 0.12)
            return s.get(field) == text

        # keys: two in a row, taken from another control, cleared, refused
        s = press("f2")
        check("F2 opens the settings", s["open"] and s.get("page") == "settings", s)
        go("settings:Keyboard")
        tab = state(g).get("tab")
        check("the keys' page", tab == "Keyboard", tab)
        check("a control's row", row("key", "keys.move_up"))
        press("return")
        shot("1_capture")
        s = press("p", 0.5)
        check("Enter, then P binds P", value("keys.move_up") == 80 and s["open"], (value("keys.move_up"), s))
        press("right")
        press("return")
        press("o", 0.5)
        check("Right: the second key", value("keys.move_up2") == 79 and value("keys.move_up") == 80)
        shot("2_two_keys")
        press("return")
        s = press("escape", 0.5)
        check("Escape cancels, the menu stays", s.get("page") == "settings" and value("keys.move_up2") == 79, s)
        press("backspace")
        check("Backspace clears it", value("keys.move_up2") == 0)
        row("key", "keys.move_down")
        press("return")
        press("p", 0.5)
        check("a key another control had moves here", value("keys.move_down") == 80 and value("keys.move_up") == 0)
        menu = value("controls.menu_key")
        press("return")
        s = press("f2", 0.5)
        check("the settings key is refused, and stays quiet", value("keys.move_down") == 80 and s["open"] and value("controls.menu_key") == menu, s)
        shot("3_refused")
        press("r")
        check("R asks first", value("keys.move_down") == 80)
        shot("4_reset")
        press("r", 0.6)
        check("R again resets the page", value("keys.move_down") == 83 and value("keys.move_up") == 87,
              (value("keys.move_down"), value("keys.move_up")))
        go("settings:Keyboard")
        w, h = 1280, 720
        unit = min(w / 1920, h / 1080)
        g.cmd("gmenu mouse %d %d" % ((w - 1920 * unit) / 2 + 644 * unit, (h - 1080 * unit) / 2 + 543 * unit))  # Move forward, below the presets
        time.sleep(0.3)
        press("mouseleft", 0.6)
        check("the click that starts it is not the key", value("keys.move_up") == 87)
        s = press("mouse4", 0.6)
        bound = value("keys.move_up")
        check("a mouse button bound", bound not in (0, 87) and s["open"], bound)
        s = press("mouseright", 0.5)
        check("the right button clears, and stays on the page", value("keys.move_up") == 0 and s.get("page") == "settings", s)
        g.cmd("gmenu mouse 5 5")
        time.sleep(0.2)
        s = press("mouseright", 0.5)
        check("elsewhere it goes back", s.get("page") == "hub", s)
        g.cmd("setting keys.move_up 87")
        s = press("f2")
        check("F2 closes it", not s["open"], s)
        time.sleep(0.5)

        # the trainer
        s = press("f5")
        check("F5 opens the trainer", s.get("page") == "trainer" and s.get("rows") == "7", s)
        shot("5_trainer")
        s = press("return")
        check("Enter opens Player", s.get("tab") == "PLAYER" and s.get("label") == "God mode", s)
        s = press("return")
        check("God mode on", s.get("kind") == "1", s)
        shot("6_player")
        press("escape")
        press("down")
        press("down")
        press("return")
        s = press("return", 0.6)
        check("the vehicles' list", s.get("tab") == "SPAWN VEHICLE" and int(s.get("rows", "0")) > 80, s)
        shot("7_vehicles")
        s = press("escape")
        check("Escape: the page before, on its row", s.get("tab") == "VEHICLES" and s.get("row") == "0", s)
        s = press("escape")
        check("and the first, on its row", s.get("tab") == "" and s.get("label") == "Vehicles", s)
        press("return")
        press("return", 0.6)
        press("down")
        s = press("return", 1.0)
        check("a vehicle chosen: the menu closes", not s["open"], s)
        t0 = time.time()
        while time.time() - t0 < 12 and not g.u32(g.u32(0x4E4910) + PED_VEHICLE):
            time.sleep(0.5)
        check("and the player sits in it", g.u32(g.u32(0x4E4910) + PED_VEHICLE) != 0)

        # the mods: the switch and its priority, a script mod's settings
        go("mods")
        s = state(g)
        key = s.get("key", "")
        while key and not key.startswith("mods.") or key == "mods.enabled":
            before, s = s, press("down", 0.12)
            key = s.get("key", "")
            if s.get("row") == "0":
                break
        shot("8_mods")
        check("the mod's row", int(s.get("rows", "0")) > 0, s)
        s = press("e", 0.5)
        check("the mods' settings", s.get("rows") == "3" and s.get("label") == "Lights", s)
        s = press("return")
        check("Enter switches", s.get("kind") == "2", s)
        press("down")
        s = press("right")
        check("Right steps", s.get("value") == "6", s)
        press("down")
        press("return")
        s = press("f8", 0.5)
        check("a key bound", s.get("value") == "F8" and s["open"], s)
        shot("9_mod_settings")
        text = open(ini).read() if os.path.isfile(ini) else ""
        check("the mod's file has them", all(re.search(p, text) for p in (r"lights\s*=\s*0", r"amount\s*=\s*6", r"hotkey\s*=\s*F8")), text)
        press("escape")
        check("still running", g.alive() and not press("escape")["open"])
        g.quit()
    except Exception as e:  # noqa: BLE001
        check("run", False, repr(e))
        if g and g.alive():
            try:
                g.quit()
            except Exception:  # noqa: BLE001
                pass
    results["pages"] = checks


def run_saves(out, port, results):
    checks = []
    folder = os.path.join(out, "saves")
    os.makedirs(folder, exist_ok=True)
    data = os.path.join(folder, "data")
    card = os.path.join(data, "mc0", "BASLUS-21590GTA40001")

    def check(name, ok, detail=""):
        checks.append((name, bool(ok), str(detail)))

    g = None
    try:
        g = rig.Game.start(save=rig.default_save(), name="gmenu_saves", port=port, data_dir=data,
                           env={"VCS_NEW_PAUSE_MENU": "1", "VCS_PERF_OVERLAY": "0", "VCS_MENU_LANG": "en",
                                "PS2X_HIDDEN_WINDOW": "1280x720", "PS2X_CAPTURE_SIZE": "1280x720"})
        g.wait_ingame()
        home = g.player()[1]
        files = lambda slot: [f for f in os.listdir(card) if f.startswith("%d " % slot)]  # noqa: E731

        def press(key, wait=0.35):
            g.cmd("press " + key)
            time.sleep(wait)
            return state(g)

        def shot(name):
            time.sleep(0.4)
            g.cmd("screenshot " + os.path.abspath(os.path.join(folder, name + ".png")))

        def row(n):
            s = state(g)
            for _ in range(12):
                if s.get("row") == str(n):
                    break
                s = press("down", 0.15)
            return s

        def errand(timeout=40):  # until the page moves on from "Saving...", or the menu closes
            t0 = time.time()
            while time.time() - t0 < timeout:
                s = state(g)
                if not s["open"] or not s.get("label", "").endswith("..."):
                    return s
                time.sleep(0.2)
            return state(g)

        def near(a, b):
            return abs(a[0] - b[0]) < 30 and abs(a[1] - b[1]) < 30 and abs(a[2] - b[2]) < 6

        # saving, far from the safehouse, in a free slot
        g.teleport(575.0, 175.0, -100.0)
        time.sleep(4)
        there = g.player()[1]
        g.cmd("gmenu game")
        time.sleep(0.6)
        s = state(g)
        check("the Game page", s.get("rows") == "4" and s.get("label") == "Save game", s)
        shot("1_game")
        s = press("return")
        check("the eight slots", s.get("tab") == "SAVE GAME" and s.get("rows") == "8", s)
        shot("2_slots")
        row(1)
        g.cmd("press return")
        time.sleep(0.5)
        shot("3_saving")
        s = errand()
        made = files(2)
        check("saved in slot 2", s.get("label") == "OK" and len(made) == 1 and os.path.getsize(os.path.join(card, made[0])) == 98304, (s, made))
        shot("4_saved")
        check("the game's own menu is closed", "open=1" not in g.cmd("menustate"))
        press("return")
        press("escape")
        press("escape", 6)
        at = g.player()[1]
        check("the player is where they saved, on the ground", not state(g)["open"] and near(at, there), (at, there))

        # over it: asked first, Cancel first
        first = os.stat(os.path.join(card, made[0])).st_mtime_ns if made else 0
        g.cmd("gmenu game")
        time.sleep(0.6)
        press("return")
        row(1)
        s = press("return")
        check("a used slot asks", s.get("label") == "Cancel" and s.get("rows") == "2", s)
        shot("5_confirm")
        s = press("return")
        check("Cancel goes back to the slot", s.get("rows") == "8" and s.get("row") == "1" and
              os.stat(os.path.join(card, made[0])).st_mtime_ns == first, s)
        press("return")
        press("down")
        press("return")
        s = errand()
        check("replaced", s.get("label") == "OK" and len(files(2)) == 1 and
              os.stat(os.path.join(card, files(2)[0])).st_mtime_ns != first, s)
        press("return")

        # deleted
        row(2)
        press("return")
        row(1)
        press("return")
        press("down")
        press("return")
        s = errand()
        check("deleted", s.get("label") == "OK" and not files(2) and len(files(1)) == 1, (s, files(1)))
        press("return")

        # loaded, from elsewhere
        press("escape")
        press("escape", 1)
        g.teleport(575.0, 175.0, -100.0)
        time.sleep(3)
        g.cmd("gmenu game")
        time.sleep(0.6)
        row(1)
        s = press("return")
        check("the load list starts on a saved game", s.get("row") == "0", s)
        press("return")
        press("down")
        press("return")
        s = errand()
        check("a load closes the menu", not s["open"], s)
        g.wait_ingame(timeout=60, settle=2.0)
        at = g.player()[1]
        check("the game is loaded", near(at, home), (at, home))

        # not in a vehicle
        g.cmd("trainer spawn 171")
        t0 = time.time()
        while time.time() - t0 < 12 and not g.u32(g.u32(0x4E4910) + PED_VEHICLE):
            time.sleep(0.5)
        time.sleep(1)
        g.cmd("gmenu game")
        time.sleep(0.6)
        s = press("return")
        check("no saving in a vehicle", s.get("rows") == "4", s)

        # a new game
        row(3)
        press("return")
        press("down")
        press("return")
        s = errand()
        check("a new game closes the menu", not s["open"], s)
        time.sleep(12)
        at = g.player()[1]
        check("and starts", g.alive() and not near(at, home) or "cutscene" in g.cmd("gameinfo"), at)
        shot("6_new_game")

        g.cmd("gmenu quit")
        time.sleep(0.8)
        shot("7_quit")
        s = state(g)
        press("down")
        try:
            press("return")
        except Exception:  # noqa: BLE001 - it quits
            pass
        t0 = time.time()
        while time.time() - t0 < 15 and g.alive():
            time.sleep(0.5)
        check("Quit quits", s.get("rows") == "2" and not g.alive(), s)
    except Exception as e:  # noqa: BLE001
        check("run", False, repr(e))
    finally:
        if g and g.alive():
            try:
                g.quit()
            except Exception:  # noqa: BLE001
                pass
    results["saves"] = checks


def run_records(out, port, results):
    checks = []
    folder = os.path.join(out, "records")
    os.makedirs(folder, exist_ok=True)

    def check(name, ok, detail=""):
        checks.append((name, bool(ok), str(detail)))

    g = None
    try:
        g = rig.Game.start(save=rig.default_save(), name="gmenu_records", port=port,
                           env={"VCS_NEW_PAUSE_MENU": "0",  # Escape: the game's own
                                "VCS_PERF_OVERLAY": "0", "VCS_MENU_LANG": "en", "VCS_PROMPTS": "4",
                                "PS2X_HIDDEN_WINDOW": "1280x720", "PS2X_CAPTURE_SIZE": "1280x720"})
        g.wait_ingame()

        def shot(name):
            time.sleep(0.4)
            g.cmd("screenshot " + os.path.abspath(os.path.join(folder, name + ".png")))

        def page(name):
            g.cmd("gmenu " + name)
            time.sleep(0.8)
            text = g.cmd("gmenu rows").removeprefix("ok").strip(" \n")
            return [tuple(r.split("\t")) for r in text.split(" | ")] if text else []

        def words(a):  # the game's UTF-16 at a
            raw = g.peek(a, 512).decode("utf-16-le", "replace")
            return raw.split("\0")[0]

        def poke(a, *values):
            g.cmd("poke 0x%x %s" % (a, struct.pack("<%dI" % len(values), *values).hex()))

        messages = 0x72CB70
        poke(messages, 0)
        rows = page("brief")
        check("no messages", rows == [] and state(g).get("page") == "brief", (rows, state(g)))
        shot("1_brief_empty")
        g.cmd("gmenu close")
        time.sleep(0.5)

        # a message of each sort from the game's own texts
        table = g.u32(0x48A2A0)
        entries, count = g.u32(table), g.u32(table + 4)
        raw = b"".join(g.peek(entries + i, min(4096, count * 12 - i)) for i in range(0, count * 12, 4096))
        found, longest = {}, (0, 0)
        for i in range(0, count, 3 if count > 6000 else 1):
            a = struct.unpack_from("<I", raw, i * 12)[0]
            t = words(a)
            n = len(re.sub("~.~", "", t))
            if "~1~" in t and "~k~" not in t and n < 100:
                found.setdefault("number", (a, t))
            if "~k~" in t and "~1~" not in t and n < 150:
                found.setdefault("control", (a, t))
            if "~a~" in t:
                found.setdefault("string", (a, t))
            if longest[0] < n < 230 and "~k~" not in t:
                longest = (n, a, t)
            if len(found) == 3 and i > 900:
                break
        none = 0xFFFFFFFF
        put = [(longest[1],) + (none,) * 6 + (0,), (found["number"][0], 4321) + (none,) * 5 + (0,),
               (found["control"][0],) + (none,) * 6 + (0,)]
        if "string" in found:
            put.append((found["string"][0],) + (none,) * 6 + (longest[1],))
        for i, m in enumerate(put):
            poke(messages + 32 * i, *m)
        poke(messages + 32 * len(put), 0)
        rows = page("brief")
        plain = re.sub("~n~", " ", longest[2])
        plain = re.sub("~.~", "", plain).strip()
        rows = rows[::-1]  # (the page has the oldest first)
        check("every message, whole, the newest last", len(rows) == len(put) and rows[0][0] == plain, (rows, plain))
        check("a number in a message", len(rows) > 1 and "4321" in rows[1][0] and "~" not in rows[1][0], (rows[1:2], found["number"][1]))
        check("a control's name in a message", len(rows) > 2 and re.search(r"\[\w[^\]]*\]", rows[2][0]) and "~" not in rows[2][0],
              (rows[2:3], found["control"][1]))
        if "string" in found:
            check("a text in a message", len(rows) > 3 and plain[:20] in rows[3][0], (rows[3:4], found["string"][1]))
        shot("2_brief")
        # a spoken line of a mission's phone call has its speaker; one kind at a time
        said = next((struct.unpack_from("<I", raw, i * 12)[0] for i in range(count) if raw[i * 12 + 4:i * 12 + 12].rstrip(b"\0") == b"LAC1_02"), 0)
        poke(messages, said or put[0][0], *(none,) * 6, 0)
        poke(messages + 32, 0)
        rows = page("brief")
        check("who says it", not said or rows[0][1] == "dialogue:Vic Vance", (rows, said))
        g.cmd("press down")
        time.sleep(0.5)
        check("the dialogue alone", state(g).get("filter") == "1", state(g))
        g.cmd("press e")
        time.sleep(0.8)
        check("E goes on to the progress", state(g).get("page") == "stats", state(g))

        rows = page("stats")
        shot("3_stats")
        first = len(rows)
        g.cmd("gmenu close")
        time.sleep(0.5)
        # two of the best times and one race: lines the game shows once there is something in them
        old = g.u32(0x4CD288)
        poke(0x4CD288, 83)
        poke(0x741A70, 65)
        poke(0x741AA0, 130)
        rows = page("stats")
        values = [v for _, v in rows]
        check("a time and a race show up", len(rows) > first + 2 and any("1:23" in v for v in values) and any("1:05" in v for v in values)
              and any("2:10" in v for v in values), (first, len(rows), values[-20:]))
        total = g.peekf(0x4CD190, 1)[0]
        percent = g.peekf(0x4CD18C, 1)[0] * 100 / total
        shown = float(rows[0][1].rstrip("%"))
        check("the percentage", abs(shown - percent) < 0.06, (shown, percent))
        check("the missions passed and the days", rows[1][1] == str(g.u32(0x4CD1B8)) and rows[4][1] == str(g.u32(0x4CD354)), rows[:6])
        check("no empty or unread line", all(n.strip() and "~" not in n + v for n, v in rows), [r for r in rows if not r[0].strip()])
        for _ in range(12):  # (round to the end)
            g.cmd("press up")
            time.sleep(0.12)
        shot("4_stats_more")
        g.cmd("gmenu close")
        time.sleep(0.6)
        clock = g.u32(0x4CD104)
        time.sleep(1)
        check("the game goes on", g.u32(0x4CD104) > clock)

        # the game's own page: as many lines (the best stunt's name and value are one of ours), and it still works
        g.cmd("press escape")
        time.sleep(2)
        for _ in range(3):
            g.cmd("press right")
            time.sleep(1)
        now = g.cmd("menustate")
        lines = 0
        pages = g.u32(0x729484)
        stats = g.u32(pages + 4 * 3)
        for item in struct.unpack("<8I", g.peek(g.u32(stats + 0x2C), 32)):
            if 0x100000 < item < 0x2000000 and g.peek(g.u32(item), 19) == b"Stats_Scroll_Titles":
                lines = g.u32(item + 0xF4)
        check("as many lines as the game's page", "page=STATS_PAGE" in now and
              lines == len(rows) + 1, (now, lines, len(rows)))
        g.cmd("press return")
        time.sleep(6)
        shot("5_original_stats")
        poke(0x4CD288, old)
        check("still running", g.alive())
    except Exception as e:  # noqa: BLE001
        check("run", False, repr(e))
    finally:
        if g and g.alive():
            g.quit()
    results["records"] = checks


def run_map(out, port, results):
    """The map: what it shows against the game's memory, the destination set and removed, dragged, zoomed; the collectables
    and the empires (put into the game's lists here: a new game has none)."""
    checks = []
    folder = os.path.join(out, "map")
    os.makedirs(folder, exist_ok=True)

    def check(name, ok, detail=""):
        checks.append((name, bool(ok), str(detail)))

    g = None
    try:
        g = rig.Game.start(save=rig.default_save(), name="gmenu_map", port=port,
                           env={"VCS_NEW_PAUSE_MENU": "1", "VCS_PERF_OVERLAY": "0", "VCS_MENU_LANG": "en", "VCS_PROMPTS": "4",
                                "PS2X_HIDDEN_WINDOW": "1920x1080", "PS2X_CAPTURE_SIZE": "1920x1080"})
        g.wait_ingame()
        radar, options = g.u32(0x48F548), g.u32(0x48F3D0)

        def shot(name):
            g.cmd("screenshot " + os.path.abspath(os.path.join(folder, name + ".png")))

        def do(line, wait=0.8):
            g.cmd(line)
            time.sleep(wait)
            s = state(g)
            for k in ("x", "y", "zoom"):
                s[k] = float(s.get(k, "nan"))
            return s

        def marks():  # the game's own list: in use, not hidden, on the map; no properties; contacts only off missions
            out = []
            for i in range(75):
                m = g.peek(radar + 0x280 + i * 0x30, 0x30)
                kind, flags, sprite = struct.unpack_from("<I", m, 4)[0], struct.unpack_from("<I", m, 0x20)[0], m[0x29]
                if flags & 5 == 4 and flags >> 5 & 7 in (2, 3) and 4 <= kind <= 5 and sprite != 7:
                    out.append((sprite, *(round(v) for v in struct.unpack_from("<2f", m, 0x10))))
            return sorted(out)

        def shown():
            text = g.cmd("gmenu rows").removeprefix("ok").strip(" \n")
            rows = [r.split("\t")[1].split() for r in text.split(" | ")] if text else []
            return sorted((int(r[0]), round(float(r[1])), round(float(r[2]))) for r in rows)

        def target():  # as the game keeps it, None without one
            return tuple(g.peekf(options + 0x44, 2)) if g.u32(options + 0x1C) else None

        s = do("gmenu map", 2)
        check("it opens with the game's data", s.get("page") == "map" and s.get("ready") == "1", s)
        door = g.peekf(radar + 0x1AF0, 2)
        at = [float(v) for v in s["player"].split(",")]
        check("in an interior, the player at its door", math.dist(door, at) < 15 and math.dist((s["x"], s["y"]), at) < 2, (door, s))
        check("the game's marks, all of them", shown() == marks() and len(marks()) >= 3, (shown(), marks()))
        shot("1_map")

        s = do("press return")
        check("Enter sets the destination in the middle", target() and math.dist(target(), (s["x"], s["y"])) < 1.5 and
              any(m[0] == 16 for m in marks()), (target(), s, marks()))
        do("press return")
        check("and takes it away", target() is None and not any(m[0] == 16 for m in marks()), (target(), marks()))

        s = do("gmenu mouse 1300 400", 0.3)
        s = do("press mouseleft")
        want = (s["x"] + (1300 - 960) / s["zoom"], s["y"] - (400 - 582) / s["zoom"])
        check("a click sets it where it points", target() and math.dist(target(), want) < 2, (target(), want))
        shot("2_destination")
        before, was = do("gmenu mouse 900 700", 0.3), target()
        g.cmd("key mouseleft down")
        time.sleep(0.2)
        for x in (930, 970, 1000):
            do("gmenu mouse %d %d" % (x, 700 - (x - 900) // 2), 0.1)
        s = do("key mouseleft up", 0.4)
        moved = ((before["x"] - s["x"]) * s["zoom"], (before["y"] - s["y"]) * s["zoom"])
        check("a drag moves the map, not the destination", math.dist(moved, (100, 50)) < 3 and target() == was, (moved, target(), was))

        def under(s, x, y):
            return s["x"] + (x - 960) / s["zoom"], s["y"] - (y - 582) / s["zoom"]
        before = do("gmenu mouse 1200 500", 0.3)
        s = do("press wheelup")
        check("the wheel zooms where it points", s["zoom"] > before["zoom"] * 1.2 and math.dist(under(s, 1200, 500), under(before, 1200, 500)) < 3,
              (before, s))
        s = do("press pagedown 1800", 1.5)
        check("the farthest shows the whole city", s["zoom"] < 0.24 and math.dist((s["x"], s["y"]), (-430, -122)) < 3, s)
        shot("3_far")
        s = do("press r")
        check("R goes to the player", math.dist((s["x"], s["y"]), at) < 5, s)

        places = [(-900.0, -400.0), (-300.0, 200.0), (300.0, 900.0)]
        raw = b"".join(struct.pack("<2f", *p) for p in places) + struct.pack("<2f", 3.4028234663852886e38, 3.4028234663852886e38)
        g.cmd("poke 0x%x %s" % (radar + 0x1090, raw.hex()))
        do("press down")
        s = do("press right")
        check("Right shows the first collectables", s.get("kind") == "0" and s.get("places") == "3" and g.peek(options + 0x6C, 1)[0] == 0, s)
        do("press pagedown 1800", 1.5)
        shot("4_collectables")
        do("press right"), do("press right")
        s = do("press right")
        check("and round to none", s.get("kind") == "-1" and g.peek(options + 0x6C, 1)[0] == 255, s)

        empires = g.u32(0x48F050)
        count, first = g.u32(empires + 12), g.u32(empires + 16)
        g.cmd("poke 0x488060 01000000")
        do("gmenu close"), do("gmenu map", 1.5)
        do("press down")
        s = do("press down")
        if s.get("shown") == "0":
            s = do("press right")
        check("the empires, as many as the game's", s.get("shown") == "1" and int(s.get("empires", "0")) == count and count > 0, (s, count))
        do("press pagedown 1800", 1.5)
        shot("5_empires")
        if count:  # its card, under the pointer
            x, y = g.peekf(first + 0x30, 2)
            s = state(g)
            do("gmenu mouse %d %d" % (960 + (x - float(s["x"])) * float(s["zoom"]), 582 - (y - float(s["y"])) * float(s["zoom"])))
            shot("6_empire")
        s = do("press tab")
        check("Tab hides the legend", s.get("legend") == "0", s)
        s = do("press escape")
        check("Escape goes back", s.get("page") != "map", s)
        do("gmenu close")
        check("the destination stays", target() is not None and any(m[0] == 16 for m in marks()) and g.alive(), (target(), marks()))
    except Exception as e:  # noqa: BLE001
        check("run", False, repr(e))
    finally:
        if g and g.alive():
            g.quit()
    results["map"] = checks


def run_texts(out, port, results):
    """The menu's languages (src/menu/language.h): the one it takes from the game's text, and the table - "gmenu texts"
    writes what lacks a translation and what is wider than its room in any of the six; the literals in the source, here."""
    checks = []
    out = os.path.abspath(os.path.join(out, "texts"))
    os.makedirs(out, exist_ok=True)
    quoted = r'"(?:[^"\\]|\\.)*"'
    with open(os.path.join(ROOT, "src", "menu", "texts.inc"), encoding="utf-8") as f:
        table = set(re.findall(r"^(?:\{\{|SAME\()(%s)" % quoted, f.read(), re.M))
    lacking = []
    for name in ("menu/screen.cpp", "menu/look.cpp", "menu/map_page.cpp", "ui/menu_lists.cpp"):
        with open(os.path.join(ROOT, "src", name), encoding="utf-8") as f:
            for call in re.findall(r'\btr\(((?:[^()"]|%s)*)\)' % quoted, f.read()):
                lacking += ["%s %s" % (name, t) for t in re.findall(quoted, call) if t not in table]
    checks.append(("the source's texts are in the table", not lacking and len(table) > 600, "; ".join(lacking)))
    g = None
    try:
        g = rig.Game.start(save=rig.default_save(), name="gmenu_texts", port=port,
                           env={"VCS_PERF_OVERLAY": "0", "VCS_MENU_LANG": "", "PS2X_HIDDEN_WINDOW": "1920x1080"})
        g.wait_ingame()
        g.cmd("gmenu settings")
        time.sleep(1.0)
        path = os.path.join(out, "texts.txt")
        if os.path.exists(path):
            os.remove(path)
        g.cmd("gmenu texts " + path)
        with open(path, encoding="utf-8") as f:
            lines = f.read().splitlines()
        checks.append(("every text translated, every one in its room", not lines, "%d: %s" % (len(lines), " / ".join(lines[:8]))))
        with open(g.log_path, encoding="utf-8", errors="replace") as f:
            found = re.findall(r'\[gmenu\] the game\'s text is in "(\w+)"', f.read())
        checks.append(("the language of the game's text is known", bool(found), found))
    except Exception as e:
        checks.append(("texts", False, repr(e)))
    finally:
        if g:
            g.quit()
    results["texts"] = checks


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("out", nargs="?", default=os.path.join(ROOT, "build", "gmenu_check"))
    p.add_argument("--backends", default="d3d12,vulkan,d3d11" if os.name == "nt" else "vulkan")
    p.add_argument("--port", type=int, default=47700)
    p.add_argument("--boot", action="store_true")
    p.add_argument("--only", default="", help="only these of pause,pages,saves,records,map,texts")
    a = p.parse_args()
    results, threads = {}, []
    for i, b in enumerate(a.backends.split(",") if not a.only else ()):
        t = threading.Thread(target=run, args=(b, a.out, a.port + i, a.boot, results))
        t.start()
        threads.append(t)
        time.sleep(1)
    if not a.boot:
        for k, part in enumerate((run_pause, run_pages, run_saves, run_records, run_map, run_texts)):
            if a.only and part.__name__[4:] not in a.only.split(","):
                continue
            t = threading.Thread(target=part, args=(a.out, a.port + 9 + k, results))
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
