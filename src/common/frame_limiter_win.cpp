#ifdef _WIN32

#include "frame_limiter_win.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <immintrin.h>

#include <algorithm>
#include <cmath>

#include "vrpacing/frame_limiter_math.h"

namespace vrpacing {

FrameLimiterWin::FrameLimiterWin() = default;

FrameLimiterWin::~FrameLimiterWin() {
    if (timerHandle_) {
        CloseHandle(static_cast<HANDLE>(timerHandle_));
        timerHandle_ = nullptr;
    }
}

bool FrameLimiterWin::Initialize() {
    LARGE_INTEGER freq{};
    if (!QueryPerformanceFrequency(&freq)) {
        return false;
    }
    qpcFreq_ = freq.QuadPart;
    leadMarginTicks_ = (std::max)(int64_t{1}, static_cast<int64_t>(std::llround(0.00075 * static_cast<double>(qpcFreq_))));
    blockingThresholdTicks_ = (std::max)(int64_t{1}, static_cast<int64_t>(std::llround(0.00035 * static_cast<double>(qpcFreq_))));

#ifdef PROCESS_POWER_THROTTLING_CURRENT_VERSION
#ifndef PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION
#define PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION 0x4
#endif
    // Prevent Windows 11 power throttling from coarsening high-resolution timer sleeps.
    PROCESS_POWER_THROTTLING_STATE powerState{};
    powerState.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    powerState.ControlMask = PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
    powerState.StateMask = 0;
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &powerState, sizeof(powerState));
#endif

    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) {
        return false;
    }

    timerHandle_ = timer;
    nextDeadline_ = 0;
    lastRuntimeExitQpc_ = 0;
    compositorEdgeLocked_ = false;

    return true;
}

void FrameLimiterWin::SetTargetFps(double targetFps) {
    const int64_t newPeriod = ComputeFramePeriodTicks(targetFps, qpcFreq_);
    if (newPeriod != periodTicks_) {
        if (periodTicks_ == 0 || std::abs(targetFps - lastTargetFps_) > 0.5) {
            nextDeadline_ = 0;
        }
        periodTicks_ = newPeriod;
        lastTargetFps_ = targetFps;
    }
}

void FrameLimiterWin::ResetPhase() {
    nextDeadline_ = 0;
    lastRuntimeExitQpc_ = 0;
    compositorEdgeLocked_ = false;
}

void FrameLimiterWin::RecordRuntimeWait(int64_t waitStartQpc, int64_t waitEndQpc) {
    if (qpcFreq_ <= 0 || waitEndQpc <= 0) {
        compositorEdgeLocked_ = false;
        return;
    }

    const int64_t waitedTicks = waitEndQpc - waitStartQpc;
    if (waitStartQpc > 0 && waitedTicks >= blockingThresholdTicks_) {
        compositorEdgeLocked_ = true;
        lastRuntimeExitQpc_ = waitEndQpc;
        nextDeadline_ = waitEndQpc;
    } else {
        compositorEdgeLocked_ = false;
    }
}

void FrameLimiterWin::WaitBeforeRuntime() {
    const bool useEdgeLock = compositorEdgeLocked_;
    compositorEdgeLocked_ = false;

    if (periodTicks_ <= 0 || !timerHandle_) {
        return;
    }

    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);

    nextDeadline_ = ComputeNextLimiterDeadline(
        nextDeadline_, now.QuadPart, periodTicks_,
        useEdgeLock, lastRuntimeExitQpc_, leadMarginTicks_);

    const int64_t ticksLeft = nextDeadline_ - now.QuadPart;
    if (ticksLeft <= 0) {
        return;
    }

    const double secLeft = static_cast<double>(ticksLeft) / static_cast<double>(qpcFreq_);
    if (secLeft > 0.0020) {
        const int64_t due100ns = static_cast<int64_t>((secLeft - 0.0015) * 1e7);
        if (due100ns > 0) {
            LARGE_INTEGER due{};
            due.QuadPart = -due100ns;
            SetWaitableTimerEx(static_cast<HANDLE>(timerHandle_), &due, 0, nullptr, nullptr, nullptr, 0);
            WaitForSingleObject(static_cast<HANDLE>(timerHandle_), INFINITE);
        }
    }

    while (true) {
        QueryPerformanceCounter(&now);
        if (now.QuadPart >= nextDeadline_) {
            break;
        }
        _mm_pause();
    }
}

} // namespace vrpacing

#endif
