#!/usr/bin/env python3
"""Shared test/build slots to prevent concurrent hidden game runs from racing on ports/GPU (Master Plan Task 6.5).

    python tools/slots.py --status
    python tools/slots.py game -- python tools/scenes.py capture ...
    from slots import acquire; acquire("game")
"""
import os
import sys
import tempfile
import time

try:
    import fcntl
except ImportError:
    import msvcrt

    class fcntl:  # noqa: N801
        LOCK_EX = 1
        LOCK_NB = 2

        @staticmethod
        def flock(f, _flags):
            f.seek(0)
            msvcrt.locking(f.fileno(), msvcrt.LK_NBLCK, 1)

DIR = os.environ.get(
    "VCS_SLOT_DIR",
    os.path.join(tempfile.gettempdir(), "vcs_slots") if os.name == "nt" else "/tmp/vcs_slots",
)
DEFAULT = {"game": 1, "build": 1}
_held = []


def count(kind: str) -> int:
    env = os.environ.get(f"VCS_{kind.upper()}_SLOTS")
    if env and env.isdigit() and int(env) > 0:
        return int(env)
    return DEFAULT.get(kind, 1)


def acquire(kind: str, n: int | None = None, quiet: bool = False):
    if os.environ.get("VCS_NO_SLOT") == "1":
        return None
    n = n or count(kind)
    os.makedirs(DIR, exist_ok=True)
    start = time.time()
    last = 0.0
    while True:
        for i in range(n):
            path = os.path.join(DIR, f"{kind}.{i}")
            f = open(path, "a+")
            try:
                fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except OSError:
                f.close()
                continue
            f.seek(0)
            f.truncate()
            f.write(f"{os.getpid()} {' '.join(sys.argv)[:200]}\n")
            f.flush()
            _held.append(f)
            if not quiet and time.time() - start > 2:
                print(f"[slots] acquired {kind} slot {i} after {time.time() - start:.0f}s", file=sys.stderr)
            return f
        if not quiet and time.time() - last > 30:
            print(f"[slots] waiting for free {kind} slot ({n} max; VCS_NO_SLOT=1 bypasses)", file=sys.stderr)
            last = time.time()
        time.sleep(0.5)


def release(f) -> None:
    if f is None:
        return
    try:
        if f in _held:
            _held.remove(f)
    except ValueError:
        pass
    try:
        if os.name == "nt":
            f.seek(0)
            msvcrt.locking(f.fileno(), msvcrt.LK_UNLCK, 1)
    except OSError:
        pass
    try:
        f.close()
    except OSError:
        pass


def status() -> None:
    if not os.path.isdir(DIR):
        print("no slots created yet")
        return
    for name in sorted(os.listdir(DIR)):
        path = os.path.join(DIR, name)
        with open(path, "a+") as f:
            try:
                fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
                state = "free"
            except OSError:
                f.seek(0)
                state = "HELD " + f.read().strip()[:160]
        print(f"{name:<10} {state}")


if __name__ == "__main__":
    a = sys.argv[1:]
    if a and a[0] == "--status":
        status()
        sys.exit(0)
    if len(a) < 3 or "--" not in a:
        print(__doc__)
        sys.exit(2)
    k = a.index("--")
    kind = a[0]
    n = int(a[2]) if len(a) > 2 and a[1] == "-n" else None
    acquire(kind, n)
    os.execvp(a[k + 1], a[k + 1:])
