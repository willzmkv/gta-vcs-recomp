#!/usr/bin/env python3
"""Enhancements > Combat > Executions (src/game/vcs_executions.cpp), in four hidden games at once.

Three play every weapon's execution (the "execute" command), the level going round 1-2-3: it starts, the victim is dead at
the end, Vic is back on his feet with the controls. The fourth uses the gamepad: from behind, target held for two seconds,
attack = level 2; a gun without the target button; seen from the front, or with the option off, the game's own blow. Then a
head cut off, with Dismemberment on (it lies there) and off (only gone), and what breaks one off: the victim deleted, the
option switched off, Vic moved away, a save loaded from the menu in the middle of one.

Needs the San Andreas mod SA Ultra Violence: --mod its folder (else modloader/, as the game looks).
usage: python tools/exec_check.py [OUT] [--mod DIR]      (about two minutes; pictures and exec.json in OUT, build/exec)
"""
import argparse
import concurrent.futures
import json
import math
import os
import struct
import sys
import time

import rig
import spots
import toolchain as tc
from gmenu_check import state as menu
from gore_check import DELETE_CHAR, parts, person

CLOCK, STATE = 0x4CD104, 0x8C4
WEAPONS = [2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 34]


def start(name, port, mod):
    env = {"VCS_PERF_OVERLAY": "0", "VCS_ASPECT": "169", "PS2X_HIDDEN_WINDOW": "1280x720",
           "VCS_NEW_PAUSE_MENU": "1", "VCS_MENU_LANG": "en",
           "PS2X_CAPTURE_SIZE": "1280x720"}
    if mod:
        env["VCS_EXECUTIONS_DIR"] = mod
    g = rig.Game.start(save=rig.default_save(), name="exec_" + name, port=port, seconds=290, env=env)
    g.wait_ingame()
    g.prime()
    spots.put(g, "havana")
    g.cmd("campose off")
    g.weather(0)
    g.set_time(12)
    g.invincible()
    g.cmd("trainer toggle police 1")  # shots bring them: an arrest or a fight in the middle is not what is checked
    g.cmd("setting enhance.dismemberment 1")
    g.cmd("setting enhance.executions 1")  # (not VCS_EXECUTIONS: that one cannot be switched off again)
    return g


def status(g):
    return [int(n) for n in g.cmd("execute").split()[-4:]]  # started, playing, ready, level


def wait(seconds, done):
    end = time.time() + seconds
    while time.time() < end:
        if done():
            return True
        time.sleep(0.03)
    return False


def victim(g, distance=1.2, turned=0.0):
    """Somebody in front of Vic, his back to him (turned: radians from that)."""
    ped, (x, y, _), _ = g.player()
    fx, fy = g.peekf(ped, 16)[4:6]
    handle, v = person(g, x + fx * distance, y + fy * distance)
    h = math.atan2(-fx, fy) + turned
    g.cmd("poke 0x%x %s" % (v + 0x8E0, struct.pack("<ff", h, h).hex()))
    g.cmd("poke 0x%x 01000000" % (v + 0x8F4))  # one of the street's own, not a mission's
    time.sleep(0.4)
    return handle, v


def remove(g, handle):
    g.scm(rig.Scm.op(DELETE_CHAR, rig.Scm.i(handle)))
    time.sleep(0.3)


