#!/usr/bin/env python3
"""The GPS route (src/game/vcs_gps.cpp) in the game: to a destination set on the global menu's map and to a mission's mark on a
vehicle, on the radar and on the map; worked out anew off the road; gone with the destination.

    python tools/gps_check.py [OUT] [--port 47840] [--rhi vulkan] [--size 3840x2160]

Pictures of the radar (cropped by hand: bottom left) and of the map go to OUT (build/gps)."""
import argparse
import math
import os
import re
import sys
import time

import cruise
import rig
import toolchain as tc

ROUTE = os.path.join(tc.ROOT, "tools", "routes", "havana_downtown.txt")


def said(g, which):
    """The way as the game last worked it out: {} without one."""
    text = dict(p.split(" ", 1) for p in g.cmd("gps").removeprefix("ok ").strip().split(" | "))[which]
    return {k: tuple(float(x) for x in v.split(",")) for k, v in re.findall(r"(\w+)=(\S+)", text)}


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("out", nargs="?", default=os.path.join(tc.ROOT, "build", "gps"))
    p.add_argument("--port", type=int, default=47840)
    p.add_argument("--rhi", default="vulkan")
    p.add_argument("--size", default="3840x2160")
    a = p.parse_args()
    os.makedirs(a.out, exist_ok=True)
    failed = []

    def check(name, ok, detail=""):
        print("%s %s%s" % ("ok  " if ok else "FAIL", name, "" if ok else "  " + str(detail)), flush=True)
        if not ok:
            failed.append(name)

    points = cruise.load_route(ROUTE)
    start, end = points[2], points[-1]
    g = rig.Game.start(save=rig.default_save(), name="gps_check_" + a.rhi, port=a.port,
                       env={"VCS_RHI": a.rhi, "VCS_GPS": "1", "VCS_NEW_PAUSE_MENU": "1", "VCS_MENU_LANG": "en", "VCS_ASPECT": "169",
                            "VCS_PERF_OVERLAY": "0", "PS2X_HIDDEN_WINDOW": a.size, "PS2X_CAPTURE_SIZE": a.size})
    try:
        def shot(name):
            g.cmd("screenshot " + os.path.abspath(os.path.join(a.out, "%s_%s.png" % (a.rhi, name))))

        def state():
            return dict(re.findall(r"(\w+)=(\"[^\"]*\"|\S+)", g.cmd("gmenu state")))

        def do(line, wait=0.6):
            g.cmd(line)
            time.sleep(wait)
            return state()

        g.wait_ingame()
        g.set_time(12, 0)
        g.weather(0)
        g.prime()
        g.invincible()
        g.teleport(*start)
        time.sleep(2)
        g.cmd("poke 0x%x %s" % (g.u32(0x48F548) + 0x1AF0, "00" * 16))  # (the rig left the room without its door)
        S, car = rig.Scm, rig.Scm.LOCAL0
        g.scm(S.op(S.REQUEST_MODEL, S.i(211)) + S.op(S.LOAD_ALL_MODELS_NOW) +
              S.op(S.CREATE_CAR, S.i(211), S.f(start[0]), S.f(start[1]), S.f(start[2] + 1), car) + S.op(S.WARP_CHAR_INTO_CAR, S.PLAYER, car) +
              S.op(S.SET_CAR_PROOFS, car, *([S.i(1)] * 5)))
        time.sleep(1)
        check("no way without a destination", said(g, "own") == {}, g.cmd("gps"))

        # the route's end, clicked on the map
        s = do("gmenu map", 1.5)
        zoom, x, y = (float(s[k]) for k in ("zoom", "x", "y"))
        for _ in range(12):
            px, py = 960 + (end[0] - x) * zoom, 582 - (end[1] - y) * zoom
            if 520 < px < 1880 and 140 < py < 980:
                break
            s = do("press pagedown 250", 0.5)
            zoom, x, y = (float(s[k]) for k in ("zoom", "x", "y"))
        scale = int(a.size.split("x")[0]) / 1920
        do("gmenu mouse %d %d" % (px * scale, py * scale), 0.2)
        s = do("press mouseleft", 0.8)
        target = [float(v) for v in s["target"].split(",")] if s.get("target", "none") != "none" else [1e9, 1e9]
        check("a click sets the destination", math.dist(target, end[:2]) < 40, s)
        way = [float(v) for v in s["route"].split(",")] if s.get("route", "none") != "none" else [0] * 5
        check("the map has the way there", way[0] > 10 and math.dist(way[1:3], start[:2]) < 40 and math.dist(way[3:5], target) < 40, s)
        shot("map")
        do("gmenu close", 1.5)

        own = said(g, "own")
        straight = math.dist(start[:2], end[:2])
        check("the radar too, on the right side of the road", own and own["arrives"][0] == 1 and own["against"][0] == 0 and
              straight <= own["length"][0] + 40 < straight * 1.25, (own, straight))
        shot("radar0")
        print(g.cmd("cruise start %s 40 from 1000" % ROUTE), flush=True)
        for i in range(1, 7):
            time.sleep(2.5)
            shot("radar%d" % i)
            if i == 3:  # on the way: about 16 s after the start the car is there, and the way is gone
                driven = said(g, "own")
        check("shorter as it is driven", driven and driven["length"][0] < own["length"][0] - 100, (own, driven))
        g.cmd("cruise stop")

        # somewhere else at once
        print("radar alpha", g.peek(g.u32(0x48F548) + 0x1AD0, 1)[0])
        far = points[len(points) // 2 + 6]
        g.teleport(*far)
        time.sleep(2.5)
        anew = said(g, "own")
        check("off the way, a new one", anew and math.dist(anew["from"], far[:2]) < 60 and anew["arrives"][0] == 1, (far, anew))

        # a mission's mark on a vehicle
        x, y, z = points[4]
        g.scm(S.op(S.REQUEST_MODEL, S.i(211)) + S.op(S.LOAD_ALL_MODELS_NOW) + S.op(S.CREATE_CAR, S.i(211), S.f(x), S.f(y), S.f(z + 1), car) +
              S.op(0x00C0, car, b"\x0e"))  # ADD_BLIP_FOR_CAR
        time.sleep(2.5)
        mission = said(g, "mission")
        check("the way to a mission's vehicle", mission and math.dist(mission["goal"], (x, y)) < 30, (mission, (x, y)))
        shot("both")

        s = do("gmenu map", 1.5)
        shot("map_both")
        check("both on the map", s.get("routes") == "2", s)
        do("gmenu close", 1)
        g.quit()
        log = open(g.log_path, errors="replace").read()
        check("no jump lost in the game's code", "unlisted-resume" not in log and "cannot hook" not in log)
    except Exception as e:  # noqa: BLE001
        check("run", False, repr(e))
    finally:
        if g.alive():
            g.quit()
    print("[gps_check] %d failed; pictures in %s" % (len(failed), a.out))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
