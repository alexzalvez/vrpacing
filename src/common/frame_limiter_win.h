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
    void RecordRuntimeWait(int64_t waitStartQpc, int64_t waitEndQpc);
    void ResetPhase();
    int64_t QpcFrequency() const { return qpcFreq_; }

private:
    int64_t qpcFreq_ = 0;
    int64_t periodTicks_ = 0;
    int64_t nextDeadline_ = 0;
    int64_t leadMarginTicks_ = 0;
    int64_t blockingThresholdTicks_ = 0;
    int64_t lastRuntimeExitQpc_ = 0;
    double lastTargetFps_ = 0.0;
    bool compositorEdgeLocked_ = false;
    void* timerHandle_ = nullptr;
};

} // namespace vrpacing

#endif