def weapons(out, mod, port, mine):
    failed, seen = [], {}
    g = start("w%d" % port, port, mod)
    try:
        ped, home, _ = g.player()
        for weapon in mine:
            level = WEAPONS.index(weapon) % 3 + 1
            name = "weapon %d level %d" % (weapon, level)
            g.cmd("trainer weapon %d" % weapon)
            if not wait(5, lambda: g.u32(ped + 0x578 + (g.u32(ped + 0x788) >> 8 & 255) * 0x1C) == weapon):
                failed.append(name + ": not in hand")
                continue
            handle, v = victim(g)
            before, clock = status(g)[0], g.u32(CLOCK)
            g.cmd("execute %x 0 %d" % (v, level))
            if not wait(3, lambda: status(g)[0] == before + 1):
                failed.append(name + ": did not start")
                remove(g, handle)
                continue
            wait(3, lambda: g.u32(CLOCK) - clock > 1300)
            g.cmd("screenshot " + os.path.join(out, "weapon%02d_level%d.png" % (weapon, level)))
            if not wait(25, lambda: not status(g)[1]):
                failed.append(name + ": does not end")
            length = (g.u32(CLOCK) - clock) / 1000.0
            state, his = g.u32(v + STATE), g.u32(ped + STATE)
            at, body = g.peekf(ped + 0x30, 3), g.peekf(v + 0x30, 3)
            if 0.0 in at:  # CPed::UpdatePosition sets the place to 0 and back: read in between
                at = g.peekf(ped + 0x30, 3)
            seen[name] = {"seconds": length, "state": state, "vic": his, "at": at, "body": body}
            if state not in (0x39, 0x3A):
                failed.append("%s: the victim is not dead (0x%x)" % (name, state))
            if his != 1:
                failed.append("%s: Vic is not standing (0x%x)" % (name, his))
            if math.dist(at, home) > 40 or math.dist(at, body) > 3.5:
                failed.append("%s: Vic at %s, the body at %s" % (name, at, body))
            remove(g, handle)
            g.teleport(*home)
            time.sleep(0.3)
        g.cmd("gamepad on")
        a = g.peekf(ped + 0x30, 3)
        g.cmd("gamepad ly -1")
        time.sleep(1.0)
        g.cmd("gamepad off")
        if math.dist(a, g.peekf(ped + 0x30, 3)) < 1.0:
            failed.append("port %d: Vic does not walk afterwards" % port)
    finally:
        g.quit()
    return failed, seen


