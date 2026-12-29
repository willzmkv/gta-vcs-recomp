#!/usr/bin/env python3
"""The street's peds stay while the camera looks away (vcs_distance.cpp keepOutOfView, docs/game-internals.md 9h): with the
population raised, counted by pool handle before the camera turns round, and after it turned back.

    python tools/pedkeep_check.py

It needs build/rig/saves/user (a copy of the player's card): with the fortbaxter save nobody was on foot at
the police station, with the original population too (inside the base there are soldiers)."""
import math
import os
import struct
import sys
import time

import rig
import spots

NEAR = 100.0  # farther ones may go: the bands hold their numbers by the farthest


def peds(g):
    """{handle: distance from the camera} of the random peds on foot."""
    pool = g.u32(0x487A94)
    entries, flags, size = g.u32(pool), g.u32(pool + 4), g.u32(pool + 8)
    used, found = g.peek(flags, size), {}
    cx, cy = g.peekf(0x6F3C00, 2)
    for i in range(size):
        ped = entries + i * 0xD20
        if used[i] & 0x80:
            continue
        x, y = struct.unpack("<2f", g.peek(ped + 0x30, 8))
        if g.u32(ped + 0x8F4) == 1 and not g.u32(ped + 0x538) and g.u32(ped + 0x8C4) not in (0x37, 0x39, 0x3A):
            found[i, used[i]] = math.hypot(x - cx, y - cy)
    return found


def main():
    g = rig.Game.start(save=os.path.join(rig.SAVES, "user"), name="pedkeep", port=47959, seconds=110,
                       env={"VCS_PERF_OVERLAY": "0", "VCS_CROWD_BANDS": "1", "VCS_POPULATION_DISTANCE": "300",
                            "VCS_PEDESTRIAN_DENSITY": "400"})
    seen = lost = 0
    try:
        g.wait_ingame()
        g.prime()
        spots.put(g, "police")
        g.cmd("campose off")
        g.set_time(12)
        g.weather(0)
        g.invincible()
        time.sleep(20)
        for _ in range(3):
            before = {h for h, d in peds(g).items() if d < NEAR}
            for back in (False, True):
                for _ in range(8):  # half a turn
                    g.cmd("mouse 157 0")
                    g.wait_frames(2)
                time.sleep(1.5 if not back else 0.5)
            after = peds(g)
            gone = sum(h not in after for h in before)
            print("[pedkeep] %d within %.0f m, %d gone after looking away" % (len(before), NEAR, gone), flush=True)
            seen, lost = seen + len(before), lost + gone
            time.sleep(4)
    finally:
        g.quit()
    ok = seen >= 30 and lost <= 0.1 * seen
    print("[pedkeep] %s: %d of %d gone" % ("ok" if ok else "FAIL", lost, seen))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
