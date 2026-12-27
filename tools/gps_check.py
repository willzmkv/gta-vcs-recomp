#!/usr/bin/env python3
"""The GPS route (src/game/vcs_gps.cpp) in the game: to a destination set on the global menu's map and to a mission's mark on a
vehicle, on the radar and on the map; worked out anew off the road; the destination gone once the player is there. In a second
game beside it (port + 1): the way keeps to the streets, not through alleys, yards and over a footbridge, and ends on one.

    python tools/gps_check.py [OUT] [--port 47840] [--rhi vulkan] [--size 3840x2160]

Pictures of the radar (cropped by hand: bottom left) and of the map go to OUT (build/gps)."""
import argparse
import math
import os
import re
import sys
import threading
import time

import cruise
import rig
import toolchain as tc

ALLEY = (267.9, -929.4), (197.1, -1273.3)  # on the alley behind Ocean Beach's houses: 330 m along it, streets on both sides
ROUTE = os.path.join(tc.ROOT, "tools", "routes", "havana_downtown.txt")


def said(g, which):
    """The way as the game last worked it out: {} without one."""
    text = dict(p.split(" ", 1) for p in g.cmd("gps").removeprefix("ok ").strip().split(" | "))[which]
    return {k: tuple(float(x) for x in v.split(",")) for k, v in re.findall(r"(\w+)=(\S+)", text)}


class Run:
    """One game, its checks and the global menu's map."""

    def __init__(self, a, name, port, gps):
        self.a, self.name, self.failed = a, name, []
        self.g = rig.Game.start(save=rig.default_save(), name="gps_check_%s_%s" % (a.rhi, name), port=port,
                                env={"VCS_RHI": a.rhi, "VCS_GPS": gps, "VCS_NEW_PAUSE_MENU": "1", "VCS_MENU_LANG": "en",
                                     "VCS_ASPECT": "169", "VCS_PERF_OVERLAY": "0", "PS2X_HIDDEN_WINDOW": a.size,
                                     "PS2X_CAPTURE_SIZE": a.size})

    def check(self, name, ok, detail=""):
        print("%s %s: %s%s" % ("ok  " if ok else "FAIL", self.name, name, "" if ok else "  " + str(detail)), flush=True)
        if not ok:
            self.failed.append(name)

    def shot(self, name):
        self.g.cmd("screenshot " + os.path.abspath(os.path.join(self.a.out, "%s_%s.png" % (self.a.rhi, name))))

    def do(self, line, wait=0.6):
        self.g.cmd(line)
        time.sleep(wait)
        return dict(re.findall(r"(\w+)=(\"[^\"]*\"|\S+)", self.g.cmd("gmenu state")))

    def begin(self, start):
        g = self.g
        g.wait_ingame()
        g.set_time(12, 0)
        g.weather(0)
        g.prime()
        g.invincible()
        g.teleport(*start)
        time.sleep(2)
        g.cmd("poke 0x%x %s" % (g.u32(0x48F548) + 0x1AF0, "00" * 16))  # (the rig left the room without its door)

    def click(self, end):
        """A click on the map at `end`: (the destination, the menu's state); the map stays open."""
        s = self.do("gmenu map", 1.5)
        zoom, x, y = (float(s[k]) for k in ("zoom", "x", "y"))
        for _ in range(12):
            px, py = 960 + (end[0] - x) * zoom, 582 - (end[1] - y) * zoom
            if 520 < px < 1880 and 140 < py < 980:
                break
            s = self.do("press pagedown 250", 0.5)
            zoom, x, y = (float(s[k]) for k in ("zoom", "x", "y"))
        scale = int(self.a.size.split("x")[0]) / 1920
        self.do("gmenu mouse %d %d" % (px * scale, py * scale), 0.2)
        s = self.do("press mouseleft", 0.8)
        return [float(v) for v in s["target"].split(",")] if s.get("target", "none") != "none" else [1e9, 1e9], s

    def go_to(self, end, picture=None):
        target, _ = self.click(end)
        if picture:
            self.shot(picture)
        self.do("gmenu close", 1.5)
        return target

    def is_set(self):
        return self.g.u32(self.g.u32(0x48F3D0) + 0x1C) != 0

    def gone(self, seconds):
        until = time.time() + seconds
        while self.is_set() and time.time() < until:
            time.sleep(0.1)
        return not self.is_set()

    def end(self):
        self.g.quit()
        log = open(self.g.log_path, errors="replace").read()
        self.check("no jump lost in the game's code", "unlisted-resume" not in log and "cannot hook" not in log)


