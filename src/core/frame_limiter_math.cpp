#include "vrpacing/frame_limiter_math.h"

#include <algorithm>
#include <cmath>

namespace vrpacing {

double ComputeTargetFps(const LimitInputs& in) {
    if (in.hz <= 0.0 || in.frameGenDivisor <= 0.0 || in.afrMultiplier <= 0.0) {
        return 0.0;
    }
    const double baseFps = (in.hz * in.afrMultiplier) / in.frameGenDivisor;
    const double target = baseFps - in.offsetFps;
    return (target > 1.0) ? target : 1.0;
}

int64_t ComputeFramePeriodTicks(double targetFps, int64_t qpcFrequency) {
    if (targetFps <= 0.0 || qpcFrequency <= 0) {
        return 0;
    }
    const double ticks = static_cast<double>(qpcFrequency) / targetFps;
    // Round up (with tiny FP epsilon) so quantized period never exceeds targetFps.
    return std::max<int64_t>(1, static_cast<int64_t>(std::ceil(ticks - 1e-9)));
}

int64_t AdvanceDeadlineNoDrift(int64_t prevDeadlineTicks, int64_t nowTicks, int64_t periodTicks) {
    if (periodTicks <= 0) {
        return nowTicks;
    }

    int64_t next = prevDeadlineTicks + periodTicks;
    if (next < nowTicks - periodTicks) {
        const int64_t behind = nowTicks - next;
        const int64_t skip = behind / periodTicks;
        next += skip * periodTicks;
        while (next < nowTicks) {
            next += periodTicks;
        }
    }
    return next;
}

int64_t ComputeAtomicDeadline(int64_t prevDeadlineTicks, int64_t nowTicks, int64_t periodTicks) {
    if (periodTicks <= 0) {
        return nowTicks;
    }
    if (prevDeadlineTicks <= 0) {
        return nowTicks + periodTicks;
    }
    const int64_t next = prevDeadlineTicks + periodTicks;
    // Strict upper-bound pacing: never emit compressed <periodTicks catch-up bursts after slow frames.
    return (nowTicks > next) ? nowTicks : next;
}

int64_t ClampPostWakeDeadline(int64_t plannedDeadlineTicks, int64_t actualWakeTicks, int64_t maxOvershootTicks) {
    if (plannedDeadlineTicks <= 0) {
        return actualWakeTicks;
    }
    const int64_t overshoot = actualWakeTicks - plannedDeadlineTicks;
    return (overshoot > maxOvershootTicks) ? actualWakeTicks : plannedDeadlineTicks;
}

} // namespace vrpacing