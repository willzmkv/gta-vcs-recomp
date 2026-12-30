#!/usr/bin/env python3
"""Crouching (src/game/vcs_crouch.cpp, docs/game-internals.md 12m): the button crouches and stands up, a shot keeps Vic down,
sprinting, jumping and getting into a car end it, off = the PS2's. Then, for several weapons side by side, he walks, backs off,
rolls, aims and shoots crouched, and every frame shown is looked at (VCS_CROUCH_LOG): no shrinking, standing up or jumping.

    python tools/crouch_check.py [OUT]

Vic's height is his head bone's over his own place: about 0.7 m standing, 0.1 m crouched. The numbers do not see an ugly
pose: look at the pictures too."""
import concurrent.futures
import csv
import math
import os
import sys
import time

import rig
import spots
import toolchain as tc

DUCKING, STATE, FLAGS, HEAD = 0x2000, 0x8C4, 0x1CC, 5


MOVES = [(0, "30", 0), (19, "30", 0), (19, "60", 1), (21, "30", 1), (28, "30", 0), (28, "60", 1), (10, "30", 0), (34, "30", 0)]  # weapon, fps, free aim


def moves(job):
    """One weapon's walk, roll, aim and shots; the defects found."""
    n, (weapon, fps, free), out = job
    name = "moves_%d_%s" % (weapon, fps)
    table = os.path.join(out, name + ".csv")
    marks, bad = {}, []
    g = rig.Game.start(save=rig.default_save(), name=name, port=47961 + n, seconds=110,
                       env={"VCS_PERF_OVERLAY": "0", "PS2X_HIDDEN_WINDOW": "960x720", "PS2X_CAPTURE_SIZE": "960x720",
                            "VCS_CROUCH_LOG": table, "VCS_FPS": fps})
    try:
        g.wait_ingame()
        g.prime()
        spots.put(g, "havana")
        g.cmd("campose off")
        g.invincible()
        g.cmd("trainer toggle police 1")
        g.cmd("setting pad.free_aim %d" % free)
        g.scm(rig.Scm.op(0x0264, rig.Scm.f(0.0)))  # SET_PED_DENSITY_MULTIPLIER: no passer-by to hit him with a bat
        g.cmd("gamepad on")
        ped = g.u32(0x4E4910)

        def phase(part, seconds, *commands):
            marks[part] = g.u32(0x4CD104)
            for c in commands:
                g.cmd("gamepad " + c)
            time.sleep(seconds)
            g.cmd("screenshot " + os.path.join(out, "%s_%s.png" % (name, part)))

        if weapon:
            g.cmd("trainer weapon %d" % weapon)
        time.sleep(1.2)
        phase("down", 0.12, "ls 1")
        phase("crouched", 0.8, "ls 0")
        if g.u32(ped + 0x6E0) != 0xFFFFFFFF:
            bad.append("the crouch would end by itself")
        phase("walk", 1.0, "ly -1")
        phase("turn", 0.5, "ly 0", "lx 1")
        phase("rest", 0.8, "lx 0")
        if weapon >= 19:
            phase("aim", 0.8, "rb 1")
        if 19 <= weapon <= 31:
            phase("aimwalk", 0.8, "ly -1")
            phase("back", 0.8, "ly 1")
            phase("aimrest", 0.5, "ly 0")
            phase("roll", 0.15, "lx 1")
            phase("rolling", 1.3, "lx 0", "b 1")
            phase("shoot", 0.8)
            phase("lower", 1.0, "b 0", "rb 0")
            phase("shoot2", 0.8, "b 1")
            phase("after", 1.2, "b 0")
        marks["end"] = g.u32(0x4CD104)
    finally:
        g.quit()

    with open(table, newline="") as f:
        rows = [{k: (v if k in ("animations", "gun") else float(v)) for k, v in r.items()} for r in csv.DictReader(f)]
    names = list(marks)

    def part(first, last=None):
        end = marks[names[names.index(last or first) + 1]]
        return [r for r in rows if marks[first] <= r["ms"] < end]

    def way(rs):
        return math.hypot(rs[-1]["x"] - rs[0]["x"], rs[-1]["y"] - rs[0]["y"]) if rs else 0

    def fail(rs, text):
        bad.append("%s at %d ms" % (text, rs["ms"]) if isinstance(rs, dict) else text)

    if weapon == 34:  # no crouched shot: he gets up to aim
        if part("aim")[-1]["ducking"] or part("aim")[-1]["pelvis"] < 0.8:
            bad.append("aims the M60 crouched")
        last = "rest"
    else:
        last = names[-2]
    rs = part("crouched", last)
    settled = [r for r in rs if r["ms"] > marks["crouched"] + 500]
    for test, text in ((lambda r: r["size"] < 0.9, "the body shrinks"), (lambda r: not r["ducking"], "no longer crouched"),
                       (lambda r: r["pelvis"] > 0.9, "stands up")):
        hit = next((r for r in settled if test(r)), None)
        if hit:
            fail(hit, text)
    for test, text in ((lambda r: r["legs"] < 0.15, "one leg goes through the other"), (lambda r: abs(r["back"] - rows[0]["back"]) > 0.02, "the back is squashed"),
                       (lambda r: r["wring"] > 0.6 and not any(q["roll"] and 0 <= r["ms"] - q["ms"] < 250 for q in rs), "the waist is wrung")):
        hit = next((r for r in settled if test(r)), None)
        if hit:
            fail(hit, text)
    for a, b in zip(settled, settled[1:]):  # a kerb is a step of the ground, not of the pose
        if abs(b["pelvis"] - a["pelvis"]) > 0.03 + 4.2 * (b["ms"] - a["ms"]) / 1000 and abs(b["z"] - a["z"]) < 0.02:
            fail(b, "the hips jump %.2f m" % abs(b["pelvis"] - a["pelvis"]))
            break
    if way(part("walk")) < 1.8:
        bad.append("walks only %.1f m in a second" % way(part("walk")))
    if weapon >= 19 and weapon != 34:
        if way(part("roll", "rolling")) < 1.8 or not any(r["roll"] for r in part("roll")):
            bad.append("no roll (%.1f m)" % way(part("roll", "rolling")))
        rolled = [r["rounds"] for r in part("roll", "rolling") if r["roll"]]
        if rolled and rolled[0] != rolled[-1]:
            bad.append("shoots while he rolls")
        for p, last in (("rolling", "shoot"), ("shoot2", "after")):  # crouched, a shotgun fires once a press: the game's
            if part(p)[0]["rounds"] <= part(p, last)[-1]["rounds"]:
                bad.append("no shot (%s)" % p)
        off = max(abs(r["heading_off"]) for r in part("aimwalk") if r["ms"] > marks["aimwalk"] + 200)
        if free and off > 0.35:
            bad.append("aiming, he walks %.2f rad off the camera" % off)
        if weapon in (19, 20) and max(r["reach"] for r in settled if r["state"] in (16, 22)) > 0.97:
            bad.append("the pistol on a straight arm")
        aimed = [r["arm_ahead"] for r in part("aim") if r["ms"] > marks["aim"] + 500 and r["state"] == 22]
        if aimed and min(aimed) < 0.5:
            bad.append("the weapon does not point ahead (%.2f)" % min(aimed))
    print("%-4s %s: %d frames%s" % ("FAIL" if bad else "ok", name, len(rs), "".join("; " + b for b in bad)), flush=True)
    return ["%s: %s" % (name, b) for b in bad]


