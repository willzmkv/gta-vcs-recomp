#pragma once

#include "game/vcs_vec.h"

#include <algorithm>
#include <array>
#include <cmath>

// Walking and rolling while crouched. The game has the crouched pose and no movement for it: the steps are worked out
// here, no animation file is needed (the Liberty City Stories port's crouch_motion.h; its constants were tuned with the user). Metres and seconds; in the ped's space x is right, y forward, z up.
namespace vcs::crouch {

using ped::Basis;
using ped::Vec;

constexpr float kPi = 3.14159265f;
// The pace, the step and the poses follow San Andreas' (studied, worked out anew as the few numbers below).
constexpr float kForward = 3.74f, kBackward = 1.85f; // at full stick
constexpr float kRollTime = 0.93f, kRollLength = 2.8f;
constexpr float kHipsHigh = 0.8f;                                  // the pelvis over the ground: a low run, not a squat
constexpr float kReach = 0.5f;                                     // a foot on the ground, before or behind the hip, at most
inline float cycleOf(float walk) { // seconds for both feet once; slower steps are shorter and rarer
    return (walk < 0 ? 1.0f : 0.733f) / (0.45f + 0.55f * std::fabs(walk));
}
inline float stanceOf(float walk) { // the part of it a foot stands: as long as the leg reaches
    const float stride = std::fabs(walk) * (walk < 0 ? kBackward : kForward) * cycleOf(walk);
    return std::min(0.6f, 2.0f * (walk < 0 ? 0.8f : 1.0f) * kReach / std::max(0.01f, stride));
}

inline float smooth(float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

// What the stick asks for. Aiming, forward and back only, and all the way to a side is a roll; else the ped turns to
// where the stick points and walks there.
struct Command {
    float walk = 0; // -1..1
    int roll = 0;   // -1 left, 1 right
};
inline Command commandOf(float right, float forward, bool aiming) {
    if (!aiming) return {std::min(1.0f, std::hypot(right, forward)), 0};
    if (std::fabs(right) >= 0.9f && std::fabs(forward) < 0.1f) return {0, right < 0 ? -1 : 1};
    return {std::clamp(forward, -1.0f, 1.0f), 0};
}

struct Foot {
    float along = 0, lift = 0; // metres, from under the hip
    float pitch = 0;           // radians, toes up
};
// phase: 0..1 of the cycle. A standing foot goes back exactly as fast as the ped goes forward: it does not slide.
inline Foot footAt(float phase, float speed, float cycle, float stance) {
    phase -= std::floor(phase);
    const float half = speed * cycle * stance * 0.5f, fast = std::clamp(speed / kForward, 0.0f, 1.0f);
    if (phase < stance) { // the heel first, off the toes at last
        const float t = phase / stance;
        return {half * (1.0f - 2.0f * t), 0, speed > 0 ? 0.22f * fast * (1.0f - smooth(t / 0.25f)) - 0.95f * smooth((t - 0.5f) / 0.5f) : 0.0f};
    }
    const float t = (phase - stance) / (1.0f - stance), up = std::sin(kPi * std::pow(t, 0.7f));
    return {half * (2.0f * smooth(t) - 1.0f), (speed > 0 ? 0.09f + 0.13f * fast : 0.1f) * up,
            speed > 0 ? -(0.95f + 0.6f * std::sin(kPi * std::min(1.0f, t * 1.4f))) * (1.0f - smooth(t * 1.3f)) + 0.22f * fast * smooth((t - 0.5f) * 2.0f) : -0.12f * up};
}

struct Leg {
    Vec knee, ankle;
};
inline Leg bend(Vec hip, Vec target, Vec knee_way, float thigh, float shin) {
    const Vec n = ped::unit(target - hip, {0, 0, -1});
    const float d = std::clamp(ped::length(target - hip), std::fabs(thigh - shin) + 0.01f, thigh + shin - 0.005f);
    const Vec across = ped::unit(knee_way - n * ped::dot(knee_way, n), {0, 1, 0});
    const float x = (thigh * thigh - shin * shin + d * d) / (2 * d);
    return {hip + n * x + across * std::sqrt(std::max(0.0f, thigh * thigh - x * x)), hip + n * d};
}

// A bone's axes as this game has them: right goes along the bone, at is the hinge of the elbow or the knee (the right side
// for a leg), and up is square to both.
inline Basis along(Vec way, Vec hinge) {
    way = ped::unit(way, {0, 0, -1});
    const Vec z = ped::unit(hinge - way * ped::dot(hinge, way), {1, 0, 0});
    return {way, ped::cross(z, way), z};
}
// A bone of the back: how far it leans forward, turns to the right and drops its right side, in degrees.
inline Basis back(float lean, float yaw, float drop = 0) {
    const auto turn = [&](Vec v) {
        constexpr float k = kPi / 180.0f;
        return ped::turned(ped::turned(ped::turned(v, {0, 1, 0}, drop * k), {1, 0, 0}, -lean * k), {0, 0, 1}, -yaw * k);
    };
    return {turn({0, 0, 1}), turn({0, 1, 0}), turn({-1, 0, 0})};
}

// How near two bones come to each other.
inline float apart(Vec a, Vec b, Vec c, Vec d) {
    float near = 1e9f;
    for (int i = 0; i <= 16; ++i) {
        const Vec p = a + (b - a) * (static_cast<float>(i) / 16.0f), way = d - c;
        const float t = std::clamp(ped::dot(p - c, way) / std::max(1e-6f, ped::dot(way, way)), 0.0f, 1.0f);
        near = std::min(near, ped::length(p - (c + way * t)));
    }
    return near;
}
// The same for the legs, from the lower half of the thighs (hip, knee, ankle, toes). Under 0.15 m one goes through the other.
inline float legsApart(const std::array<Vec, 4>& left, const std::array<Vec, 4>& right) {
    const auto from = [](const std::array<Vec, 4>& leg, int i) { return i ? leg[i] : leg[0] + (leg[1] - leg[0]) * 0.45f; };
    float near = 1e9f;
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) near = std::min(near, apart(from(left, i), left[i + 1], from(right, j), right[j + 1]));
    return near;
}

// From one turn of a bone to another, the shortest way round: its axes stay square and the bones as long as they are.
inline Basis between(const Basis& a, const Basis& b, float k) {
    const Vec axis = (ped::cross(a.right, b.right) + ped::cross(a.up, b.up) + ped::cross(a.at, b.at)) * 0.5f;
    const float sine = ped::length(axis), cosine = (ped::dot(a.right, b.right) + ped::dot(a.up, b.up) + ped::dot(a.at, b.at) - 1.0f) * 0.5f;
    if (sine < 1e-4f) return k < 0.5f && cosine < 0 ? a : b;
    const Vec n = axis * (1.0f / sine);
    const float angle = std::atan2(sine, cosine) * k;
    return {ped::turned(a.right, n, angle), ped::turned(a.up, n, angle), ped::turned(a.at, n, angle)};
}

// The directions of the bones in the ped's space, by the game's tags, and where the hips are over the ground.
struct Pose {
    Vec hips;
    std::array<Basis, 56> bone{};
    std::array<bool, 56> has{};
    void set(int tag, const Basis& b) { bone[tag] = b, has[tag] = true; }
    const Basis* of(int tag) const { return tag >= 0 && tag < 56 && has[tag] ? &bone[tag] : nullptr; }
    void arm(int upper, Vec shoulder, Vec elbow) { // where the upper arm and the forearm point
        const Vec hinge = ped::cross(elbow, shoulder);
        set(upper, along(shoulder, hinge)), set(upper + 1, along(elbow, hinge));
    }
};
// How a weapon is carried, not aimed: in the right hand, the left arm swinging, or across the body in both.
enum class Carry { OneHand, BothHands };
// The low run: the hips and the back turned to the right, the back far down, the head up.
inline Pose poseOf(float walk, float phase, Carry carry) {
    const float fast = std::min(1.0f, std::fabs(walk)), ahead = walk > 0 ? fast : 0.0f;
    const float swing = std::cos(2 * kPi * phase) * ahead, late = std::cos(2 * kPi * (phase + 0.03f)) * ahead; // 1: the left foot is in front
    const float bob = std::cos(4 * kPi * phase - 0.25f); // highest between the steps
    Pose p;
    p.hips = {0, 0.0f, kHipsHigh + (walk > 0 ? 0.042f : 0.015f) * fast * bob};
    p.set(1, back(15, 23 - 2 * swing, 3.0f * swing));
    if (walk < 0 || carry == Carry::BothHands) {
        const float sway = 1.5f * bob * ahead, side = 4.0f * late;
        p.set(2, back(16, 29 - side * 0.5f)), p.set(3, back(48 + sway, 41 - side)), p.set(4, back(64 + sway, 41 - side)), p.set(5, back(26, 7));
        p.set(21, along({0.61f, -0.76f, 0.22f}, {-0.44f, -0.55f, -0.7f})), p.set(31, along({-0.71f, 0.58f, -0.39f}, {0.26f, 0.74f, 0.62f}));
        p.set(22, along({0.55f, 0.05f + 0.05f * late, -0.83f}, {-0.78f, -0.32f, -0.53f})), p.set(23, along({-0.42f, 0.9f, 0.09f}, {-0.78f, -0.32f, -0.53f}));
        p.set(24, along({-0.23f, 0.79f, -0.56f}, {-0.22f, 0.52f, 0.83f}));
        p.set(32, along({-0.2f, 0.05f * late, -0.98f}, {-0.75f, 0.63f, 0.17f})), p.set(33, along({0.66f, 0.73f, 0.18f}, {-0.75f, 0.63f, 0.17f}));
        p.set(34, along({0.79f, 0.61f, 0.04f}, {0.6f, -0.78f, -0.15f}));
        return p;
    }
    p.set(2, back(21, 26)), p.set(3, back(62, 29 - 5 * late)), p.set(4, back(79, 29 - 5 * late)), p.set(5, back(28, 6));
    p.set(21, along({0.85f + 0.08f * late, -0.52f + 0.16f * late, 0.05f - 0.1f * late}, {-0.44f, -0.76f, -0.47f}));
    p.set(31, along({-0.92f - 0.04f * late, 0.35f - 0.18f * late, 0.08f + 0.15f * late}, {0.34f, 0.8f, 0.48f}));
    p.set(22, along({0.3f, -0.28f + 0.36f * late, -0.86f}, {-0.93f, -0.27f, -0.25f}));
    p.set(23, along({-0.09f - 0.06f * late, 0.81f + 0.06f * late, -0.57f + 0.09f * late}, {-0.93f, -0.27f, -0.25f}));
    p.set(24, along({0.08f - 0.04f * late, 0.63f + 0.08f * late, -0.76f + 0.06f * late}, {-0.13f, 0.76f, 0.63f}));
    p.arm(32, {-0.6f, -0.25f - 0.27f * late, -0.7f + 0.1f * late}, {0.03f - 0.36f * late, 0.12f - 0.38f * late, -0.86f});
    p.set(34, along({-0.35f * late, -0.13f - 0.42f * late, -0.85f}, {-0.5f + 0.2f * late, -0.7f, 0.1f + 0.5f * late}));
    return p;
}
// Still: low on the left foot, the right heel up, the head up and the weapon ready in both hands. breath: -1..1.
inline Pose rest(float breath) {
    Pose p;
    p.hips = {0, 0, 0.4f};
    p.set(1, back(12, 0, 11)), p.set(2, back(7, 3)), p.set(3, back(43 + breath, 20)), p.set(4, back(74 + breath, 22)), p.set(5, back(16, 0));
    p.set(21, along({0.94f, -0.34f, -0.09f}, {-0.29f, -0.63f, -0.71f})), p.set(31, along({-0.76f, 0.62f, -0.16f}, {0.33f, 0.59f, 0.73f}));
    p.set(22, along({0.37f, -0.29f, -0.88f}, {-0.91f, -0.29f, -0.28f})), p.set(23, along({-0.27f, 0.95f, -0.07f}, {-0.91f, -0.29f, -0.28f}));
    p.set(24, along({-0.07f, 0.78f, -0.62f}, {-0.31f, 0.57f, 0.76f}));
    p.set(32, along({-0.77f, -0.32f, -0.54f}, {-0.63f, 0.34f, 0.7f})), p.set(33, along({0.49f, 0.87f, 0.0f}, {-0.63f, 0.34f, 0.7f}));
    p.set(34, along({0.73f, 0.15f, -0.67f}, {-0.28f, 0.95f, -0.09f}));
    p.set(41, along({-0.1f, 0.92f, 0.37f}, {0.97f, 0.0f, 0.24f})), p.set(42, along({0.23f, -0.32f, -0.92f}, {0.97f, 0.0f, 0.24f}));
    p.set(43, along({0.25f, 0.08f, -0.96f}, {0.97f, 0.0f, 0.25f})), p.set(54, along({0.25f, 0.08f, -0.96f}, {0.97f, 0.0f, 0.25f}));
    p.set(51, along({0.48f, 0.79f, -0.39f}, {0.76f, -0.15f, 0.63f})), p.set(52, along({-0.18f, -0.98f, -0.02f}, {0.76f, -0.15f, 0.63f}));
    p.set(53, along({-0.35f, -0.93f, -0.05f}, {0.9f, -0.35f, 0.24f})), p.set(55, along({-0.2f, -0.3f, -0.93f}, {0.9f, -0.35f, 0.0f}));
    return p;
}
// The pistol aimed: low on both feet, the left one in front, the back upright, the right arm nearly straight at the height of the
// shoulder, as Liberty City Stories has it; the left one loose by his side, the elbow bent, as San Andreas has it. The chest and what hangs from it turn with
// `pitch`, up; the gun's arm with its kick too. Radians.
inline Pose pistol(float pitch, float kick) {
    Pose p;
    p.hips = {-0.03f, -0.09f, 0.545f};
    const auto up = [](Vec right, Vec at, float by) { return along(ped::turned(right, {1, 0, 0}, by), ped::turned(at, {1, 0, 0}, by)); };
    p.set(1, along({-0.2f, 0.05f, 1.0f}, {-0.95f, 0.25f, -0.2f})), p.set(2, along({-0.1f, 0.15f, 1.0f}, {-1.0f, -0.05f, -0.1f}));
    p.set(3, up({-0.05f, 0.2f, 1.0f}, {-0.9f, -0.45f, 0.05f}, pitch)), p.set(4, up({-0.2f, 0.75f, 0.65f}, {-0.85f, -0.45f, 0.25f}, pitch));
    p.set(5, up({0.1f, 0.15f, 1.0f}, {-1.0f, 0.0f, 0.1f}, pitch));
    p.set(21, up({0.95f, 0.3f, 0.2f}, {0.25f, -0.1f, -0.95f}, pitch)), p.set(31, along({-0.95f, -0.3f, -0.05f}, {-0.1f, 0.2f, 0.95f}));
    p.set(22, up({0.6f, 0.6f, -0.5f}, {-0.65f, 0.0f, -0.75f}, pitch + kick * 0.3f)), p.set(23, up({-0.35f, 0.9f, 0.3f}, {-0.65f, 0.0f, -0.75f}, pitch + kick * 0.7f));
    p.set(24, up({0.0f, 1.0f, 0.0f}, {-0.05f, 0.0f, 1.0f}, pitch + kick));
    p.set(32, along({-0.5f, -0.2f, -0.85f}, {-0.85f, 0.3f, 0.45f})), p.set(33, along({-0.1f, 0.75f, -0.7f}, {-0.85f, 0.3f, 0.45f}));
    p.set(34, along({-0.25f, 0.55f, -0.8f}, {-0.45f, -0.8f, -0.4f}));
    p.set(41, along({-0.35f, 0.9f, -0.35f}, {0.9f, 0.4f, 0.05f})), p.set(42, along({0.3f, -0.7f, -0.6f}, {0.9f, 0.4f, 0.05f}));
    p.set(43, along({0.0f, 0.0f, -1.0f}, {1.0f, 0.05f, 0.0f})), p.set(54, along({0.0f, 0.0f, -1.0f}, {1.0f, 0.05f, 0.0f}));
    p.set(51, along({0.8f, 0.45f, -0.4f}, {0.5f, -0.85f, 0.1f})), p.set(52, along({-0.65f, -0.45f, -0.6f}, {0.5f, -0.85f, 0.1f}));
    p.set(53, along({0.0f, 0.05f, -1.0f}, {0.45f, -0.9f, 0.0f})), p.set(55, along({0.0f, 0.05f, -1.0f}, {0.45f, -0.9f, 0.0f}));
    return p;
}
// A roll to the right, at `t` seconds: down over the shoulder, on the back with the legs open, and up again on the free arm. Seven
// moments between the pose he had and the one he comes back to; to the left it is mirrored.
struct RollMoment {
    float hips; // over the ground
    Vec pelvis, pelvisAt, chest, chestAt, head, headAt;
    Vec rightArm, rightElbow, leftArm, leftElbow, leftThigh, leftShin, rightThigh, rightShin;
};
struct Roll {
    float way = 0;  // how far it has gone, 0..1
    float part = 0; // of the pose; the rest is the one before or after it
};
inline Roll rollAt(float t) {
    constexpr float kWay[] = {0, 0.1f, 0.29f, 0.45f, 0.58f, 0.68f, 0.77f, 0.87f, 1};
    const float k = std::clamp(t / kRollTime, 0.0f, 1.0f) * 8.0f;
    const int i = std::min(7, static_cast<int>(k));
    return {kWay[i] + (kWay[i + 1] - kWay[i]) * (k - static_cast<float>(i)), std::min(smooth(k), smooth(8.0f - k))};
}
inline Pose rollPose(float t, int side) {
    static constexpr RollMoment kMoments[] = {
        {0.81f, {0.4f, 0.7f, 0.6f}, {-0.9f, 0.4f, 0.1f}, {0.7f, 0.7f, 0.1f}, {-0.7f, 0.6f, 0.3f}, {0.5f, 0.8f, 0.4f}, {-0.8f, 0.2f, 0.5f},
         {0.3f, -0.2f, -0.9f}, {-0.1f, 0.7f, -0.7f}, {-0.8f, -0.1f, -0.7f}, {-0.2f, 0.4f, -0.9f}, {-0.3f, 0.6f, -0.7f}, {-0.8f, -0.4f, -0.5f}, {0.1f, 0.8f, -0.6f}, {-0.7f, -0.3f, -0.7f}},
        {0.58f, {0.9f, 0.5f, 0.1f}, {-0.4f, 0.7f, 0.6f}, {0.5f, 0.8f, -0.3f}, {-0.3f, 0.5f, 0.8f}, {0.3f, 0.9f, -0.3f}, {0, 0.4f, 0.9f},
         {-0.3f, 0.2f, -0.9f}, {-0.3f, 1, 0}, {-1, 0, 0.2f}, {-0.7f, 0.5f, -0.6f}, {-0.9f, 0.5f, -0.1f}, {-0.9f, -0.4f, 0.3f}, {-0.6f, 0.4f, -0.7f}, {-0.9f, -0.3f, 0.1f}},
        {0.33f, {0.6f, 0.5f, -0.6f}, {0.5f, 0.4f, 0.8f}, {0.2f, 1, -0.2f}, {0.6f, 0.1f, 0.8f}, {-0.2f, 1, 0.1f}, {0.8f, 0.1f, 0.5f},
         {-0.7f, 0.1f, 0.7f}, {0.5f, 0.6f, 0.6f}, {-0.3f, 0, 1}, {-0.9f, 0.5f, 0.1f}, {-0.4f, 0.5f, 0.8f}, {-0.3f, -0.7f, 0.6f}, {-0.9f, 0.1f, 0.4f}, {-0.4f, -0.6f, 0.7f}},
        {0.14f, {-0.1f, 0.9f, -0.3f}, {1, 0.1f, -0.1f}, {0, 1, 0.2f}, {1, 0.1f, -0.2f}, {0.3f, 0.7f, 0.6f}, {0.8f, 0.2f, -0.6f},
         {0.2f, -0.6f, 0.8f}, {0.9f, 0.4f, 0.1f}, {0.9f, -0.2f, 0.4f}, {-0.4f, -0.3f, 0.9f}, {0.5f, 0.4f, 0.7f}, {0.1f, -1, -0.2f}, {0, -0.3f, 0.9f}, {0.2f, -1, 0.1f}},
        {0.16f, {-0.4f, 0.9f, 0.1f}, {0.6f, 0.3f, -0.7f}, {-0.2f, 0.8f, 0.6f}, {0.2f, 0.6f, -0.7f}, {0.1f, 0.8f, 0.6f}, {-0.4f, 0.6f, -0.7f},
         {0.5f, -0.7f, 0.5f}, {0.8f, 0.6f, 0}, {0.6f, 0.3f, -0.8f}, {1, -0.1f, 0.3f}, {0.8f, 0.5f, 0.2f}, {-0.2f, -0.9f, -0.3f}, {0.8f, 0, 0.6f}, {0.6f, -0.8f, -0.1f}},
        {0.27f, {-0.4f, 0.8f, 0.5f}, {0, 0.5f, -0.9f}, {0.1f, 0.5f, 0.8f}, {-0.6f, 0.7f, -0.4f}, {0.1f, 0.6f, 0.8f}, {-0.9f, 0.4f, -0.2f},
         {0.5f, -0.8f, -0.1f}, {0.7f, 0.7f, -0.1f}, {-0.3f, 0.1f, -0.9f}, {0.1f, 0.1f, -1}, {0.6f, 0.8f, -0.1f}, {-0.1f, -1, -0.3f}, {0.9f, 0.4f, 0.3f}, {0.5f, -0.5f, -0.7f}},
        {0.41f, {-0.4f, 0.6f, 0.7f}, {-0.5f, 0.5f, -0.7f}, {0.4f, 0.6f, 0.7f}, {-0.8f, 0.5f, 0}, {0.1f, 0.5f, 0.9f}, {-1, 0.1f, 0},
         {0.3f, -0.8f, -0.5f}, {0.5f, 0.8f, -0.3f}, {-0.4f, 0.2f, -0.9f}, {0.2f, 0.3f, -0.9f}, {0.2f, 1, 0}, {0, -0.9f, -0.4f}, {0.8f, 0.6f, 0.1f}, {0, -0.3f, -1}},
    };
    const float k = std::clamp(t / kRollTime * 8.0f - 1.0f, 0.0f, 6.0f);
    const int first = std::min(5, static_cast<int>(k));
    const float part = k - static_cast<float>(first);
    const auto pose = [side](const RollMoment& m) {
        const bool left = side < 0;
        const auto way = [&](Vec v) { return left ? Vec{-v.x, v.y, v.z} : v; };
        const auto body = [&](Vec up, Vec at) { return along(way(up), left ? way(at) * -1.0f : at); }; // its at is the ped's left
        Pose p;
        p.hips = {0, 0, m.hips};
        p.set(1, body(m.pelvis, m.pelvisAt)), p.set(3, body(m.chest, m.chestAt)), p.set(5, body(m.head, m.headAt));
        p.set(2, between(*p.of(1), *p.of(3), 0.4f)), p.set(4, between(*p.of(3), *p.of(5), 0.4f));
        const auto limb = [&](int tag, Vec upper, Vec lower) { p.arm(tag, way(upper), way(lower)); };
        limb(left ? 32 : 22, m.rightArm, m.rightElbow), limb(left ? 22 : 32, m.leftArm, m.leftElbow);
        limb(left ? 51 : 41, m.leftThigh, m.leftShin), limb(left ? 41 : 51, m.rightThigh, m.rightShin);
        return p;
    };
    const Pose a = pose(kMoments[first]), b = pose(kMoments[first + 1]);
    Pose p;
    p.hips = a.hips + (b.hips - a.hips) * part;
    for (int tag = 0; tag < 56; ++tag)
        if (a.of(tag)) p.set(tag, between(*a.of(tag), *b.of(tag), part));
    return p;
}

// A foot as it stands or swings: the ankle in the ped's space over the ground, and the turns of the foot and its toes.
// `toes`: from the ankle to them, on the foot's own axes. It turns over the toes when the heel is up, else over the heel.
struct Step {
    Vec ankle;
    Basis foot, toes;
};
constexpr float kApart = 0.12f, kRound = 0.06f; // the feet to the side of the middle, standing, and more in the air
// How far a leg's knee and foot point to the right (radians), the hips turned by `turn`: the leg on that side opens more.
inline float kneeTurn(float turn, int side) { return std::clamp(turn * ((side == 1) == (turn > 0) ? 1.4f : 0.4f), -1.3f, 1.3f); }
inline float footTurn(float turn, int side) { return std::clamp(turn * ((side == 1) == (turn > 0) ? 1.7f : 0.5f), -1.3f, 1.3f); }
inline Step stepOf(float walk, float phase, int side, Vec toes, float hips) {
    constexpr float kAnkle = 0.12f; // over the sole
    const float speed = walk * (walk > 0 ? kForward : kBackward), out = side ? 1.0f : -1.0f;
    const Foot f = footAt(phase + 0.5f * static_cast<float>(side), speed, cycleOf(walk), stanceOf(walk));
    const float aside = out * (kApart + kRound * std::min(1.0f, f.lift / 0.15f)); // round the leg that stands
    const auto turned_by = [&](float pitch) {
        const auto turn = [&](Vec v) { return ped::turned(ped::turned(v, {1, 0, 0}, pitch), {0, 0, 1}, -footTurn(hips, side)); };
        return Basis{turn({0, 0, -1}), turn({0, 1, 0}), turn({1, 0, 0})};
    };
    const Basis flat = turned_by(0), foot = turned_by(f.pitch);
    const Vec pivot = f.pitch < 0 ? toes : Vec{kAnkle, -0.05f, 0};
    const Vec ankle = Vec{aside, f.along - (walk > 0 ? 0.09f * walk : 0.05f * walk), kAnkle + f.lift} + flat.out(pivot) - foot.out(pivot);
    return {ankle, foot, f.pitch < 0 ? turned_by(f.pitch * 0.35f) : foot};
}

} // namespace vcs::crouch
