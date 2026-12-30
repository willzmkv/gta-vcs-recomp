#!/usr/bin/env python3
"""Enhancements > Combat > Health of whoever you aim at (game-internals.md 12o), in a hidden game.

A person is made on the line free aim points along, near and far, with full, half and little health: the arrow is theirs, stays
a second after the aim has left them and goes with it. Nobody under the reticle, a car in between, not aiming or the option off: none is drawn.

usage: python tools/aim_health_check.py [OUT]      (under a minute; a picture of each case in OUT, build/aim_health)
"""
import math
import os
import re
import struct
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rig  # noqa: E402
import spots  # noqa: E402
import toolchain as tc  # noqa: E402
from framerate_audit import DELETE_CAR  # noqa: E402
from gore_check import DELETE_CHAR, person  # noqa: E402

TARGET, HEALTH, MOST = 0x820, 0x4E4, 0x828


def main():
    out = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else os.path.join(tc.ROOT, "build", "aim_health"))
    os.makedirs(out, exist_ok=True)
    g = rig.Game.start(save=rig.default_save(), name="aim_health", port=47972, seconds=170, env={
        "VCS_PERF_OVERLAY": "0", "VCS_ASPECT": "169", "PS2X_HIDDEN_WINDOW": "1280x720", "PS2X_CAPTURE_SIZE": "1280x720", "VCS_FPS": "60"})
    failed = []

    def arrow():
        state = g.cmd("aimstate")
        return int(re.search(r"arrowped=0x([0-9a-f]+)", state)[1], 16), int(re.search(r"arrows=(\d+)", state)[1])

    def check(name, ok, seen):
        print("%-4s %s: %s" % ("ok" if ok else "FAIL", name, seen), flush=True)
        g.cmd("screenshot " + os.path.join(out, name.replace(" ", "_") + ".png"))
        if not ok:
            failed.append(name)

    def drawn(want):  # the arrow's person, and whether frames keep drawing it
        who, before = arrow()
        time.sleep(0.3)
        return who == want and (arrow()[1] > before) == bool(want), "0x%x, wanted 0x%x" % (who, want)

    try:
        g.wait_ingame()
        g.prime()
        spots.put(g, "havana")
        g.cmd("campose off")
        g.weather(0)
        g.set_time(12)
        g.invincible()
        g.cmd("trainer toggle police 1")
        g.cmd("setting pad.free_aim 1")
        g.cmd("setting pad.aim_assist 0")  # else it locks on first
        g.cmd("trainer weapon 28")
        g.cmd("gamepad on")
        time.sleep(1.0)
        g.cmd("gamepad rb 1")
        time.sleep(1.2)
        ped, at, _ = g.player()
        dummy, eye = g.peekf(g.u32(ped + TARGET) + 0x30, 3), g.peekf(0x6F4500, 3)  # the shots go along the camera's line
        way = math.atan2(dummy[1] - eye[1], dummy[0] - eye[0])
        ahead = (at[0] - eye[0]) * math.cos(way) + (at[1] - eye[1]) * math.sin(way)
        at = eye[0] + ahead * math.cos(way), eye[1] + ahead * math.sin(way)
        for case, distance, health in (("full", 5, 1.0), ("half", 5, 0.5), ("little", 5, 0.1), ("far", 18, 0.8)):
            handle, who = person(g, at[0] + distance * math.cos(way), at[1] + distance * math.sin(way))
            most = g.peekf(who + MOST, 1)[0]
            g.cmd("poke 0x%x %s" % (who + HEALTH, struct.pack("<f", most * health).hex()))
            time.sleep(0.5)
            ok, seen = drawn(who)
            check(case, ok, "%s, health %.0f of %.0f" % (seen, g.peekf(who + HEALTH, 1)[0], most))
            if case == "full":
                g.cmd("setting enhance.aim_health 0")
                time.sleep(0.2)
                check("switched off", *drawn(0))
                g.cmd("setting enhance.aim_health 1")
                time.sleep(0.2)
            if case == "far":
                S = rig.Scm
                car, _ = g.scm_outputs(S.op(S.REQUEST_MODEL, S.i(211)) + S.op(S.LOAD_ALL_MODELS_NOW) + S.op(
                    S.CREATE_CAR, S.i(211), S.f(at[0] + 9 * math.cos(way)), S.f(at[1] + 9 * math.sin(way)), S.f(-100.0), S.LOCAL0), 1)
                g.cmd("poke 0x%x %s" % (who + HEALTH, struct.pack("<f", most).hex()))
                time.sleep(1.6)
                check("behind a car", *drawn(0))
                g.scm(S.op(DELETE_CAR, S.i(car[0])))
                time.sleep(0.4)
                g.cmd("gamepad rb 0")
                time.sleep(0.5)
                check("not aiming", *drawn(0))
                g.cmd("gamepad rb 1")
                time.sleep(1.0)
                g.cmd("gamepad rx 1")
                time.sleep(0.4)
                kept = arrow()[0]
                time.sleep(0.9)
                g.cmd("gamepad rx 0")
                time.sleep(0.6)
                check("aim gone", arrow()[0] != who, "0x%x after 0.4 s, 0x%x after 1.9 s" % (kept, arrow()[0]))
            g.scm(rig.Scm.op(DELETE_CHAR, rig.Scm.i(handle)))
            time.sleep(0.1)
    finally:
        g.quit()
    print("[aim_health] %d failed; %s" % (len(failed), out))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
