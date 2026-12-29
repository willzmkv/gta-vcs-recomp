#!/usr/bin/env python3
"""Enhancements > Combat > Dismemberment (src/game/vcs_gore.cpp), in two hidden games at once: on and off.

People are made in the street and each gets one deadly hit through the game's own CPed::InflictDamage ("gore hit").
On: a rifle to each limb, a pistol's killing shot and a katana take a part off that comes to rest on the ground near the
body; a rifle to the head bursts it (the game's headless flag, nothing left lying); a shot in the chest and fists take
nothing; an explosion takes what the dice say; a new person in a removed one's place is whole. Off: no part is ever drawn.

usage: python tools/gore_check.py [OUT]      (about a minute; pictures and gore.json in OUT, build/gore)
"""
import concurrent.futures
import json
import math
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rig  # noqa: E402
import spots  # noqa: E402
import toolchain as tc  # noqa: E402

DELETE_CHAR = 0x003F
PED_POOL, PED_SIZE = 0x487A94, 0xD20
HEADLESS = 0x400000  # ped +0x1C8
# name, weapon, piece hit (0 chest, 2 / 3 arms, 4 / 5 legs, 6 head), parts left lying (None: any)
CASES = [("rifle_head", 28, 6, 0), ("rifle_arm_l", 28, 2, 1), ("rifle_arm_r", 28, 3, 1), ("rifle_leg_l", 28, 4, 1),
         ("rifle_leg_r", 28, 5, 1), ("pistol_arm", 19, 2, 1), ("pistol_chest", 19, 0, 0), ("katana_head", 10, 6, 1),
         ("katana", 10, 0, 1), ("fists", 0, 0, 0), ("explosion", 12, 0, None)]


def look(g, at, dx, dy, dz, path):
    g.cmd("campose %f %f %f %f %f" % (at[0] + dx, at[1] + dy, at[2] + dz, math.degrees(math.atan2(-dy, -dx)),
                                      -math.degrees(math.atan2(dz, math.hypot(dx, dy)))))
    time.sleep(0.4)
    g.cmd("screenshot " + path)


def person(g, x, y):
    S = rig.Scm
    out, _ = g.scm_outputs(S.op(S.REQUEST_MODEL, S.i(55)) + S.op(S.LOAD_ALL_MODELS_NOW) +
                           S.op(S.CREATE_CHAR, S.i(4), S.i(55), S.f(x), S.f(y), S.f(-100.0), S.LOCAL0), 1)
    return out[0], g.u32(g.u32(PED_POOL)) + (out[0] >> 8) * PED_SIZE


def parts(g, ped):
    v = [float(n) for n in g.cmd("gore where %x" % ped).split()[1:]]
    return [v[i:i + 3] for i in range(0, len(v), 3)]


def run(out, on, port):
    failed, seen = [], {}
    name = "on" if on else "off"
    g = rig.Game.start(save=rig.default_save(), name="gore_" + name, port=port, seconds=170, env={
        "VCS_GORE": "1" if on else "0", "VCS_PERF_OVERLAY": "0", "VCS_ASPECT": "169",
        "PS2X_HIDDEN_WINDOW": "1280x720", "PS2X_CAPTURE_SIZE": "1280x720"})
    try:
        g.wait_ingame()
        g.prime()
        spots.put(g, "havana")
        g.weather(0)
        g.set_time(12)
        g.invincible()
        ped, (x, y, z), _ = g.player()
        fx, fy = g.peekf(ped, 16)[4:6]
        made = []
        for i, case in enumerate(CASES):
            row, column = divmod(i, 4)
            ahead, side = 4.0 + 2.6 * row, (column - 1.5) * 2.0
            made.append((case, *person(g, x + fx * ahead + fy * side, y + fy * ahead - fx * side)))
        g.cmd("campose %f %f %f %f -24" % (x - fx, y - fy, z + 2.6, math.degrees(math.atan2(fy, fx))))
        time.sleep(0.5)
        for (_, weapon, piece, _), _, p in made:
            g.cmd("gore hit %x %d %d 0" % (p, weapon, piece))
            time.sleep(0.15)
        g.cmd("screenshot " + os.path.join(out, name + "_falling.png"))
        time.sleep(5.0)
        g.cmd("screenshot " + os.path.join(out, name + "_lying.png"))
        for (case, _, _, want), _, p in made:
            state, body, lying = g.u32(p + 0x8C4), g.peekf(p + 0x30, 3), parts(g, p)
            headless = bool(g.u32(p + 0x1C8) & HEADLESS)
            seen[case] = {"state": state, "headless": headless, "body": body, "parts": lying}
            if state not in (0x39, 0x3A):
                failed.append("%s: %s is not dead (state 0x%x)" % (name, case, state))
            if on and want is not None and len(lying) != want or not on and lying:
                failed.append("%s: %s left %d parts" % (name, case, len(lying)))
            if case in ("rifle_head", "katana_head") and on and not headless:
                failed.append("%s: %s kept the head" % (name, case))
            for at in lying:
                if math.dist(at[:2], body[:2]) > 6.0 or not -1.6 < at[2] - body[2] < 0.3:
                    failed.append("%s: %s's part lies at %s, the body at %s" % (name, case, at, body))
        if on:
            for case in ("rifle_head", "rifle_leg_l", "katana_head", "explosion"):
                look(g, seen[case]["body"], 0.9, 0.9, 1.1, os.path.join(out, "close_%s_body.png" % case))
                for n, at in enumerate(seen[case]["parts"]):
                    look(g, at, 0.6, 0.6, 0.5, os.path.join(out, "close_%s_part%d.png" % (case, n)))
            case, handle, p = made[3]
            S = rig.Scm
            g.scm(S.op(DELETE_CHAR, S.i(handle)))
            pool = g.u32(PED_POOL)  # +0xC: the place given last; the next one is given after it
            g.cmd("poke 0x%x %s" % (pool + 12, ((p - g.u32(pool)) // PED_SIZE - 1).to_bytes(4, "little", signed=True).hex()))
            _, again = person(g, *seen["rifle_leg_l"]["body"][:2])
            time.sleep(0.5)
            g.cmd("gore hit %x 0 0 0" % again)  # fists: dead, and whole
            time.sleep(2.0)
            look(g, g.peekf(again + 0x30, 3), 1.2, 1.2, 1.4, os.path.join(out, "same_place.png"))
            seen["same_place"] = {"same": again == p, "headless": bool(g.u32(again + 0x1C8) & HEADLESS),
                                  "parts": parts(g, again)}
            if again != p:
                failed.append("on: the new person took another place (0x%x, not 0x%x)" % (again, p))
            if seen["same_place"]["parts"] or seen["same_place"]["headless"]:
                failed.append("on: the new person in a removed one's place lost a part")
    finally:
        g.quit()
    return failed, seen


def main():
    out = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else os.path.join(tc.ROOT, "build", "gore"))
    os.makedirs(out, exist_ok=True)
    with concurrent.futures.ThreadPoolExecutor(2) as pool:
        games = [pool.submit(run, out, True, 47968), pool.submit(run, out, False, 47969)]
        results = [f.result() for f in games]
    failed = results[0][0] + results[1][0]
    with open(os.path.join(out, "gore.json"), "w") as f:
        json.dump({"failed": failed, "on": results[0][1], "off": results[1][1]}, f, indent=1)
    for line in failed:
        print("[gore] FAILED " + line)
    print("[gore] %d failed; %s" % (len(failed), out))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