def drive(r):
    points = cruise.load_route(ROUTE)
    start, end = points[2], points[-1]
    g, check, shot = r.g, r.check, r.shot
    r.begin(start)

    # on foot, where this setting draws nothing
    near = (start[0] + 3, start[1] + 6)
    r.go_to(near)
    check("one set right beside the player stays", r.is_set())
    r.go_to(points[5])
    time.sleep(1)
    check("one farther off stays", r.is_set())
    g.teleport(*points[5])
    check("gone once there on foot", r.gone(3))
    g.teleport(*start)
    time.sleep(2)

    S, car = rig.Scm, rig.Scm.LOCAL0
    g.scm(S.op(S.REQUEST_MODEL, S.i(211)) + S.op(S.LOAD_ALL_MODELS_NOW) +
          S.op(S.CREATE_CAR, S.i(211), S.f(start[0]), S.f(start[1]), S.f(start[2] + 1), car) + S.op(S.WARP_CHAR_INTO_CAR, S.PLAYER, car) +
          S.op(S.SET_CAR_PROOFS, car, *([S.i(1)] * 5)))
    time.sleep(1)
    check("no way without a destination", said(g, "own") == {}, g.cmd("gps"))

    # the route's end, clicked on the map
    target, s = r.click(end)
    check("a click sets the destination", math.dist(target, end[:2]) < 40, s)
    way = [float(v) for v in s["route"].split(",")] if s.get("route", "none") != "none" else [0] * 5
    check("the map has the way there", way[0] > 10 and math.dist(way[1:3], start[:2]) < 40 and math.dist(way[3:5], target) < 40, s)
    shot("map")
    r.do("gmenu close", 1.5)

    own = said(g, "own")
    straight = math.dist(start[:2], end[:2])
    check("the radar too, on the right side of the road", own and own["arrives"][0] == 1 and own["against"][0] == 0 and
          straight <= own["length"][0] + 40 < straight * 1.25, (own, straight))
    shot("radar0")
    print(g.cmd("cruise start %s 40 from 1000" % ROUTE), flush=True)
    driven = {}
    for i in range(1, 7):
        time.sleep(2.5)
        shot("radar%d" % i)
        if i == 3:  # on the way: about 45 s from the start to the end
            driven = said(g, "own")
    check("shorter as it is driven", driven and driven["length"][0] < own["length"][0] - 100, (own, driven))
    check("gone once there in a car", r.gone(45), (g.player(), g.cmd("gps")))
    g.cmd("cruise stop")

    # somewhere else at once
    far, other = points[len(points) // 2 + 6], points[12]
    g.teleport(*far)
    time.sleep(2.5)
    check("not back when the player leaves", not r.is_set() and said(g, "own") == {}, g.cmd("gps"))
    r.go_to(end)
    check("another can be set", said(g, "own").get("arrives") == (1,), g.cmd("gps"))
    g.teleport(*other)
    time.sleep(2.5)
    anew = said(g, "own")
    check("off the way, a new one", anew and math.dist(anew["from"], other[:2]) < 60 and anew["arrives"][0] == 1, (other, anew))

    # a mission's mark on a vehicle
    x, y, z = points[4]
    g.scm(S.op(S.REQUEST_MODEL, S.i(211)) + S.op(S.LOAD_ALL_MODELS_NOW) + S.op(S.CREATE_CAR, S.i(211), S.f(x), S.f(y), S.f(z + 1), car) +
          S.op(0x00C0, car, b"\x0e"))  # ADD_BLIP_FOR_CAR
    time.sleep(2.5)
    mission = said(g, "mission")
    check("the way to a mission's vehicle", mission and math.dist(mission["goal"], (x, y)) < 30, (mission, (x, y)))
    shot("both")
    s = r.do("gmenu map", 1.5)
    shot("map_both")
    check("both on the map", s.get("routes") == "2", s)
    r.do("gmenu close", 1)
    g.teleport(x, y + 5, z)
    time.sleep(1.5)
    check("a mission's mark stays", len(re.findall(r"none", g.cmd("gps"))) == 1 and r.is_set(), g.cmd("gps"))


def streets(r):
    g, check = r.g, r.check
    r.begin((-1390, -317, 12))
    # a wooden footbridge leads from the airport into a yard between houses: 177 m of it, 254 m in all; by the streets 1450
    r.go_to((-1140, -300), "footbridge")
    way = said(g, "own")
    check("not over the footbridge", way and way["arrives"][0] == 1 and way["closed"][0] == 0 and way["length"][0] > 1000, way)
    # Ocean Beach, a house between an alley (16 m) and the street (28 m)
    g.teleport(86, -1482, 10)
    time.sleep(2)
    goal = r.go_to((319, -1038), "alley")
    way = said(g, "own")
    check("to a house by its street, not the alley", way and way["arrives"][0] == 1 and way["closed"][0] == 0, way)
    check("the line stops on the street", way and 20 < math.dist(way["to"], goal) < 60, (way, goal))
    if way:
        g.teleport(*way["to"], 10)
        check("there: the way's end, beside the house", r.gone(3), (g.player(), way))
        r.go_to((319, -1038))
        time.sleep(3)
        check("the same house, set from the street before it, stays", r.is_set())
        g.teleport(86, -1482, 10)
        time.sleep(2.5)
        g.teleport(*way["to"], 10)
        check("gone after a way round", r.gone(3), (g.player(), g.cmd("gps")))
    # from the middle of the long alley to one in its south
    g.teleport(*ALLEY[0], 10)
    time.sleep(1)
    r.go_to(ALLEY[1], "alleys")
    way = said(g, "own")
    check("no long way along the alley", way and way["arrives"][0] == 1 and way["closed"][0] <= 60, way)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("out", nargs="?", default=os.path.join(tc.ROOT, "build", "gps"))
    p.add_argument("--port", type=int, default=47840)
    p.add_argument("--rhi", default="vulkan")
    p.add_argument("--size", default="3840x2160")
    a = p.parse_args()
    os.makedirs(a.out, exist_ok=True)
    os.environ.setdefault("VCS_GAME_SLOTS", "2")
    failed = []

    def run(part, port, gps):
        r = None
        try:
            r = Run(a, part.__name__, port, gps)
            part(r)
            r.end()
        except Exception as e:  # noqa: BLE001
            print("FAIL %s: run  %r" % (part.__name__, e), flush=True)
            failed.append(part.__name__)
        finally:
            if r:
                failed.extend(r.failed)
                if r.g.alive():
                    r.g.quit()

    parts = [threading.Thread(target=run, args=args) for args in ((drive, a.port, "1"), (streets, a.port + 1, "2"))]
    for t in parts:
        t.start()
    for t in parts:
        t.join()
    print("[gps_check] %d failed; pictures in %s" % (len(failed), a.out))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
