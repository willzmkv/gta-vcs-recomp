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
            for (const Pose& p : {poseOf(walk, i / 100.0f, walk < 0), tucked()})
                for (int tag = 0; tag < 56; ++tag) CHECK(!p.of(tag) || square(*p.of(tag)));

    // On the ground the foot stays: it turns over its toes, and those do not move against the ground.
    const Vec toes{0.11f, 0.21f, 0};
    for (const float walk : {1.0f, 0.4f, -1.0f}) {
        const float speed = walk * (walk > 0 ? kForward : kBackward), cycle = cycleOf(walk), stance = stanceOf(walk);
        Vec first;
        for (int i = 0; i < 50; ++i) {
            const float phase = stance * (0.5f + 0.49f * i / 50.0f);
            const Step step = stepOf(walk, phase, 0, toes);
            const Vec tip = step.ankle + step.foot.out(toes) + Vec{0, speed * cycle * phase, 0};
            if (!i) first = tip;
            CHECK(ped::length(tip - first) < 2e-3f && square(step.foot) && square(step.toes));
        }
    }

    // A roll starts and ends as the crouched pose.
    CHECK(rollAt(0).chest == 0 && rollAt(0).hips == 0 && rollAt(0).tuck == 0 && rollAt(kRollTime).chest == 1 && rollAt(kRollTime).hips == 1 && rollAt(kRollTime).tuck == 0);
    CHECK(rollAt(kRollTime / 2).tuck == 1 && std::fabs(rollAt(kRollTime).way - 1) < 1e-5f);
    return g_failed ? 1 : 0;
}
