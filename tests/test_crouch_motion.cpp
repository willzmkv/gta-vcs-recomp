// Crouched steps and rolls (src/game/vcs_crouch_motion.h).
#include "game/vcs_crouch_motion.h"

#include <cstdio>

using namespace vcs;
using namespace vcs::crouch;

static int g_failed = 0;
#define CHECK(ok) \
    do { \
        if (!(ok)) std::printf("FAIL %d: %s\n", __LINE__, #ok), ++g_failed; \
    } while (0)

int main() {
    // The stick: San Andreas' rules.
    CHECK(commandOf(1, 0, false).roll == 0 && commandOf(1, 0, false).walk == 1);
    CHECK(commandOf(1, 0, true).roll == 1 && commandOf(-0.95f, 0.05f, true).roll == -1);
    CHECK(commandOf(0.7f, 0.7f, true).roll == 0 && commandOf(0, -1, true).walk == -1);

    // A standing foot does not slide, and the path has no jumps.
    for (const float walk : {1.0f, 0.5f, 0.2f, -1.0f, -0.4f}) {
        const float speed = walk * (walk > 0 ? kForward : kBackward), cycle = cycleOf(walk), stance = stanceOf(walk);
        for (int i = 0; i < 1000; ++i) {
            const float a = i / 1000.0f, b = a + 0.001f;
            const Foot p = footAt(a, speed, cycle, stance), q = footAt(b, speed, cycle, stance);
            if (b < stance) CHECK(std::fabs(q.along - p.along + speed * cycle * 0.001f) < 1e-4f && p.lift == 0);
            CHECK(std::fabs(q.along - p.along) < 0.02f && std::fabs(q.lift - p.lift) < 0.02f && std::fabs(q.pitch - p.pitch) < 0.05f);
        }
    }

    // The leg is long enough for every place of the foot: one that is not would slide.
    for (float walk = -1.0f; walk <= 1.0f; walk += 0.05f) {
        if (std::fabs(walk) < 0.02f) continue;
        const float speed = walk * (walk > 0 ? kForward : kBackward), stance = stanceOf(walk);
        CHECK(std::fabs(speed) * cycleOf(walk) * stance * 0.5f <= kReach + 1e-4f && stance > 0.3f);
    }

    // The bones keep their lengths, the knee goes to the front, a target out of reach is only approached.
    for (const Vec target : {Vec{0, 0.4f, -0.5f}, Vec{0.1f, -0.4f, -0.5f}, Vec{0, 2, -1}}) {
        const Leg l = bend({}, target, {0, 1, 0}, 0.42f, 0.44f);
        CHECK(std::fabs(ped::length(l.knee) - 0.42f) < 1e-3f && std::fabs(ped::length(l.ankle - l.knee) - 0.44f) < 1e-3f);
        CHECK(ped::dot(l.knee - l.ankle * 0.5f, {0, 1, 0}) > -1e-4f);
    }

    // Every bone's axes are square and right-handed, in every pose.
    const auto square = [](const Basis& b) {
        return std::fabs(ped::dot(b.right, b.up)) < 1e-4f && std::fabs(ped::length(b.right) - 1) < 1e-4f && ped::length(ped::cross(b.right, b.up) - b.at) < 1e-3f;
    };
    for (int i = 0; i < 100; ++i)
        for (const float walk : {1.0f, 0.3f, -1.0f})
            for (const Pose& p : {poseOf(walk, i / 100.0f, Carry::OneHand), poseOf(walk, i / 100.0f, Carry::BothHands), rest(walk), rollPose(kRollTime * i / 100.0f, i % 2 ? 1 : -1)})
                for (int tag = 0; tag < 56; ++tag) CHECK(!p.of(tag) || square(*p.of(tag)));

    // On the ground the foot stays: it turns over its toes, and those do not move against the ground.
    const Vec toes{0.11f, 0.21f, 0};
    for (const float walk : {1.0f, 0.4f, -1.0f}) {
        const float speed = walk * (walk > 0 ? kForward : kBackward), cycle = cycleOf(walk), stance = stanceOf(walk);
        Vec first;
        for (int i = 0; i < 50; ++i) {
            const float phase = stance * (0.5f + 0.49f * i / 50.0f);
            const Step step = stepOf(walk, phase, 0, toes, 0.4f);
            const Vec tip = step.ankle + step.foot.out(toes) + Vec{0, speed * cycle * phase, 0};
            if (!i) first = tip;
            CHECK(ped::length(tip - first) < 2e-3f && square(step.foot) && square(step.toes));
        }
    }

    // One leg never goes through the other, however far the hips are turned; the player's own sizes.
    for (const float walk : {1.0f, 0.6f, 0.3f, -0.3f, -1.0f})
        for (const float turn : {-0.4f, 0.0f, 0.4f, 0.5f})
            for (int i = 0; i < 64; ++i) {
                const Vec toe{0.076f, 0.126f, 0};
                const Pose p = poseOf(walk, i / 64.0f, Carry::OneHand);
                const Vec spine = p.hips + back(15, turn * 46).right * 0.1f;
                std::array<Vec, 4> leg[2];
                for (const int side : {0, 1}) {
                    const Vec hip = spine + back(21, turn * 57).out({-0.1f, 0, side ? -0.1f : 0.1f});
                    const Step step = stepOf(walk, i / 64.0f, side, toe, turn);
                    const Leg l = bend(hip, step.ankle, {std::sin(kneeTurn(turn, side)), std::cos(kneeTurn(turn, side)), 0}, 0.44f, 0.48f);
                    leg[side] = {hip, l.knee, l.ankle, l.ankle + step.foot.out(toe)};
                    CHECK(ped::length(l.ankle - step.ankle) < 0.02f); // near enough: the leg does not stretch
                }
                CHECK(legsApart(leg[0], leg[1]) > 0.15f);
            }

    // Halfway between two turns the axes are still square, at the ends it is one or the other.
    const Basis a = back(10, 20), b = back(80, -50, 30), half = between(a, b, 0.5f);
    CHECK(square(half) && ped::length(between(a, b, 1).right - b.right) < 1e-3f && ped::length(between(a, b, 0).at - a.at) < 1e-3f);

    // The pistol aimed: level at the height of the shoulder, up with the aim and the kick; every bone's axes square, the legs apart.
    for (const float pitch : {-0.6f, 0.0f, 0.6f}) {
        const Pose p = pistol(pitch, 0);
        CHECK(std::fabs(std::asin(p.of(24)->right.z) - pitch) < 0.02f && std::asin(pistol(pitch, 0.3f).of(24)->right.z) > pitch + 0.25f);
        for (const Basis& bone : p.bone) CHECK(!p.of(static_cast<int>(&bone - p.bone.data())) || square(bone));
        std::array<Vec, 4> leg[2];
        for (const int side : {0, 1}) {
            const int tag = side ? 51 : 41;
            Vec at = p.hips + Vec{side ? 0.1f : -0.1f, 0, 0};
            const float bones[] = {0.44f, 0.48f, 0.13f};
            leg[side][0] = at;
            for (int i = 0; i < 3; ++i) leg[side][i + 1] = at = at + (i < 2 ? p.of(tag + i)->right : Vec{side ? 0.8f : 0.0f, side ? 0.4f : 1.0f, 0}) * bones[i];
        }
        CHECK(legsApart(leg[0], leg[1]) > 0.15f);
    }

    // A roll starts and ends as the pose around it, and goes one way all the time.
    CHECK(rollAt(0).part == 0 && rollAt(kRollTime).part == 0 && rollAt(kRollTime / 2).part == 1 && rollAt(0).way == 0 && std::fabs(rollAt(kRollTime).way - 1) < 1e-5f);
    for (int i = 0; i < 100; ++i) CHECK(rollAt(kRollTime * (i + 1) / 100).way > rollAt(kRollTime * i / 100).way);
    return g_failed ? 1 : 0;
}
