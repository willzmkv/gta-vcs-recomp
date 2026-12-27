#!/usr/bin/env python3
"""A small, blurred black-and-white drawing (a texture) made into smooth curves, standard library only.

    curves = trace(alpha)                       closed Bezier outlines, in the drawing's pixels
    write_svg(path, curves, w, h, sx, sy)       as an SVG
    distance_rows(curves, w, h, sx, sy, reach)  as a distance field: 0.5 on the outline, 1 `reach` pixels inside it, 0
                                                outside; a shader cuts it at 0.5 and gets a sharp edge at any size

trace() first averages the drawing along its own lines (the direction comes from the gradients around each point: a
structure tensor), which joins the steps and beads of leaves one pixel wide without closing the gaps between them. It then
follows the outline between the pixels and fits curves to it (Schneider's method), with corners where the outline turns.
"""
import math

SCALE = 4  # samples per pixel of the enlarged drawing the outline is followed on


def cubic(size, target):
    """For each target sample: its four source samples (clamped) and Catmull-Rom weights."""
    out = []
    for i in range(target):
        x = (i + 0.5) * size / target - 0.5
        b = math.floor(x)
        t = x - b
        out.append(tuple(min(size - 1, max(0, b + k - 1)) for k in range(4)) +
                   (-0.5 * t + t * t - 0.5 * t ** 3, 1 - 2.5 * t * t + 1.5 * t ** 3,
                    0.5 * t + 2 * t * t - 1.5 * t ** 3, -0.5 * t * t + 0.5 * t ** 3))
    return out


def enlarge(rows, width, height):
    across, down = cubic(len(rows[0]), width), cubic(len(rows), height)
    wide = [[r[a] * p + r[b] * q + r[c] * s + r[d] * t for a, b, c, d, p, q, s, t in across] for r in rows]
    return [[w * p + x * q + y * s + z * t for w, x, y, z in zip(wide[a], wide[b], wide[c], wide[d])]
            for a, b, c, d, p, q, s, t in down]


def blur(rows, sigma):
    n = max(1, math.ceil(sigma * 2.5))
    k = [math.exp(-i * i / (2 * sigma * sigma)) for i in range(-n, n + 1)]
    total = sum(k)
    k = [v / total for v in k]

    def lines(src):
        out = []
        for r in src:
            p = [r[0]] * n + list(r) + [r[-1]] * n
            out.append([sum(map(float.__mul__, k, p[i:i + 2 * n + 1])) for i in range(len(r))])
        return out
    return [list(c) for c in zip(*lines([list(c) for c in zip(*lines(rows))]))]


def along_lines(rows, big, reach=2.6, passes=2):
    """`big` (rows enlarged SCALE times) averaged along the drawing's lines, `reach` source pixels to each side."""
    h, w = len(rows), len(rows[0])
    xx, xy, yy = ([[0.0] * w for _ in range(h)] for _ in range(3))
    for y in range(h):
        a, b, c = rows[max(0, y - 1)], rows[y], rows[min(h - 1, y + 1)]
        for x in range(w):
            l, r = max(0, x - 1), min(w - 1, x + 1)
            gx = (a[r] - a[l]) + 2 * (b[r] - b[l]) + (c[r] - c[l])
            gy = (c[l] - a[l]) + 2 * (c[x] - a[x]) + (c[r] - a[r])
            xx[y][x], xy[y][x], yy[y][x] = gx * gx, gx * gy, gy * gy
    xx, xy, yy = blur(xx, 1.6), blur(xy, 1.6), blur(yy, 1.6)
    bh, bw = len(big), len(big[0])
    steps = [s * reach / 4 for s in (-4, -3, -2, -1, 1, 2, 3, 4)]
    weights = [math.exp(-2.0 * (s / reach) ** 2) for s in steps]
    for _ in range(passes):
        out = [list(r) for r in big]
        for y in range(h):
            for x in range(w):
                p, q, r = xx[y][x], xy[y][x], yy[y][x]
                if p + r < 1e-3:
                    continue  # flat here
                spread = math.sqrt((p - r) ** 2 + 4 * q * q)
                sure = spread / (p + r)  # 1: one clear direction, 0: none (a corner, noise)
                angle = 0.5 * math.atan2(2 * q, p - r) + math.pi / 2
                dx, dy = math.cos(angle) * SCALE, math.sin(angle) * SCALE
                taps = [(dx * s, dy * s, k * sure) for s, k in zip(steps, weights)]
                total = 1 + sum(t[2] for t in taps)
                for by in range(y * SCALE, (y + 1) * SCALE):
                    for bx in range(x * SCALE, (x + 1) * SCALE):
                        v = big[by][bx]
                        for ox, oy, k in taps:
                            fx, fy = min(bw - 1.001, max(0.0, bx + ox)), min(bh - 1.001, max(0.0, by + oy))
                            ix, iy = int(fx), int(fy)
                            fx -= ix
                            r0, r1 = big[iy], big[iy + 1]
                            top = r0[ix] + (r0[ix + 1] - r0[ix]) * fx
                            v += k * (top + (r1[ix] + (r1[ix + 1] - r1[ix]) * fx - top) * (fy - iy))
                        out[by][bx] = v / total
        big = out
    return big


