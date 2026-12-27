"""FSR 3.1 / 4.1's inputs checked in the running game (docs/NATIVE_RENDERER.md, "FSR 3.1 and 4.1"): a car drives through
the city; the picture of a frame ago, moved by the vectors the renderer gives FSR, must give this frame's. What was hidden
a frame ago, particles and shadows differ whatever the vectors are, so the difference itself says little: it must be
smallest with the vectors as they are, and larger with none of them, half, 0.8, 1.2 or 1.5 times as long.

    python tools/fsr_check.py [OUT] [--rhi vulkan|d3d12] [--port N] [--quality 0..4] [--seconds 25]

Needs numpy (a check for the developer's PC, not a part of the build)."""
import argparse
import glob
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import bench_avenue  # noqa: E402
import cruise  # noqa: E402
import rig  # noqa: E402
import toolchain as tc  # noqa: E402


SCALES = (0.0, 0.5, 0.8, 1.0, 1.2, 1.5)  # the vectors are right when the pictures agree best at 1


def drive(out, rhi, port, quality, seconds, version, extra):
    env = {"VCS_RHI": rhi, "VCS_FPS": "60", "PS2X_HIDDEN_WINDOW": "1920x1080", "VCS_POPULATION_FPS": "0", "VCS_PERF_OVERLAY": "0",
           "PS2X_HW_SCALE": "0", "VCS_UPSCALE_QUALITY": str(quality), "PS2X_HW_MSAA": "2", "PS2X_FSR_LOG": "1", "PS2X_FSR_DUMP": out,
           "PS2X_FSR_NO_JITTER": "1"}
    env.update(extra)
    g = rig.Game.start(save=rig.default_save(), name="fsr_check_" + rhi, port=port, env=env)
    try:
        g.wait_ingame()
        g.set_time(12, 0)
        g.weather(0)
        g.prime()
        g.invincible()
        route = bench_avenue.ROUTE
        x, y, z = cruise.load_route(route)[0][:3]
        g.teleport(x, y, z)
        time.sleep(2)
        g.cmd("upscale fsr%d" % version)  # switched on in the game, after frames at the full size with MSAA
        time.sleep(3)
        s, car = rig.Scm, rig.Scm.LOCAL0
        g.scm(s.op(s.REQUEST_MODEL, s.i(211)) + s.op(s.LOAD_ALL_MODELS_NOW) + s.op(s.CREATE_CAR, s.i(211), s.f(x), s.f(y), s.f(z + 1.0), car)
              + s.op(s.WARP_CHAR_INTO_CAR, s.PLAYER, car) + s.op(s.SET_CAR_PROOFS, car, *([s.i(1)] * 5)))
        time.sleep(2)
        print(g.cmd("cruise start %s 25" % route))
        time.sleep(seconds)
        status = g.cmd("upscale status")
        print(status)
        return status
    finally:
        g.quit()


def measure(out):
    import numpy as np

    def sample(picture, x, y):
        h, w = picture.shape[:2]
        x, y = np.clip(x, 0, w - 1.001), np.clip(y, 0, h - 1.001)
        ix, iy = x.astype(np.int32), y.astype(np.int32)
        fx, fy = (x - ix)[..., None], (y - iy)[..., None]
        return ((picture[iy, ix] * (1 - fx) + picture[iy, ix + 1] * fx) * (1 - fy) +
                (picture[iy + 1, ix] * (1 - fx) + picture[iy + 1, ix + 1] * fx) * fy)

    rows = []
    for now_path in sorted(glob.glob(os.path.join(out, "*_now.raw"))):
        base = now_path[:-len("now.raw")]
        if not (os.path.isfile(base + "then.raw") and os.path.isfile(base + "motion.raw")):
            continue
        w, h = (int(v) for v in os.path.basename(base).split("_")[1].split("x"))
        now, then = (np.fromfile(base + k + ".raw", np.uint8).reshape(h, w, 4)[:, :, :3].astype(np.float32) for k in ("now", "then"))
        mv = np.fromfile(base + "motion.raw", np.float16).reshape(h, w, 2).astype(np.float32)
        mx, my = mv[:, :, 0] * (w / 640.0), mv[:, :, 1] * (h / 448.0)
        yy, xx = np.mgrid[0:h, 0:w].astype(np.float32)
        sx, sy = xx + mx, yy + my
        reach = max(SCALES)  # the same pixels for every scale
        ex, ey = xx + mx * reach, yy + my * reach
        inside = (np.minimum(sx, ex) >= 0) & (np.maximum(sx, ex) < w - 1.001) & (np.minimum(sy, ey) >= 0) & (np.maximum(sy, ey) < h - 1.001)
        errors = [np.abs(sample(then, xx + mx * k, yy + my * k) - now).mean(axis=2)[inside].mean() for k in SCALES]
        speed = np.hypot(mx, my)[inside].mean()
        rows.append((os.path.basename(base), speed, errors))
    return rows


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("out", nargs="?", default=os.path.join(tc.ROOT, "build", "fsr_check"))
    ap.add_argument("--rhi", default="vulkan")
    ap.add_argument("--port", type=int, default=7760)
    ap.add_argument("--quality", type=int, default=1, help="0 Native AA, 1 Quality, 2 Balanced, 3 Performance, 4 Ultra Performance")
    ap.add_argument("--seconds", type=float, default=25.0)
    ap.add_argument("--fsr", type=int, default=3, choices=(3, 4))
    ap.add_argument("--env", action="append", default=[])
    a = ap.parse_args()
    out = os.path.abspath(a.out)
    os.makedirs(out, exist_ok=True)
    for f in glob.glob(os.path.join(out, "*.raw")):
        os.remove(f)
    status = drive(out, a.rhi, a.port, a.quality, a.seconds, a.fsr, dict(e.split("=", 1) for e in a.env))
    rows = measure(out)
    print("%-22s %8s   difference with the vectors times %s" % ("pair", "moved", "  ".join("%5.2f" % k for k in SCALES)))
    for name, speed, errors in rows:
        print("%-22s %5.1f px %38s %s" % (name, speed, "", "  ".join("%5.2f" % e for e in errors)))
    fast = [r for r in rows if r[1] > 1.0]
    right = [r for r in fast if min(range(len(SCALES)), key=lambda k: r[2][k]) == SCALES.index(1.0)]
    clean = " 0 full-size depth buffers left" in status
    print("no depth buffer of the full-size picture left" if clean else "a depth buffer of the full-size picture is still there")
    ok = clean and "FSR" in status and len(fast) >= 5 and len(right) >= 0.9 * len(fast)
    print("%d of %d moving pairs match best with the vectors as they are" % (len(right), len(fast)))
    print("PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