def aims(job):
    """One weapon's crouched aim: the camera comes down with him, the barrel is level, a shotgun stays up between shots, he reloads."""
    n, weapon, out = job
    name = "aims_%d" % weapon
    table = os.path.join(out, name + ".csv")
    bad = []
    g = rig.Game.start(save=rig.default_save(), name=name, port=47970 + n, seconds=110,
                       env={"VCS_PERF_OVERLAY": "0", "PS2X_HIDDEN_WINDOW": "960x720", "VCS_CROUCH_LOG": table, "VCS_FPS": "60"})
    try:
        g.wait_ingame()
        g.prime()
        spots.put(g, "havana")
        g.cmd("campose off")
        g.invincible()
        for c in ("trainer toggle police 1", "setting pad.free_aim 1", "setting pad.aim_assist 0", "trainer weapon %d" % weapon, "gamepad on"):
            g.cmd(c)
        time.sleep(1.2)
        ped = g.u32(0x4E4910)
        info = g.u32(g.u32(0x712770) + 4) + weapon * 0x70
        times = g.peek(info + 0x44, 24)
        row = g.peek(0x487AD8, 8)

        def height():  # the camera's over his place
            return g.peekf(0x6F4500, 3)[2] - g.peekf(ped + 0x30, 3)[2]

        def camera(what, wanted):
            until = time.time() + 2  # it may still be on its way
            while abs(height() - wanted) > 0.06 and time.time() < until:
                time.sleep(0.1)
            if abs(height() - wanted) > 0.06:
                bad.append("%s the camera is %.2f m over him, not %.2f" % (what, height(), wanted))

        stands = height()
        g.cmd("gamepad rb 1")
        time.sleep(1.2)
        aiming = height()
        g.cmd("gamepad rb 0")
        time.sleep(0.8)
        g.cmd("gamepad ls 1")
        time.sleep(0.1)
        g.cmd("gamepad ls 0")
        time.sleep(1.5)
        camera("crouched", stands - 0.7)
        g.cmd("gamepad rb 1")
        time.sleep(1.4)
        camera("aiming crouched", aiming - 0.31)
        behind = math.dist(g.peekf(0x6F4500, 2), g.peekf(ped + 0x30, 2))
        if not 1.4 < behind < 2.0:  # over the shoulder, the legs out of the picture
            bad.append("aiming crouched the camera is %.2f m from him" % behind)
        start = g.u32(0x4CD104)
        time.sleep(0.3)
        g.cmd("screenshot " + os.path.join(out, name + ".png"))
        shoot = g.u32(0x4CD104)
        g.cmd("gamepad b 1")
        time.sleep(4.5 if weapon == 28 else 2.5)
        end = g.u32(0x4CD104)
        g.cmd("gamepad b 0")
        g.cmd("gamepad rb 0")
        time.sleep(2.0 if weapon == 28 else 1.5)
        hip = g.u32(0x4CD104)
        for _ in range(3):  # not aiming, one click after another
            g.cmd("gamepad b 1")
            time.sleep(0.1)
            g.cmd("gamepad b 0")
            time.sleep(0.6)
        time.sleep(1.2)
        hipped = g.u32(0x4CD104)
        late = 0
        for _ in range(4):  # free aim comes at once, every time
            g.cmd("gamepad rb 1")
            began = time.time()
            while "active=1" not in str(g.cmd("aimstate")) and time.time() - began < 1.0:
                time.sleep(0.01)
            late = max(late, time.time() - began)
            time.sleep(0.3)
            g.cmd("gamepad rb 0")
            time.sleep(0.3)
        if late > 0.5:
            bad.append("free aim took %.1f s" % late)
        g.cmd("gamepad ls 1")
        time.sleep(0.1)
        g.cmd("gamepad ls 0")
        time.sleep(1.5)
        camera("up again", stands)
        g.cmd("gamepad rb 1")  # standing, the aim is the game's own again
        time.sleep(1.2)
        camera("aiming standing", aiming)
        g.cmd("gamepad rb 0")
        if g.peek(0x487AD8, 8) != row:
            bad.append("the camera's distance is not the game's again")
        if g.peek(info + 0x44, 24) != times:
            bad.append("the weapon's times are not the game's again")
    finally:
        g.quit()
    with open(table, newline="") as f:
        rows = [(int(r["ms"]), float(r["gun"].split(";")[0]), float(r["rounds"]), r["animations"]) for r in csv.DictReader(f)]
    held, shot = [r for r in rows if start <= r[0] < shoot], [r for r in rows if shoot <= r[0] < end]
    thrown = max(r[1] for r in shot if " d9:" not in " " + r[3])  # but reloading
    if max(abs(r[1]) for r in held) > 0.3:  # the hand's axis, along the barrel: its rise
        bad.append("the barrel is not level (%.2f)" % max((r[1] for r in held), key=abs))
    clicks = [r[1] for r in rows if hip <= r[0] < hipped and " d9:" not in " " + r[3]]  # but reloading
    if max(clicks) > 0.8 or min(clicks) < -0.8:
        bad.append("shooting from the hip the weapon goes vertical (%.2f to %.2f)" % (min(clicks), max(clicks)))
    if thrown > (0.9 if weapon == 20 else 0.6):
        bad.append("the shot throws the weapon up (%.2f)" % thrown)
    if weapon in (21, 22, 23):
        if min(r[1] for r in shot) < -0.5:
            bad.append("he lowers the shotgun between shots")
        if weapon != 21 and shot[0][2] - shot[-1][2] < 3:  # 21: one a press, standing too
            bad.append("%d shots in 2.5 s" % (shot[0][2] - shot[-1][2]))
    if weapon == 28:
        reload = [r[0] for r in rows if shoot <= r[0] and " d9:1:" in " " + r[3]]
        if not reload or reload[-1] - reload[0] < 500:
            bad.append("no crouched reload")
    print("%-4s %s%s" % ("FAIL" if bad else "ok", name, "".join("; " + b for b in bad)), flush=True)
    return ["%s: %s" % (name, b) for b in bad]