def outlines(field):
    """The closed lines where the field crosses 0 (marching squares, placed between the samples), as point lists."""
    h, w = len(field), len(field[0])
    after = {}

    def across(x, y):  # on the edge (x, y) - (x + 1, y)
        a, b = field[y][x], field[y][x + 1]
        return (x + a / (a - b), float(y))

    def down(x, y):
        a, b = field[y][x], field[y + 1][x]
        return (float(x), y + a / (a - b))
    for y in range(h - 1):
        r0, r1 = field[y], field[y + 1]
        for x in range(w - 1):
            case = (r0[x] > 0) | (r0[x + 1] > 0) << 1 | (r1[x + 1] > 0) << 2 | (r1[x] > 0) << 3
            if case in (0, 15):
                continue
            t, r, b, l = (0, x, y), (1, x + 1, y), (0, x, y + 1), (1, x, y)
            middle = case in (5, 10) and r0[x] + r0[x + 1] + r1[x] + r1[x + 1] > 0
            for p, q in {1: [(l, t)], 2: [(t, r)], 3: [(l, r)], 4: [(r, b)], 6: [(t, b)], 7: [(l, b)], 8: [(b, l)],
                         9: [(b, t)], 11: [(b, r)], 12: [(r, l)], 13: [(r, t)], 14: [(t, l)],
                         5: [(r, t), (l, b)] if middle else [(l, t), (r, b)],
                         10: [(t, l), (b, r)] if middle else [(t, r), (b, l)]}[case]:
                after[p] = q
    out = []
    while after:
        first, at = after.popitem()
        line = [first]
        while at != first:
            line.append(at)
            at = after.pop(at)
        out.append([across(x, y) if kind == 0 else down(x, y) for kind, x, y in line])
    return out


def area(points):
    return 0.5 * sum(a[0] * b[1] - b[0] * a[1] for a, b in zip(points, points[1:] + points[:1]))


def resample(points, step):
    """A closed line with its points evenly `step` apart."""
    out, left = [], 0.0
    for a, b in zip(points, points[1:] + points[:1]):
        length = math.dist(a, b)
        while left < length:
            t = left / length
            out.append((a[0] + (b[0] - a[0]) * t, a[1] + (b[1] - a[1]) * t))
            left += step
        left -= length
    return out


def corners(points, reach, degrees):
    """Where a closed line turns by more than `degrees` within `reach` points to each side, sharpest points only."""
    n = len(points)
    turn = []
    for i in range(n):
        (ax, ay), (bx, by), (cx, cy) = points[i - reach], points[i], points[(i + reach) % n]
        turn.append(abs(math.atan2((bx - ax) * (cy - by) - (by - ay) * (cx - bx), (bx - ax) * (cx - bx) + (by - ay) * (cy - by))))
    # averaged, so that a rounded tip's corner lands on its middle
    turn = [sum(turn[(i + k) % n] * (reach + 1 - abs(k)) for k in range(-reach, reach + 1)) / (reach + 1) ** 2 for i in range(n)]
    limit = math.radians(degrees)
    return [i for i in range(n) if turn[i] > limit and
            all(turn[i] > turn[(i + k) % n] or (turn[i] == turn[(i + k) % n] and k > 0) for k in range(-reach, reach + 1) if k)]


def unit(x, y):
    length = math.hypot(x, y) or 1.0
    return (x / length, y / length)


