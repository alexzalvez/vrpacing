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
    spinMarginTicks_ = (std::max)(int64_t{1}, static_cast<int64_t>(std::llround(0.0020 * static_cast<double>(qpcFreq_))));
    maxWakeOvershootTicks_ = (std::max)(int64_t{1}, static_cast<int64_t>(std::llround(0.00025 * static_cast<double>(qpcFreq_))));
    underCapTolTicks_ = (std::max)(int64_t{1}, static_cast<int64_t>(std::llround(0.0001 * static_cast<double>(qpcFreq_))));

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

    if (timerHandle_) {
        CloseHandle(static_cast<HANDLE>(timerHandle_));
        timerHandle_ = nullptr;
    }
    timerHandle_ = timer;
    nextDeadline_ = 0;
    prevExitQpc_ = 0;
    ResetDiagnostics();

    return true;
}

void FrameLimiterWin::SetTargetFps(double targetFps) {
    const int64_t newPeriod = ComputeFramePeriodTicks(targetFps, qpcFreq_);
    if (newPeriod != periodTicks_) {
        if (periodTicks_ == 0 || std::abs(targetFps - lastTargetFps_) > 0.5) {
            nextDeadline_ = 0;
            prevExitQpc_ = 0;
        }
        periodTicks_ = newPeriod;
        lastTargetFps_ = targetFps;
    }
}

void FrameLimiterWin::ResetPhase() {
    nextDeadline_ = 0;
    prevExitQpc_ = 0;
}

void FrameLimiterWin::ResetDiagnostics() {
    maxTimerWakeOvershootTicks_ = 0;
    limiterFrames_ = 0;
    limiterUnderCapCount_ = 0;
}

double FrameLimiterWin::GetMaxTimerWakeOvershootUs() const {
    if (qpcFreq_ <= 0) {
        return 0.0;
    }
    return (static_cast<double>(maxTimerWakeOvershootTicks_) * 1e6) / static_cast<double>(qpcFreq_);
}

void FrameLimiterWin::WaitBeforeRuntime() {
    if (periodTicks_ <= 0 || !timerHandle_) {
        return;
    }

    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);

    const int64_t planned = ComputeAtomicDeadline(nextDeadline_, now.QuadPart, periodTicks_);
    const int64_t ticksLeft = planned - now.QuadPart;
    if (ticksLeft > 0) {
        const double secLeft = static_cast<double>(ticksLeft) / static_cast<double>(qpcFreq_);
        if (secLeft > 0.0025) {
            const int64_t due100ns = static_cast<int64_t>((secLeft - 0.0020) * 1e7);
            if (due100ns > 0) {
                const int64_t intendedTimerWake = planned - spinMarginTicks_;
                LARGE_INTEGER due{};
                due.QuadPart = -due100ns;
                SetWaitableTimerEx(static_cast<HANDLE>(timerHandle_), &due, 0, nullptr, nullptr, nullptr, 0);
                WaitForSingleObject(static_cast<HANDLE>(timerHandle_), INFINITE);

                LARGE_INTEGER afterTimer{};
                QueryPerformanceCounter(&afterTimer);
                const int64_t timerOverTicks = afterTimer.QuadPart - intendedTimerWake;
                if (timerOverTicks > maxTimerWakeOvershootTicks_) {
                    maxTimerWakeOvershootTicks_ = timerOverTicks;
                }
            }
        }

        while (true) {
            QueryPerformanceCounter(&now);
            if (now.QuadPart >= planned) {
                break;
            }
            _mm_pause();
        }
    }

    nextDeadline_ = ClampPostWakeDeadline(planned, now.QuadPart, maxWakeOvershootTicks_);

    if (prevExitQpc_ > 0) {
        ++limiterFrames_;
        if ((now.QuadPart - prevExitQpc_) < (periodTicks_ - underCapTolTicks_)) {
            ++limiterUnderCapCount_;
        }
    }
    prevExitQpc_ = now.QuadPart;
}

} // namespace vrpacing

#endif
