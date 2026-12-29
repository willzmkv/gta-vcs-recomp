#!/usr/bin/env python3
"""Crouching (src/game/vcs_crouch.cpp, docs/game-internals.md 12m): the button crouches and stands up, a shot keeps Vic down,
sprinting, jumping and getting into a car end it, off = the PS2's.

    python tools/crouch_check.py [OUT]

Vic's height is his head bone's over his own place: about 0.7 m standing, 0.1 m crouched."""
import os
import sys
import time

import rig
import spots
import toolchain as tc

DUCKING, STATE, FLAGS, HEAD = 0x2000, 0x8C4, 0x1CC, 5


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
    print("[crouch] %d failed; %s" % (len(failed), out))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
