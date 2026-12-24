// [gta-recomp] Where the picture's pixels were a frame ago, for FSR 3.1 / 4.1 (rhi::Device::temporalUpscale;
// docs/NATIVE_RENDERER.md, "FSR 3.1 and 4.1"). The game never says how it moves things, but every native draw carries the
// matrix that takes its vertices to the window, so two frames' draws tell:
//   - the camera: for a mesh of the static world, prev * inverse(cur) takes a window position of this frame to the last
//     one's. The answer most of them agree on is the camera's (Camera::estimate);
//   - the movers: a mesh that stays on the GPU (a car's body, an object) is found again in the last frame by its content,
//     one skinned on the CPU (a ped: other vertices each frame) by its texture coordinates, which its animation never
//     changes - the nearest to where the camera alone would have put it (match). What the emulated VU1 draws (car paint
//     and its reflection) comes as triangles already in the window: the depth gives the distance back, S/Q and T/Q the
//     texture coordinates.
// CPU only, no graphics API: the renderer (gs_hw.cpp) draws the vectors from these.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace gstemporal
{
    struct Vec4
    {
        double x = 0, y = 0, z = 0, w = 0;
    };

    // columns, as the vertex programs' matrices: M * p = c[0] * x + c[1] * y + c[2] * z + c[3] * w
    struct Mat
    {
        Vec4 c[4];
        Vec4 mul(double x, double y, double z, double w) const
        {
            return {c[0].x * x + c[1].x * y + c[2].x * z + c[3].x * w, c[0].y * x + c[1].y * y + c[2].y * z + c[3].y * w,
                    c[0].z * x + c[1].z * y + c[2].z * z + c[3].z * w, c[0].w * x + c[1].w * y + c[2].w * z + c[3].w * w};
        }
        Vec4 mul(const Vec4 &v) const { return mul(v.x, v.y, v.z, v.w); }
        Mat mul(const Mat &b) const
        {
            Mat r;
            for (int i = 0; i < 4; ++i)
                r.c[i] = mul(b.c[i]);
            return r;
        }
        void store(float out[16]) const
        {
            for (int i = 0; i < 4; ++i)
            {
                out[i * 4 + 0] = static_cast<float>(c[i].x);
                out[i * 4 + 1] = static_cast<float>(c[i].y);
                out[i * 4 + 2] = static_cast<float>(c[i].z);
                out[i * 4 + 3] = static_cast<float>(c[i].w);
            }
        }
    };

    // A native draw's window matrix (its constants 0-15) with the GS's XYOFFSET (124, 125) taken off and the depth as the
    // depth buffer holds it (126): x / w, y / w in PS2 pixels, z / w 0..1.
    inline Mat windowMatrix(const float *constants)
    {
        Mat m;
        for (int i = 0; i < 4; ++i)
        {
            const float *v = constants + i * 4;
            m.c[i] = {v[0] - double(constants[124]) * v[3], v[1] - double(constants[125]) * v[3], v[2] * double(constants[126]), v[3]};
        }
        return m;
    }

    inline bool invert(const Mat &in, Mat &out)
    {
        double a[4][8];
        for (int c = 0; c < 4; ++c)
        {
            const double v[4] = {in.c[c].x, in.c[c].y, in.c[c].z, in.c[c].w};
            for (int r = 0; r < 4; ++r)
            {
                a[r][c] = v[r];
                a[r][c + 4] = r == c ? 1.0 : 0.0;
            }
        }
        double scale[4]; // rows of very different sizes (pixels, a depth of 0..1): pivots compared relative to their row
        for (int r = 0; r < 4; ++r)
        {
            scale[r] = std::max({std::fabs(a[r][0]), std::fabs(a[r][1]), std::fabs(a[r][2]), std::fabs(a[r][3])});
            if (!(scale[r] > 0.0))
                return false;
        }
        for (int i = 0; i < 4; ++i)
        {
            int p = i;
            for (int r = i + 1; r < 4; ++r)
                if (std::fabs(a[r][i]) / scale[r] > std::fabs(a[p][i]) / scale[p])
                    p = r;
            if (!(std::fabs(a[p][i]) / scale[p] > 1e-13))
                return false;
            if (p != i)
            {
                std::swap(scale[p], scale[i]);
                for (int c = 0; c < 8; ++c)
                    std::swap(a[p][c], a[i][c]);
            }
            const double inv = 1.0 / a[i][i];
            for (int c = 0; c < 8; ++c)
                a[i][c] *= inv;
            for (int r = 0; r < 4; ++r)
                if (r != i && a[r][i] != 0.0)
                {
                    const double k = a[r][i];
                    for (int c = 0; c < 8; ++c)
                        a[r][c] -= k * a[i][c];
                }
        }
        for (int c = 0; c < 4; ++c)
            out.c[c] = {a[0][c + 4], a[1][c + 4], a[2][c + 4], a[3][c + 4]};
        return true;
    }

    // The view a window matrix looks through: depth = a + b / w (w: the distance along the view, metres). In game a is
    // 0.00062 and b 0.0069. The angle only from a matrix without a scale of its own (a lit model's; the world's meshes are
    // stored squeezed, each axis by its own factor).
    struct View
    {
        double a = 0, b = 0, fovY = 1.0;
        bool valid = false;
        double depthAt(double w) const { return a + b / w; }
    };
    inline View viewOf(const Mat &m, double halfHeight)
    {
        View v;
        const double wx = m.c[0].w, wy = m.c[1].w, wz = m.c[2].w, ww = wx * wx + wy * wy + wz * wz;
        if (!(ww > 0.0))
            return v;
        v.a = (m.c[0].z * wx + m.c[1].z * wy + m.c[2].z * wz) / ww;
        v.b = m.c[3].z - v.a * m.c[3].w;
        // the y row without its part along the view direction (the picture's centre): focal length in pixels
        const double k = (m.c[0].y * wx + m.c[1].y * wy + m.c[2].y * wz) / ww;
        const double fx = m.c[0].y - k * wx, fy = m.c[1].y - k * wy, fz = m.c[2].y - k * wz;
        const double focal = std::sqrt((fx * fx + fy * fy + fz * fz) / ww);
        if (!(v.b > 0.0) || !(focal > 0.0))
            return v;
        v.fovY = 2.0 * std::atan(halfHeight / focal);
        v.valid = true;
        return v;
    }

    struct WorldDraw // a static world mesh drawn this frame
    {
        uint64_t key = 0;
        Mat m;
    };

    struct Camera
    {
        bool valid = false;
        bool cut = false;      // another view altogether: nothing of the last picture is in this one
        Mat toPrev;            // window position (x, y, depth, 1) now -> then
        View view;
        uint32_t candidates = 0, agreeing = 0;
        double moved = 0.0;    // the furthest of the test points, PS2 pixels

        static Camera estimate(const std::vector<WorldDraw> &cur, const std::vector<WorldDraw> &prev)
        {
            Camera r;
            if (cur.empty() || prev.empty())
                return r;
            // the meshes drawn once in each frame
            std::unordered_map<uint64_t, std::pair<const WorldDraw *, uint32_t>> then;
            then.reserve(prev.size() * 2u);
            for (const WorldDraw &d : prev)
            {
                auto &e = then[d.key];
                e.first = &d;
                ++e.second;
            }
            std::unordered_map<uint64_t, uint32_t> now;
            now.reserve(cur.size() * 2u);
            for (const WorldDraw &d : cur)
                ++now[d.key];
            std::vector<std::pair<const WorldDraw *, const WorldDraw *>> pairs;
            for (const WorldDraw &d : cur)
                if (auto it = then.find(d.key); it != then.end() && it->second.second == 1u && now[d.key] == 1u)
                    pairs.push_back({&d, it->second.first});
            constexpr size_t kMost = 48;
            const size_t step = std::max<size_t>(1u, (pairs.size() + kMost - 1u) / kMost);
            constexpr int kPoints = 10; // the corners and the middle, near and far
            struct Try
            {
                Mat m;
                std::array<double, kPoints * 2> at{};
            };
            std::vector<Try> tries;
            Vec4 test[kPoints];
            for (size_t i = 0; i < pairs.size(); i += step)
            {
                Mat inv;
                if (!invert(pairs[i].first->m, inv))
                    continue;
                if (!r.view.valid)
                {
                    r.view = viewOf(pairs[i].first->m, 224.0);
                    if (!r.view.valid)
                        continue;
                    const double xs[5] = {320, 32, 608, 32, 608}, ys[5] = {224, 32, 32, 416, 416};
                    for (int p = 0; p < kPoints; ++p)
                    {
                        test[p] = {xs[p % 5], ys[p % 5], r.view.depthAt(p < 5 ? 8.0 : 200.0), 1.0};
                    }
                }
                Try t;
                t.m = pairs[i].second->m.mul(inv);
                bool ok = true;
                for (int p = 0; p < kPoints && ok; ++p)
                {
                    const Vec4 v = t.m.mul(test[p]);
                    ok = std::fabs(v.w) > 1e-9 && std::isfinite(v.x) && std::isfinite(v.y);
                    // behind the camera then (a cut): far away
                    t.at[p * 2] = !ok ? 0.0 : v.w > 0.0 ? std::clamp(v.x / v.w, -1e5, 1e5) : 1e5;
                    t.at[p * 2 + 1] = !ok ? 0.0 : v.w > 0.0 ? std::clamp(v.y / v.w, -1e5, 1e5) : 1e5;
                }
                if (ok)
                    tries.push_back(t);
            }
            r.candidates = static_cast<uint32_t>(tries.size());
            if (tries.empty())
                return r; // (one or two, a small room: better than no history at all)
            std::array<double, kPoints * 2> middle{};
            std::vector<double> v(tries.size());
            for (int k = 0; k < kPoints * 2; ++k)
            {
                for (size_t i = 0; i < tries.size(); ++i)
                    v[i] = tries[i].at[k];
                std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(v.size() / 2), v.end());
                middle[k] = v[v.size() / 2];
            }
            double best = 1e30;
            for (const Try &t : tries)
            {
                double d = 0.0;
                for (int k = 0; k < kPoints * 2; ++k)
                    d = std::max(d, std::fabs(t.at[k] - middle[k]));
                r.agreeing += d < 0.5 ? 1u : 0u;
                if (d < best)
                {
                    best = d;
                    r.toPrev = t.m;
                }
            }
            for (int p = 0; p < kPoints; ++p)
                r.moved = std::max(r.moved, std::hypot(middle[p * 2] - test[p].x, middle[p * 2 + 1] - test[p].y));
            r.valid = best < 2.0;
            r.cut = std::hypot(middle[10] - 320.0, middle[11] - 224.0) > 320.0; // the far middle point left the picture
            return r;
        }
    };

    // four of a mesh's vertices
    struct Samples
    {
        float p[4][3] = {};
    };

    // a draw that may move by itself
    struct Mover
    {
        uint64_t key = 0;
        uint32_t draw = 0;  // the frame's native draw
        uint32_t first = 0, count = 0; // its vertices in the frame's positions; a mesh on the GPU: kRigid
        static constexpr uint32_t kRigid = ~0u;
        bool lit = false; // a lit model's (its matrix is rigid; 48-byte vertices), not one of the world's (32)
        Mat m;
        Vec4 at[2];         // two of its points in the window: x, y, w (z unused)
        bool plain = false; // from the emulated VU1: triangles, `m` = fromWindow's
        float uv[4] = {};   // plain: the first vertex's texture coordinates and all of them together
    };

    // FNV-like over the texture coordinates (bytes 12..23 of each 48 byte vertex): what the mesh is, however it is posed
    inline uint64_t litKey(const uint8_t *vertices, uint32_t count, uint64_t texture)
    {
        uint64_t h = 0xCBF29CE484222325ull ^ (texture * 0x9E3779B97F4A7C15ull) ^ count;
        for (uint32_t i = 0; i < count; ++i)
        {
            uint64_t a;
            uint32_t b;
            std::memcpy(&a, vertices + size_t(i) * 48u + 12u, 8);
            std::memcpy(&b, vertices + size_t(i) * 48u + 20u, 4);
            h = (h ^ a) * 0xFF51AFD7ED558CCDull;
            h = (h ^ (h >> 29) ^ b) * 0xC4CEB9FE1A85EC53ull;
        }
        return h ^ (h >> 32);
    }

    // For triangles already in the window: their vertices as (x * w, y * w, w), which this takes back there
    inline Mat fromWindow(const View &v)
    {
        Mat m;
        m.c[0] = {1, 0, 0, 0};
        m.c[1] = {0, 1, 0, 0};
        m.c[2] = {0, 0, v.a, 1};
        m.c[3] = {0, 0, v.b, 0};
        return m;
    }

    inline Vec4 windowPoint(const Mat &m, const float *p)
    {
        const Vec4 v = m.mul(p[0], p[1], p[2], 1.0);
        const double w = std::fabs(v.w) > 1e-6 ? v.w : 1e-6;
        return {v.x / w, v.y / w, v.z / w, v.w};
    }

    // For each mover of this frame the one of the last frame it was (-1: none): the same mesh, the nearest to where the
    // camera's move alone puts it; each used once.
    inline void match(const std::vector<Mover> &cur, const std::vector<Mover> &prev, const Mat &toPrev, std::vector<int32_t> &out)
    {
        out.assign(cur.size(), -1);
        // the last frame's by key: a table of chains (thousands every frame: no node allocations)
        constexpr uint32_t kNone = ~0u;
        uint32_t size = 64u;
        while (size < prev.size() * 2u)
            size *= 2u;
        static thread_local std::vector<uint32_t> head, next;
        head.assign(size, kNone);
        next.resize(prev.size());
        auto slot = [size](uint64_t key) { return static_cast<uint32_t>((key * 0x9E3779B97F4A7C15ull) >> 32) & (size - 1u); };
        for (uint32_t i = static_cast<uint32_t>(prev.size()); i-- > 0u;)
        {
            uint32_t &h = head[slot(prev[i].key)];
            next[i] = h;
            h = i;
        }
        struct Pair
        {
            double d;
            uint32_t c, p;
        };
        std::vector<Pair> pairs;
        std::vector<uint8_t> used(prev.size(), 0u);
        for (uint32_t i = 0; i < cur.size(); ++i)
        {
            uint32_t a = head[slot(cur[i].key)];
            while (a != kNone && prev[a].key != cur[i].key)
                a = next[a];
            if (a == kNone)
                continue;
            Vec4 want[2];
            for (int k = 0; k < 2; ++k)
            {
                const Vec4 &v = cur[i].at[k];
                // (x, y, z, 1) of the window times w: the homogeneous point
                const Vec4 h = toPrev.mul(v.x * v.w, v.y * v.w, v.z * v.w, v.w);
                const double w = std::fabs(h.w) > 1e-6 ? h.w : 1e-6;
                want[k] = {h.x / w, h.y / w, 0.0, h.w};
            }
            for (; a != kNone; a = next[a])
            {
                const Mover &p = prev[a];
                if (p.key != cur[i].key || p.count != cur[i].count || used[a])
                    continue;
                if (cur[i].plain)
                {
                    double off = 0.0; // (another part with the same texture; the coordinates come back with the GS's rounding)
                    for (int k = 0; k < 4; ++k)
                        off = std::max(off, std::fabs(double(p.uv[k]) - cur[i].uv[k]));
                    if (!(off < 0.01))
                        continue;
                }
                double d = 0.0;
                for (int k = 0; k < 2; ++k) // metres apart, about (440 pixels a metre at a metre: 70 degrees across)
                {
                    const double w = std::max(0.1, std::fabs(want[k].w));
                    d = std::max(d, std::hypot(p.at[k].x - want[k].x, p.at[k].y - want[k].y) * w / 440.0 + std::fabs(p.at[k].w - want[k].w));
                }
                if (d < 1e-3) // where the camera alone puts it: the static world, no need to compare
                {
                    out[i] = static_cast<int32_t>(a);
                    used[a] = 1u;
                    break;
                }
                if (d < 5.0) // (further in a frame: another one of its kind)
                    pairs.push_back({d, i, a});
            }
        }
        std::sort(pairs.begin(), pairs.end(), [](const Pair &l, const Pair &r) { return l.d < r.d; });
        for (const Pair &p : pairs)
            if (out[p.c] < 0 && !used[p.p])
            {
                out[p.c] = static_cast<int32_t>(p.p);
                used[p.p] = 1u;
            }
    }

    inline float halton(uint32_t index, uint32_t base) // index from 1
    {
        float f = 1.0f, r = 0.0f;
        for (; index; index /= base)
        {
            f /= static_cast<float>(base);
            r += f * static_cast<float>(index % base);
        }
        return r;
    }
}
