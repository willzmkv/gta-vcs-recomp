#pragma once

#include "runtime/ps2_hle_survey.h"

namespace vcs::hleuntimed
{
    // Runs @untimed / @untimed_segs VU1 microprograms directly on the host instead of VU1Interpreter.
    // Returns true if the batch was handled (so the VU1 interpreter should be skipped).
    bool beforeMscal(const ps2hle::MscalContext &c);
    // Verifies untimed output against VU1Interpreter when VCS_UNTIMED_VERIFY=1.
    void afterMscal(const ps2hle::MscalContext &c);
}