def main():
    out = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else os.path.join(tc.ROOT, "build", "crouch"))
    os.makedirs(out, exist_ok=True)
    g = rig.Game.start(save=rig.default_save(), name="crouch", port=47958, seconds=150,
                       env={"VCS_PERF_OVERLAY": "0", "PS2X_HIDDEN_WINDOW": "1280x720", "PS2X_CAPTURE_SIZE": "1280x720"})
    failed = []
    try:
        g.wait_ingame()
        g.prime()
        spots.put(g, "havana")
        g.cmd("campose off")
        g.weather(0)
        g.set_time(12)
        g.invincible()
        g.cmd("trainer toggle police 1")  # the shots would bring them, and an arrest ends the test
        g.scm(rig.Scm.op(0x01EB, rig.Scm.f(0.0)))  # SET_CAR_DENSITY_MULTIPLIER: he sprints down the road
        ped = g.u32(0x4E4910)

        def head():
            skeleton = g.u32(g.u32(g.u32(ped + 0x50) + 8) - 0x1C + 0x2C)
            count, matrices, bones = g.u32(skeleton + 4), g.u32(skeleton + 0x28), g.u32(skeleton + 0x30)
            at = next(i for i in range(count) if g.u32(bones + 8 * i) & 0xFF == HEAD)
            return g.peekf(matrices + 64 * at + 0x38, 1)[0] - g.peekf(ped + 0x38, 1)[0]

        def tap(button, seconds=0.12):
            g.cmd("gamepad %s 1" % button)
            time.sleep(seconds)
            g.cmd("gamepad %s 0" % button)

        def expect(name, down, wait=0.9):
            time.sleep(wait)
            ducking, height = bool(g.u32(ped + FLAGS) & DUCKING), head()
            ok = ducking == down and (height < 0.4) == down
            print("%-4s %s: crouching %s, head %.2f m" % ("ok" if ok else "FAIL", name, ducking, height), flush=True)
            g.cmd("screenshot " + os.path.join(out, name.replace(" ", "_") + ".png"))
            if not ok:
                failed.append(name)

        g.cmd("setting enhance.crouch 1")
        g.cmd("gamepad on")
        expect("standing", False, 0.1)
        for weapon in (19, 21, 28):  # a pistol, a shotgun, a rifle
            g.cmd("trainer weapon %d" % weapon)
            time.sleep(1.0)
            tap("ls")
            expect("crouched with %d" % weapon, True)
            g.cmd("gamepad rb 1")
            time.sleep(0.5)
            tap("b", 0.8)
            g.cmd("gamepad rb 0")
            expect("after shots with %d" % weapon, True, 1.6)
            tap("ls")
            expect("up again with %d" % weapon, False)
        tap("ls")
        time.sleep(0.6)
        g.cmd("gamepad ly -1")
        tap("a", 0.8)
        g.cmd("gamepad ly 0")
        expect("sprinting", False)
        tap("ls")
        time.sleep(0.6)
        tap("x")
        expect("jumping", False, 2.0)
        g.cmd("press c 120")
        expect("crouched with C", True)
        g.cmd("press c 120")
        expect("up again with C", False)
        g.cmd("setting enhance.crouch 0")
        tap("ls")
        expect("switched off", False)
        g.cmd("setting enhance.crouch 1")
        g.cmd("trainer spawn 171")  # Vic sits in it
        time.sleep(1.5)
        tap("y")
        time.sleep(3.0)
        tap("ls")
        expect("beside a car", True)
        tap("y")
        for _ in range(32):
            if g.u32(ped + STATE) == 0x37:
                break
            time.sleep(0.25)
        seated = g.u32(ped + STATE) == 0x37 and not g.u32(ped + FLAGS) & DUCKING
        print("%-4s into the car crouched: state %x, flags %x" % ("ok" if seated else "FAIL", g.u32(ped + STATE), g.u32(ped + FLAGS)))
        if not seated:
            failed.append("into the car")
    finally:
        g.quit()
    jobs = [(n, m, out) for n, m in enumerate(MOVES)]
    with concurrent.futures.ThreadPoolExecutor(4) as pool:
        work = [pool.submit(aims, (n, weapon, out)) for n, weapon in enumerate((19, 20, 21, 22, 23, 28))] + [pool.submit(moves, job) for job in jobs]
        for one in work:
            failed += one.result()
    print("[crouch] %d failed; %s" % (len(failed), out))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
