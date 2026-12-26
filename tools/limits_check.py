#!/usr/bin/env python3
"""Two of the game's own limits that the port's larger traffic reaches (game-internals.md 9e), forced in the game:

    python tools/limits_check.py [OUT] [--port N] [--env NAME=VALUE]

- 26 cars of different models kept in the street: the 20 slots for loaded vehicle models are all in use, and the next
  model must load beside them. As on the PS2 (--env VCS_STREAM_LIMITS=0) the game hangs in LOAD_ALL_MODELS_NOW there.
- the main heap full (its list of free blocks hidden for one request) while the ped pool's slot 0 is free: the pool must
  stay the heap's block it was. With VCS_STREAM_LIMITS=0 it is given back and handed out again.

About 80 s."""
import argparse
import os
import shutil
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rig  # noqa: E402
import spots  # noqa: E402

STREAMING, MAIN_HEAP, PED_POOL = 0x489FF8, 0x51D6A0, 0x487A94
STREETS = [(575.0, -75.0), (-1425.0, -575.0), (-655.0, 755.0), (75.0, 425.0), (-1175.0, -325.0), (-175.0, 675.0), (-675.0, 1425.0)]


def slots(g):
    streaming = g.u32(STREAMING)
    ids = [g.u32(streaming + 0x20 + 4 * i) for i in range(20)]
    return [i for i in ids if i != 0xFFFFFFFF]


def vehicle_models(g, wanted=26):
    seen = []
    for lap in range(3):
        for x, y in STREETS:
            g.teleport(x, y, -100.0)
            time.sleep(1.5)
            seen += [i for i in slots(g) if i not in seen]
            if len(seen) >= wanted:
                return seen[:wanted]
    return seen


def fill_vehicle_slots(g):
    models = vehicle_models(g)
    g.teleport(75.0, 425.0, -100.0)
    time.sleep(1.5)
    _, (x, y, z), _ = g.player()
    s, made = rig.Scm, 0
    for n, model in enumerate(models):  # the cars stay the script's: none of the models can be unloaded
        try:
            g.scm(s.op(s.REQUEST_MODEL, s.i(model)) + s.op(s.LOAD_ALL_MODELS_NOW)
                  + s.op(s.CREATE_CAR, s.i(model), s.f(x + 6 * (n % 6) - 15), s.f(y + 8 * (n // 6) + 6), s.f(z + 1.0), s.LOCAL0))
        except Exception as e:
            return False, "the game hung at model %d (%d cars made, %d slots used): %s" % (model, made, len(slots(g)), str(e)[-60:])
        made += 1
    used = len(slots(g))
    return made > 20 and used == 20, "%d cars of different models, %d of 20 slots used; %s" % (made, used, g.cmd("memstate"))


def empty_heap(g):
    pool = g.u32(PED_POOL)
    base, flags = g.u32(pool), g.u32(pool + 4)
    slot0 = g.peek(flags, 1)[0]
    if not slot0 & 0x80:  # in use: marked free for the test (its ped's own data is not touched)
        return None, "the ped pool's slot 0 is in use (0x%02x)" % slot0
    before = g.u32(base - 8)
    g.cmd("memstate full")
    g.teleport(-675.0, 1425.0, -100.0)  # new peds and cars: something is asked for
    for _ in range(100):  # until something is asked for that the small-block lists do not have
        time.sleep(0.05)
        if g.u32(MAIN_HEAP + 8):
            break
    else:
        return False, "nothing was asked of the main heap in 5 s"
    time.sleep(2)  # and the game goes on
    after = g.u32(base - 8)
    flag = g.u32(base - 4) >> 31
    return after == before, "the pool's block: 0x%x bytes before, 0x%x after (flag %d), slot 0 0x%02x" % (before, after, flag, slot0)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("out", nargs="?", default=os.path.join(rig.ROOT, "build", "limits_check"))
    ap.add_argument("--port", type=int, default=47790)
    ap.add_argument("--env", action="append", default=[])
    ap.add_argument("--only", choices=("vehicles", "heap"))
    a = ap.parse_args()
    data = os.path.join(os.path.abspath(a.out), "data%d" % a.port)
    shutil.rmtree(data, ignore_errors=True)
    env = {"VCS_TIMING": "1", "VCS_FPS": "60"}
    env.update(e.split("=", 1) for e in a.env)
    name = "limits_%d" % a.port
    g = rig.Game.start(save=rig.default_save(), name=name, seconds=170, data_dir=data, port=a.port, env=env)
    ok = True
    try:
        g.wait_ingame()
        spots.wait_after_load()
        g.invincible(True)
        g.prime()
        for what, check in (("vehicles", fill_vehicle_slots), ("heap", empty_heap)):
            if a.only and a.only != what:
                continue
            good, text = check(g)
            ok &= good is not False
            print("[limits] %-8s %s: %s" % (what, {True: "ok", False: "FAIL", None: "skipped"}[good], text), flush=True)
            if good is False:
                break
    finally:
        g.quit()
    print("PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
