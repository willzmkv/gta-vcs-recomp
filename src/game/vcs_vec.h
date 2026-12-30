// Vectors and axes for a ped's bones; no game state here (tests/test_crouch_motion.cpp).
#pragma once

#include <cmath>

namespace vcs::ped
{
    struct Vec
    {
        float x = 0, y = 0, z = 0;
    };
    inline Vec operator+(Vec a, Vec b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
    inline Vec operator-(Vec a, Vec b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
    inline Vec operator*(Vec a, float s) { return {a.x * s, a.y * s, a.z * s}; }
    inline float dot(Vec a, Vec b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
    inline Vec cross(Vec a, Vec b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
    inline float length(Vec a) { return std::sqrt(dot(a, a)); }
    inline Vec unit(Vec a, Vec otherwise)
    {
        const float n = length(a);
        return n > 1e-4f ? a * (1.0f / n) : otherwise;
    }
    inline Vec turned(Vec v, Vec axis, float angle) // Rodrigues
    {
        const float c = std::cos(angle), s = std::sin(angle);
        return v * c + cross(axis, v) * s + axis * (dot(axis, v) * (1.0f - c));
    }
    struct Basis
    {
        Vec right{1, 0, 0}, up{0, 1, 0}, at{0, 0, 1};
        Vec out(Vec v) const { return right * v.x + up * v.y + at * v.z; } // from its space to the parent's
        Vec in(Vec v) const { return {dot(v, right), dot(v, up), dot(v, at)}; }
    };
}