def at(c, t):
    s = 1 - t
    a, b, d, e = s * s * s, 3 * s * s * t, 3 * s * t * t, t * t * t
    return (a * c[0][0] + b * c[1][0] + d * c[2][0] + e * c[3][0], a * c[0][1] + b * c[1][1] + d * c[2][1] + e * c[3][1])


def fit(points, start, end, tolerance):
    """Bezier curves through a line of points; start / end: the directions it leaves and arrives in (Schneider 1990)."""
    first, last = points[0], points[-1]
    chord = math.dist(first, last)
    if len(points) < 3:
        k = chord / 3
        return [(first, (first[0] + start[0] * k, first[1] + start[1] * k), (last[0] + end[0] * k, last[1] + end[1] * k), last)]
    u = [0.0]
    for a, b in zip(points, points[1:]):
        u.append(u[-1] + math.dist(a, b))
    length = u[-1]
    u = [v / length for v in u]
    worst, split = 0.0, len(points) // 2
    for attempt in range(4):
        c00 = c01 = c11 = x0 = x1 = 0.0
        for (px, py), t in zip(points, u):
            s = 1 - t
            b0, b1, b2, b3 = s * s * s, 3 * s * s * t, 3 * s * t * t, t * t * t
            ax, ay, bx, by = start[0] * b1, start[1] * b1, end[0] * b2, end[1] * b2
            rx = px - (first[0] * (b0 + b1) + last[0] * (b2 + b3))
            ry = py - (first[1] * (b0 + b1) + last[1] * (b2 + b3))
            c00 += ax * ax + ay * ay
            c01 += ax * bx + ay * by
            c11 += bx * bx + by * by
            x0 += ax * rx + ay * ry
            x1 += bx * rx + by * ry
        det = c00 * c11 - c01 * c01
        k0 = (x0 * c11 - x1 * c01) / det if abs(det) > 1e-12 else 0
        k1 = (c00 * x1 - c01 * x0) / det if abs(det) > 1e-12 else 0
        if not (length * 0.02 < k0 < length and length * 0.02 < k1 < length):
            k0 = k1 = chord / 3
        c = (first, (first[0] + start[0] * k0, first[1] + start[1] * k0), (last[0] + end[0] * k1, last[1] + end[1] * k1), last)
        worst = 0.0
        for i in range(1, len(points) - 1):
            q = at(c, u[i])
            d = math.dist(q, points[i])
            if d > worst:
                worst, split = d, i
        if worst <= tolerance:
            return [c]
        if attempt == 3 or worst > tolerance * 5:
            break
        for i in range(1, len(points) - 1):  # each point's nearest place on the curve, by one Newton step
            t = u[i]
            s = 1 - t
            q = at(c, t)
            d1 = [3 * (s * s * (c[1][k] - c[0][k]) + 2 * s * t * (c[2][k] - c[1][k]) + t * t * (c[3][k] - c[2][k])) for k in (0, 1)]
            d2 = [6 * (s * (c[2][k] - 2 * c[1][k] + c[0][k]) + t * (c[3][k] - 2 * c[2][k] + c[1][k])) for k in (0, 1)]
            ex, ey = q[0] - points[i][0], q[1] - points[i][1]
            below = d1[0] ** 2 + d1[1] ** 2 + ex * d2[0] + ey * d2[1]
            if abs(below) > 1e-9:
                u[i] = min(1.0, max(0.0, t - (ex * d1[0] + ey * d1[1]) / below))
    split = min(len(points) - 2, max(1, split))
    a, b = points[max(0, split - 2)], points[min(len(points) - 1, split + 2)]
    middle = unit(a[0] - b[0], a[1] - b[1])
    return fit(points[:split + 1], start, middle, tolerance) + fit(points[split:], (-middle[0], -middle[1]), end, tolerance)