def by_hand(out, mod, port):
    failed, seen = [], {}
    g = start("pad", port, mod)
    try:
        ped, home, _ = g.player()
        S = rig.Scm

        def attempt(name, want, hold, turned=0.0, aim=True, tries=4, near=1.3):
            handle, v = victim(g, near, turned)
            before = status(g)[0]
            g.cmd("gamepad on")
            g.cmd("gamepad rb %d" % aim)
            clock = g.u32(CLOCK)
            wait(hold + 2, lambda: g.u32(CLOCK) - clock > hold * 1000)
            told = status(g)
            away = math.dist(g.peekf(ped + 0x30, 3), g.peekf(v + 0x30, 3))
            if tries > 1 and (away > 1.8 or g.u32(v + STATE) not in (*range(1, 8), 0xB)):
                g.cmd("gamepad rb 0")  # fled before the blow (the street's own trouble), or the save still moved Vic: again
                g.cmd("gamepad off")
                remove(g, handle)
                g.teleport(*home)
                time.sleep(2.0)
                return attempt(name, want, hold, turned, aim, tries - 1, near)
            g.cmd("gamepad b 1")
            time.sleep(0.25)
            now = status(g)
            g.cmd("gamepad b 0")
            g.cmd("gamepad rb 0")
            seen[name] = {"before the blow": told, "after": now, "distance": math.dist(g.peekf(ped + 0x30, 3), g.peekf(v + 0x30, 3)),
                          "state": g.u32(v + STATE)}
            if (now[0] - before == 1) != bool(want) or want and told[3] != want:
                failed.append("%s: %s" % (name, seen[name]))
            return handle, v

        def tidy(handle):
            wait(15, lambda: not status(g)[1])
            g.cmd("gamepad off")
            remove(g, handle)
            g.teleport(*home)
            time.sleep(0.5)

        g.cmd("trainer weapon 5")
        time.sleep(1.5)
        for name, want, hold, turned in (("quick", 1, 0.4, 0.0), ("two seconds", 2, 2.3, 0.0), ("from the front", 0, 0.6, math.pi)):
            tidy(attempt(name, want, hold, turned)[0])

        g.cmd("trainer weapon 19")
        time.sleep(1.5)
        tidy(attempt("gun", 1, 0.4)[0])
        # Not aiming, the attack is the game's own: the gun fires, the blade cuts.
        slot = g.peek(ped + 0x789, 1)[0]
        rounds = lambda: g.u32(ped + 0x574 + slot * 0x1C + 0x10)
        had = rounds()
        handle, v = attempt("gun, not aiming", 0, 0.4, aim=False, near=0.9)
        time.sleep(0.6)
        if rounds() >= had:
            failed.append("the gun does not fire at somebody near without aiming (%d rounds)" % rounds())
        tidy(handle)
        g.cmd("trainer weapon 7")  # the axe: the knife's own slash goes past somebody who stands still
        time.sleep(1.5)
        handle, v = attempt("blade, not aiming", 0, 0.4, aim=False)
        time.sleep(0.6)
        if g.peekf(v + 0x4E4, 1)[0] >= 100:
            failed.append("the blade does nothing to somebody near without aiming")
        tidy(handle)

        g.cmd("trainer weapon 11")
        time.sleep(1.5)
        for on in (1, 0):
            g.cmd("setting enhance.dismemberment %d" % on)
            handle, v = victim(g)
            g.cmd("execute %x 0 1" % v)
            wait(3, lambda: status(g)[1])
            wait(15, lambda: not status(g)[1])
            time.sleep(1.0)
            got = [bool(g.u32(v + 0x1C8) & 0x400000), len(parts(g, v))]
            seen["head, dismemberment %d" % on] = got
            if got != [True, on]:
                failed.append("the chainsaw's head, dismemberment %d: gone, parts = %s" % (on, got))
            tidy(handle)

        def broken(name, act):
            handle, v = victim(g)
            g.cmd("execute %x 0 1" % v)
            if not wait(3, lambda: status(g)[1]):
                failed.append(name + ": did not start")
                return handle
            time.sleep(0.5)
            act(handle)
            if not wait(2, lambda: not status(g)[1]):
                failed.append(name + ": goes on")
            time.sleep(0.5)
            if g.u32(ped + STATE) != 1:
                failed.append("%s: Vic's state is 0x%x" % (name, g.u32(ped + STATE)))
            return handle

        broken("victim deleted", lambda h: g.scm(S.op(DELETE_CHAR, S.i(h))))
        tidy(broken("moved away", lambda h: g.teleport(home[0], home[1] + 12, home[2])))
        tidy(broken("switched off", lambda h: g.cmd("setting enhance.executions 0")))
        tidy(attempt("option off", 0, 0.4)[0])

        g.cmd("setting enhance.executions 1")
        _, v = victim(g)
        g.cmd("execute %x 0 1" % v)
        wait(3, lambda: status(g)[1])
        g.cmd("gmenu game")
        time.sleep(0.6)
        for key in ("down", "return", "return", "down", "return"):  # Load game, the first save, Yes
            g.cmd("press " + key)
            time.sleep(0.4)
        if not wait(30, lambda: not menu(g)["open"]):
            failed.append("load in the middle: the menu stays: %s" % menu(g))
        g.wait_ingame(timeout=60, settle=2.0)
        now = status(g)
        g.cmd("gamepad on")
        a = g.player()[1]
        g.cmd("gamepad ly -1")
        time.sleep(1.0)
        g.cmd("gamepad off")
        seen["load"] = {"status": now, "from": a, "to": g.player()[1]}
        if now[1] or math.dist(a, g.player()[1]) < 1.0:
            failed.append("load in the middle: %s" % seen["load"])
        g.cmd("screenshot " + os.path.join(out, "end.png"))
    finally:
        g.quit()
    return failed, seen


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("out", nargs="?", default=os.path.join(tc.ROOT, "build", "exec"))
    parser.add_argument("--mod", default="")
    parser.add_argument("--only", choices=("pad", "weapons"))
    args = parser.parse_args()
    out = os.path.abspath(args.out)
    os.makedirs(out, exist_ok=True)
    os.environ.setdefault("VCS_GAME_SLOTS", "4")
    with concurrent.futures.ThreadPoolExecutor(4) as pool:
        games = [] if args.only == "pad" else [pool.submit(weapons, out, args.mod, 47990 + k, WEAPONS[k::3]) for k in range(3)]
        if args.only != "weapons":
            games.append(pool.submit(by_hand, out, args.mod, 47994))
        results = [f.result() for f in games]
    failed, seen = [f for r in results for f in r[0]], {k: v for r in results for k, v in r[1].items()}
    with open(os.path.join(out, "exec.json"), "w") as f:
        json.dump({"failed": failed, "seen": seen}, f, indent=1)
    for line in failed:
        print("[exec] FAILED " + line)
    print("[exec] %d seen, %d failed; %s" % (len(seen), len(failed), out))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
