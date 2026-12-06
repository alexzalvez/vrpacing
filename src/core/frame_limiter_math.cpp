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
    return std::max<int64_t>(1, static_cast<int64_t>(std::llround(ticks)));
}

int64_t AdvanceDeadlineNoDrift(int64_t prevDeadlineTicks, int64_t nowTicks, int64_t periodTicks) {
    if (periodTicks <= 0) {
        return nowTicks;
    }

    int64_t next = prevDeadlineTicks + periodTicks;
    if (next < nowTicks) {
        // Missed deadline: release the late frame immediately and re-anchor
        // the next period from nowTicks so we never emit a catch-up burst frame.
        return nowTicks;
    }
    return next;
}

} // namespace vrpacing