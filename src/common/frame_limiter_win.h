#pragma once

#ifdef _WIN32

#include <cstdint>

namespace vrpacing {

class FrameLimiterWin {
public:
    FrameLimiterWin();
    ~FrameLimiterWin();

    bool Initialize();
    void SetTargetFps(double targetFps);
    void WaitBeforeRuntime();
    void ResetPhase();
    int64_t QpcFrequency() const { return qpcFreq_; }
    int64_t PeriodTicks() const { return periodTicks_; }
    double GetMaxTimerWakeOvershootUs() const;
    uint64_t GetLimiterFrames() const { return limiterFrames_; }
    uint64_t GetLimiterUnderCapCount() const { return limiterUnderCapCount_; }
    void ResetDiagnostics();

private:
    int64_t qpcFreq_ = 0;
    int64_t periodTicks_ = 0;
    int64_t nextDeadline_ = 0;
    int64_t prevExitQpc_ = 0;
    int64_t spinMarginTicks_ = 0;
    int64_t maxWakeOvershootTicks_ = 0;
    int64_t underCapTolTicks_ = 0;
    int64_t maxTimerWakeOvershootTicks_ = 0;
    uint64_t limiterFrames_ = 0;
    uint64_t limiterUnderCapCount_ = 0;
    double lastTargetFps_ = 0.0;
    void* timerHandle_ = nullptr;
};

} // namespace vrpacing

#endif
