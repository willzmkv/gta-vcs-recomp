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
// Near San Andreas' pace, in shorter and quicker steps: one foot is always on the ground.
constexpr float kForward = 3.4f, kBackward = 1.85f;  // at full stick
constexpr float kRollTime = 0.93f, kRollLength = 2.8f;
constexpr float kHipsHigh = 0.8f;                                  // the pelvis over the ground: a low run, not a squat
constexpr float kReach = 0.55f;                                    // a foot on the ground, before or behind the hip, at most; less backwards, on a flat foot
inline float cycleOf(float walk) { // seconds for both feet once; slower steps are shorter and rarer
    return (walk < 0 ? 1.0f : 0.64f) / (0.45f + 0.55f * std::fabs(walk));
}
inline float stanceOf(float walk) { // the part of it a foot stands: as long as the leg reaches
    const float stride = std::fabs(walk) * (walk < 0 ? kBackward : kForward) * cycleOf(walk);
    return std::min(0.6f, 2.0f * (walk < 0 ? 0.76f : 1.0f) * kReach / std::max(0.01f, stride));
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
            speed > 0 ? -0.95f * (1.0f - smooth(t * 1.3f)) + 0.22f * fast * smooth((t - 0.5f) * 2.0f) : -0.12f * up};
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
// The low run: the hips turned a little to the right, the back straight and far down, the head up. The weapon hangs
// before the right knee, the other arm swings against its leg.
inline Pose poseOf(float walk, float phase, bool aiming) {
    const float fast = std::min(1.0f, std::fabs(walk)), ahead = walk > 0 ? fast : 0.0f;
    const float swing = std::cos(2 * kPi * phase) * ahead, late = std::cos(2 * kPi * (phase - 0.06f)) * ahead; // 1: the left foot is in front
    const float bob = std::cos(4 * kPi * (phase - 0.13f)); // lowest as a foot takes the weight
    Pose p;
    p.hips = {0, 0.02f, kHipsHigh - 0.03f * fast * bob};
    p.set(1, back(aiming ? 8.0f : 16.0f, aiming ? 4.0f : 16.0f + 7.0f * swing, 3.0f * swing));
    p.set(2, back(24, 20 + 2 * swing));
    p.set(3, back(57 + 1.5f * bob * ahead, 25 - 5 * late, -2 * swing));
    p.set(4, back(72, 20 - 3 * late));
    p.set(5, back(20, 6));
    p.arm(22, {0.34f, -0.24f + 0.24f * late, -0.9f}, {-0.04f, 0.8f + 0.06f * late, -0.6f + 0.06f * late});
    p.set(24, along({0.06f, 0.68f, -0.73f}, {-0.1f, 0.72f, 0.68f}));
    p.arm(32, {-0.55f, -0.36f - 0.3f * late, -0.72f}, {-0.02f - 0.1f * late, 0.32f - 0.26f * late, -0.92f});
    return p;
}
// Round and small, as in the middle of a roll.
inline Pose tucked() {
    Pose p;
    p.hips = {0, 0, 0.3f};
    p.set(1, back(10, 0)), p.set(2, back(30, 0)), p.set(3, back(52, 0)), p.set(4, back(78, 0)), p.set(5, back(92, 0));
    p.arm(22, {0.26f, 0.2f, -0.94f}, {-0.62f, 0.78f, 0.05f}); // the hands before the chest
    p.arm(32, {-0.26f, 0.2f, -0.94f}, {0.62f, 0.78f, -0.1f});
    for (const int leg : {41, 51}) {
        const float out = leg == 51 ? 0.16f : -0.16f, high = leg == 51 ? 0.1f : -0.12f;
        p.set(leg, along({out, 0.9f, high - 0.1f}, {1, 0, 0}));
        p.set(leg + 1, along({-out * 0.3f, -0.72f, -0.7f}, {1, 0, 0}));
        p.set(leg + 2, along({0, -0.55f, -0.83f}, {1, 0, 0}));
    }
    return p;
}

// A foot as it stands or swings: the ankle in the ped's space over the ground, and the turns of the foot and its toes.
// `toes`: from the ankle to them, on the foot's own axes. It turns over the toes when the heel is up, else over the heel.
struct Step {
    Vec ankle;
    Basis foot, toes;
};
inline Step stepOf(float walk, float phase, int side, Vec toes) {
    constexpr float kAnkle = 0.12f; // over the sole
    const float speed = walk * (walk > 0 ? kForward : kBackward), out = side ? 1.0f : -1.0f;
    const Foot f = footAt(phase + 0.5f * static_cast<float>(side), speed, cycleOf(walk), stanceOf(walk));
    const auto turned_by = [&](float pitch) {
        const auto turn = [&](Vec v) { return ped::turned(ped::turned(v, {1, 0, 0}, pitch), {0, 0, 1}, -0.14f * out); };
        return Basis{turn({0, 0, -1}), turn({0, 1, 0}), turn({1, 0, 0})};
    };
    const Basis flat = turned_by(0), foot = turned_by(f.pitch);
    const Vec pivot = f.pitch < 0 ? toes : Vec{kAnkle, -0.05f, 0};
    const Vec ankle = Vec{0.1f * out, f.along - (walk > 0 ? 0.05f * walk : 0.0f), kAnkle + f.lift} + flat.out(pivot) - foot.out(pivot);
    return {ankle, foot, f.pitch < 0 ? turned_by(f.pitch * 0.35f) : foot};
}

// A roll at `t`: over the shoulder, the back and up again. How far the chest and, after it, the hips have turned; how
// far it has gone; how low and tucked in the body is; all 0..1.
struct Roll {
    float chest = 0, hips = 0, way = 0, tuck = 0;
};
inline Roll rollAt(float t) {
    const float k = std::clamp(t / kRollTime, 0.0f, 1.0f);
    return {smooth((k - 0.06f) / 0.76f), smooth((k - 0.16f) / 0.78f), 0.3f * k + 0.7f * smooth(k / 0.92f), std::min(smooth(k / 0.24f), smooth((1.0f - k) / 0.3f))};
}

} // namespace vcs::crouch
