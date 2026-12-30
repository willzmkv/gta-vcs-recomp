#!/usr/bin/env python3
"""Pictures of the crouch with every weapon, from every side: a sheet for each weapon and movement.

usage: python tools/crouch_shots.py [OUT] [--weapons 0,19,28] [--moves walk,aim] [--zoom 1.5]    (a minute for each four weapons)

A row of a sheet is a moment, a column a side: behind, behind left, left, before left, before, before right, right, above.
"""
import argparse
import concurrent.futures
import os
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rig  # noqa: E402
import spots  # noqa: E402

PORT = int(os.environ.get("CROUCH_SHOTS_PORT", "47960"))
WEAPONS = [*range(13), 15, 16, 17, *range(19, 37)]
SIDES = [(0, 2.6, 0.5), (-45, 2.6, 0.3), (-90, 2.6, 0.2), (-135, 2.6, 0.3), (180, 2.6, 0.3), (135, 2.6, 0.3), (90, 2.6, 0.2), (0, 1.2, 2.6)]
PED = 0x4E4910


def sheet(files, out, zoom):
    lines = out + ".txt"
    with open(lines, "w") as f:
        f.writelines("file '%s'\n" % os.path.abspath(p) for p in files)
    subprocess.run(["ffmpeg", "-v", "error", "-y", "-f", "concat", "-safe", "0", "-i", lines, "-vf",
                    "crop=ih*0.8:ih*0.8,scale=%d:-1,tile=%dx%d" % (240 * zoom, len(SIDES), len(files) // len(SIDES)), "-frames:v", "1", out], check=True)
    os.remove(lines)
    for p in files:
        os.remove(p)


def shoot(job):
    n, weapons, moves, zoom, out = job
    g = rig.Game.start(save=rig.default_save(), name="crouch_shots%d" % (PORT + n), port=PORT + n, seconds=400,
                       env={"VCS_PERF_OVERLAY": "0", "PS2X_HIDDEN_WINDOW": "%dx%d" % (640 * zoom, 480 * zoom), "PS2X_CAPTURE_SIZE": "%dx%d" % (640 * zoom, 480 * zoom),
                            "VCS_CROUCH": "1", "VCS_FPS": "60"})
    try:
        g.wait_ingame()
        g.prime()
        spots.put(g, "havana")
        home = g.player()[1]
        g.cmd("campose off")
        g.weather(0)
        g.set_time(12)
        g.invincible()
        g.cmd("trainer toggle police 1")
        g.cmd("setting pad.free_aim 1")  # else he aims only with somebody to lock on to
        g.cmd("setting pad.aim_assist 0")  # else at whoever walks by
        g.cmd("gamepad on")
        ped = g.u32(PED)
        for weapon in weapons:
            for move in moves:
                g.cmd("orbit off")
                g.teleport(*home)
                if weapon:
                    g.cmd("trainer weapon %d" % weapon)
                time.sleep(0.8)
                if not g.u32(ped + 0x1CC) & 0x2000:
                    g.cmd("gamepad ls 1")
                    time.sleep(0.1)
                    g.cmd("gamepad ls 0")
                    time.sleep(0.7)
                aim, ly, moments = {"still": (0, 0, 1), "walk": (0, -1, 4), "slow": (0, -0.5, 2), "aim": (1, 0, 1), "shoot": (1, 0, 2),
                                     "aimwalk": (1, -1, 3), "aimback": (1, 1, 3), "roll": (1, 0, 7)}[move]
                files = []
                if aim:
                    g.cmd("gamepad rb 1")
                    time.sleep(0.6)
                g.cmd("gamepad b %d" % (move == "shoot"))
                name = "%s/w%02d_%s_%%d%%d.png" % (out, weapon, move)
                if move == "roll":  # each side a roll of its own, and one back
                    for k, side in enumerate(SIDES):
                        for way in (1, -1):
                            g.cmd("orbit %g %g %g" % side)
                            g.cmd("gamepad lx %d" % way)
                            time.sleep(0.08)
                            g.cmd("gamepad lx 0")
                            for moment in range(moments if way == 1 else 0):
                                g.cmd("screenshot " + name % (moment, k))
                                time.sleep(0.09)
                            time.sleep(0.5 if way == 1 else 1.1)
                    files = [name % (moment, k) for moment in range(moments) for k in range(len(SIDES))]
                g.cmd("gamepad ly %g" % ly)
                for moment in range(0 if move == "roll" else moments):
                    for k, side in enumerate(SIDES):
                        g.cmd("orbit %g %g %g" % side)
                        g.wait_frames(2)
                        files.append(name % (moment, k))
                        g.cmd("screenshot " + files[-1])
                        g.wait_frames(1)
                g.cmd("gamepad ly 0")
                g.cmd("gamepad b 0")
                g.cmd("gamepad rb 0")
                time.sleep(0.4)
                sheet(files, "%s/weapon%02d_%s.png" % (out, weapon, move), zoom)
    finally:
        g.quit()


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("out", nargs="?", default="build/crouch_shots")
    parser.add_argument("--weapons", default=",".join(map(str, WEAPONS)))
    parser.add_argument("--moves", default="still,walk,aim,shoot,aimwalk,aimback,roll")
    parser.add_argument("--zoom", type=float, default=1.0)
    args = parser.parse_args()
    out = os.path.abspath(args.out)
    os.makedirs(out, exist_ok=True)
    weapons = [int(w) for w in args.weapons.split(",")]
    with concurrent.futures.ThreadPoolExecutor(4) as pool:
        list(pool.map(shoot, [(n, weapons[n::4], args.moves.split(","), args.zoom, out) for n in range(4) if weapons[n::4]]))
    print("[crouch] %d sheets; %s" % (sum(f.endswith(".png") for f in os.listdir(out)), out))
    return 0


if __name__ == "__main__":
    sys.exit(main())
