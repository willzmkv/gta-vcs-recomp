#!/usr/bin/env python3
"""Ways the port's larger traffic and crowds could leak, corrupt or hang the game (game-internals.md 9e, 9h), forced in it:

    python tools/limits_check.py [OUT] [--port N] [--env NAME=VALUE]

- 26 cars of different models kept in the street: the 20 slots for loaded vehicle models are all in use, and the next
  model must load beside them. As on the PS2 (--env VCS_STREAM_LIMITS=0) the game hangs in LOAD_ALL_MODELS_NOW there.
- the main heap full (its list of free blocks hidden for one request) while the ped pool's slot 0 is free: the pool must
  stay the heap's block it was. With VCS_STREAM_LIMITS=0 it is given back and handed out again.
- police: a distant walker who is a policeman becomes a real ped: he has a model. With VCS_HANDOVER_TYPES=0 and
  VCS_SPAWNGUARD=0 he has none (-1).
- sea: a ped who has lost his model (-1), in the sea: his empty collision box is left out of the buoyancy. With
  VCS_BUOYANCY_GUARD=0 the game hangs there.

About 80 s for the first two, half a minute for each of the others (--only)."""
import argparse
import os
import re
import shutil
import struct
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rig  # noqa: E402
import spots  # noqa: E402

COP_MODEL, SEA = 8, (-1061.4, 1412.6, 6.0)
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


def police_walkers(g):
    s = rig.Scm
    g.scm(s.op(s.REQUEST_MODEL, s.i(COP_MODEL)) + s.op(s.LOAD_ALL_MODELS_NOW))
    g.set_time(12)
    g.teleport(-655.0, 755.0, -100.0)
    g.cmd("handin %d" % COP_MODEL)
    g.autodrive(speed=25.0)
    ped, end = 0, time.time() + 60
    while not ped and time.time() < end:
        time.sleep(0.05)
        ped = int(g.cmd("handin"), 16)
    g.cmd("handin 0")
    if not ped:
        return None, "no walker became a real ped in 60 s"
    model, kind = struct.unpack("<h", g.peek(ped + 0x56, 2))[0], g.u32(ped + 0x928)
    return model >= 0 and kind <= 6, "a walker made ped 0x%x: model %d, cop type %d; %s" % (ped, model, kind, g.cmd("spawnguard"))


def no_model_in_the_sea(g):
    s = rig.Scm
    g.scm(s.op(s.REQUEST_MODEL, s.i(55)) + s.op(s.LOAD_ALL_MODELS_NOW))
    g.teleport(-995.9, 1359.8, -100.0)  # the sea is there, in sight
    handle = g.scm_outputs(s.op(s.CREATE_CHAR, s.i(4), s.i(55), *[s.f(v) for v in SEA], s.LOCAL0), 1)[0][0]
    ped = g.u32(g.u32(PED_POOL)) + (handle >> 8) * 0xD20
    first = int(g.cmd("frames"))
    try:
        g.cmd("poke 0x%x ffff" % (ped + 0x56), timeout=8)  # model -1: its collision box is what lies before the table
        time.sleep(3)
    except Exception:
        pass
    frames, guard = int(g.cmd("frames")) - first, g.cmd("spawnguard")
    swept = int(re.search(r"sweeps_skipped=(\d+)", guard).group(1))
    return frames >= 60 and swept > 0, "ped 0x%x at %.0f %.0f %.1f, %d frames after; %s" % (
        (ped,) + struct.unpack("<3f", g.peek(ped + 0x30, 12)) + (frames, guard))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("out", nargs="?", default=os.path.join(rig.ROOT, "build", "limits_check"))
    ap.add_argument("--port", type=int, default=47790)
    ap.add_argument("--env", action="append", default=[])
    ap.add_argument("--only", choices=("vehicles", "heap", "police", "sea"))
    a = ap.parse_args()
    data = os.path.join(os.path.abspath(a.out), "data%d" % a.port)
    shutil.rmtree(data, ignore_errors=True)
    env = {"VCS_TIMING": "1", "VCS_FPS": "60"}
    env.update({"VCS_CROWD_BANDS": "1"} if a.only == "police" else {})
    env.update(e.split("=", 1) for e in a.env)
    name = "limits_%d" % a.port
    g = rig.Game.start(save=rig.default_save(), name=name, seconds=170, data_dir=data, port=a.port, env=env)
    ok = True
    try:
        g.wait_ingame()
        spots.wait_after_load()
        g.invincible(True)
        g.prime()
        for what, check in (("vehicles", fill_vehicle_slots), ("heap", empty_heap), ("police", police_walkers), ("sea", no_model_in_the_sea)):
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