def trace(alpha, tolerance=0.16, smallest=6.0):
    """alpha (rows of 0..1) -> closed outlines, each a list of Bezier curves in the drawing's pixels. smallest: the area,
    in pixels, below which a speck or hole is dropped."""
    pad = 3  # the drawing runs on past its borders, so that they cut it instead of closing it
    wide = [[r[0]] * pad + list(r) + [r[-1]] * pad for r in alpha]
    wide = [wide[0]] * pad + wide + [wide[-1]] * pad
    h, w = len(wide), len(wide[0])
    big = along_lines(wide, enlarge(wide, w * SCALE, h * SCALE))
    # inside or outside is judged against the surroundings: a faint leaf on the plain ground stays, and so does a thin gap
    # in the dark
    near = enlarge(blur(wide, 1.8), w * SCALE, h * SCALE)
    field = [[v - (0.23 + 0.54 * m) for v, m in zip(r, n)] for r, n in zip(big, near)]
    for r in field:
        r[0] = r[-1] = -1.0
    field[0] = [-1.0] * len(field[0])
    field[-1] = [-1.0] * len(field[-1])
    out = []
    for line in outlines(field):
        if abs(area(line)) < smallest * SCALE * SCALE:
            continue
        points = resample(line, 1.0)
        for _ in range(2):
            points = [((a[0] + 2 * b[0] + c[0]) / 4, (a[1] + 2 * b[1] + c[1]) / 4)
                      for a, b, c in zip(points[-1:] + points[:-1], points, points[1:] + points[:1])]
        points = [((x + 0.5) / SCALE - pad, (y + 0.5) / SCALE - pad) for x, y in points]
        breaks = corners(points, 5, 58) or [0]
        curves = []
        for i, j in zip(breaks, breaks[1:] + [breaks[0] + len(points)]):
            part = [points[k % len(points)] for k in range(i, j + 1)]
            k = min(3, len(part) - 1)
            if len(breaks) == 1 and breaks == [0]:  # no corner: the same direction through where it closes
                s = unit(points[1][0] - points[-1][0], points[1][1] - points[-1][1])
                e = (-s[0], -s[1])
            else:
                s = unit(part[k][0] - part[0][0], part[k][1] - part[0][1])
                e = unit(part[-1 - k][0] - part[-1][0], part[-1 - k][1] - part[-1][1])
            curves += fit(part, s, e, tolerance)
        out.append(curves)
    return out


def write_svg(path, shapes, width, height, sx, sy):
    def p(v):
        return "%.2f %.2f" % (v[0] * sx, v[1] * sy)
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write('<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 %d %d">\n<path fill-rule="evenodd" d="' % (width, height))
        f.write("\n".join("M" + p(s[0][0]) + "".join("C%s %s %s" % (p(c[1]), p(c[2]), p(c[3])) for c in s) + "Z" for s in shapes))
        f.write('"/>\n</svg>\n')


def distance_rows(shapes, width, height, sx, sy, reach):
    """Rows of bytes: 128 on the outline, 255 `reach` pixels inside it, 0 as far outside."""
    segments = []
    for s in shapes:
        for c in s:
            c = [(x * sx, y * sy) for x, y in c]
            n = max(1, min(24, math.ceil((math.dist(c[0], c[1]) + math.dist(c[1], c[2]) + math.dist(c[2], c[3])) / 5)))
            line = [at(c, i / n) for i in range(n + 1)]
            segments += zip(line, line[1:])
    crossings = [[] for _ in range(height)]
    near = [[reach * reach] * width for _ in range(height)]
    for (ax, ay), (bx, by) in segments:
        dx, dy = bx - ax, by - ay
        if dy:
            top, bottom = (ay, by) if ay < by else (by, ay)
            for y in range(max(0, math.ceil(top - 0.5)), min(height, math.ceil(bottom - 0.5))):
                crossings[y].append(ax + (y + 0.5 - ay) / dy * dx)
        inv = 1 / ((dx * dx + dy * dy) or 1.0)
        x0, x1 = max(0, int(min(ax, bx) - reach)), min(width, int(max(ax, bx) + reach) + 1)
        for y in range(max(0, int(min(ay, by) - reach)), min(height, int(max(ay, by) + reach) + 1)):
            row, py = near[y], y + 0.5 - ay
            for x in range(x0, x1):
                px = x + 0.5 - ax
                t = (px * dx + py * dy) * inv
                t = 0.0 if t < 0 else 1.0 if t > 1 else t
                qx, qy = px - dx * t, py - dy * t
                d = qx * qx + qy * qy
                if d < row[x]:
                    row[x] = d
    out = []
    for y in range(height):
        sign = [-1] * width
        cross = sorted(crossings[y])
        for a, b in zip(cross[::2], cross[1::2]):
            a, b = min(width, max(0, math.ceil(a - 0.5))), min(width, max(0, math.ceil(b - 0.5)))
            sign[a:b] = [1] * (b - a)
        out.append(bytes(min(255, max(0, round(127.5 + 127.5 * s * math.sqrt(d) / reach))) for s, d in zip(sign, near[y])))
    return out
