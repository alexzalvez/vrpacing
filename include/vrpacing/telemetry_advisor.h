#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <deque>
#include <vector>

#include "vrpacing/shared_state.h"

namespace vrpacing {

enum class AdvisorState : int32_t {
    Idle = 0,
    Collecting = 1,
    Sustained = 2,
    NotSustained = 3
};

struct AdvisorReport {
    int32_t state = static_cast<int32_t>(AdvisorState::Idle);
    wchar_t summaryLine[160]{};
    wchar_t detailLine[160]{};
};

struct SessionMetrics {
    uint64_t frameCount = 0;
    double avgFps = 0.0;
    double avgMs = 0.0;
    double p99Ms = 0.0;
    double onePercentLowFps = 0.0;
    double onBudgetPct = 0.0;
    uint64_t stallsOver500Ms = 0;
};

class TelemetryAnalyzer {
public:
    TelemetryAnalyzer() {
        scratch_.reserve(300);
        graphHistoryMs_.fill(0.0f);
        Reset();
    }

    static void ResolveDisplayMode(const SharedState& shm, bool& outIsSsw, double& outTargetHz, double& outPanelHz) {
        const bool manualHalf = (shm.frameGenDivisor > 1.05);
        const bool reportedLowHz = (shm.effectiveHz > 10.0 && shm.effectiveHz <= 60.5);
        outIsSsw = (shm.sswActive != 0) || manualHalf || reportedLowHz;

        if (outIsSsw) {
            if (manualHalf && shm.effectiveHz > 60.5) {
                outTargetHz = shm.effectiveHz * 0.5;
                outPanelHz = shm.effectiveHz;
            } else {
                outTargetHz = shm.effectiveHz;
                outPanelHz = (shm.rawPanelHz > 60.5) ? shm.rawPanelHz : (shm.effectiveHz * 2.0);
            }
        } else {
            outTargetHz = shm.effectiveHz;
            outPanelHz = (shm.rawPanelHz > 60.5) ? shm.rawPanelHz : shm.effectiveHz;
        }
    }

    void Reset() {
        shortWindowMs_.clear();
        evalWindowMs_.clear();
        sessionHist_.fill(0);
        sessionFrameCount_ = 0;
        sessionTotalMs_ = 0.0;
        sessionOnBudgetCount_ = 0;
        sessionStallsOver500Ms_ = 0;
        graphHistoryMs_.fill(0.0f);
        lastPid_ = 0;
        lastAppliedCap_ = 0.0;
        lastDivisor_ = 1.0;
        lastReadIdx_ = 0;
        avgFps_ = 0.0;
        onePercentLowFps_ = 0.0;
        smoothedGraphMs_ = 0.0f;
        initialCollectionDone_ = false;
        hasLatchedVerdict_ = false;
        pendingTicks_ = 0;
        pendingState_ = static_cast<int32_t>(AdvisorState::Idle);
        pendingSummary_[0] = L'\0';

        currentReport_.state = static_cast<int32_t>(AdvisorState::Idle);
        wcscpy_s(currentReport_.summaryLine, L"Advisor: Waiting for VR session...");
        currentReport_.detailLine[0] = L'\0';
    }

    void Ingest(const SharedState& shm) {
        if (shm.activePid == 0 || shm.activePid != lastPid_) {
            const uint32_t newPid = shm.activePid;
            const uint32_t syncIdx = shm.frameTimeWriteIdx % 256u;
            Reset();
            lastPid_ = newPid;
            lastAppliedCap_ = shm.appliedCap;
            lastDivisor_ = shm.frameGenDivisor;
            lastReadIdx_ = syncIdx;
            if (newPid == 0) {
                return;
            }
        }

        if (shm.appliedCap > 0.0) {
            if (lastAppliedCap_ > 0.0 && std::abs(shm.appliedCap - lastAppliedCap_) > 0.5) {
                shortWindowMs_.clear();
                sessionHist_.fill(0);
                sessionFrameCount_ = 0;
                sessionTotalMs_ = 0.0;
                sessionOnBudgetCount_ = 0;
                sessionStallsOver500Ms_ = 0;
                smoothedGraphMs_ = 0.0f;
                graphHistoryMs_.fill(0.0f);
                hasLatchedVerdict_ = false;
                pendingTicks_ = 0;
            }
            lastAppliedCap_ = shm.appliedCap;
            lastDivisor_ = shm.frameGenDivisor;
        }

        const uint32_t writeIdx = shm.frameTimeWriteIdx % 256u;
        const uint32_t count = (writeIdx >= lastReadIdx_)
                                   ? (writeIdx - lastReadIdx_)
                                   : (256u + writeIdx - lastReadIdx_);
        const uint32_t samplesToRead = std::min<uint32_t>(count, 256u);

        double batchSumMs = 0.0;
        uint32_t batchValid = 0;

        for (uint32_t i = 0; i < samplesToRead; ++i) {
            const uint32_t idx = (lastReadIdx_ + i) % 256u;
            const float dtMs = shm.frameTimesMs[idx];

            if (dtMs < 2.0f) {
                continue;
            }
            if (dtMs > 500.0f) {
                if (initialCollectionDone_) {
                    sessionStallsOver500Ms_++;
                }
                continue;
            }

            shortWindowMs_.push_back(dtMs);
            if (shortWindowMs_.size() > 180) {
                shortWindowMs_.pop_front();
            }

            evalWindowMs_.push_back(dtMs);
            if (evalWindowMs_.size() > 300) {
                evalWindowMs_.pop_front();
            }

            if (initialCollectionDone_) {
                const size_t bin = std::min<size_t>(
                    kHistMaxBin,
                    static_cast<size_t>(std::lround(static_cast<double>(dtMs) * 10.0)));
                sessionHist_[bin]++;
                sessionTotalMs_ += static_cast<double>(dtMs);
                sessionFrameCount_++;
                const double targetCapForBudget = (shm.appliedCap > 0.0)
                    ? shm.appliedCap
                    : ((shm.effectiveHz > 10.0) ? shm.effectiveHz : 0.0);
                const double budgetMs = (targetCapForBudget > 0.0) ? ((1000.0 / targetCapForBudget) + 0.5) : 0.0;
                if (budgetMs > 0.0 && static_cast<double>(dtMs) <= budgetMs) {
                    sessionOnBudgetCount_++;
                }
            }

            batchSumMs += dtMs;
            batchValid++;
        }
        lastReadIdx_ = writeIdx;

        if (evalWindowMs_.size() >= 90) {
            initialCollectionDone_ = true;
        }

        ComputeMetrics();

        if (batchValid > 0 && avgFps_ > 1.0) {
            const float batchMeanMs = static_cast<float>(batchSumMs / static_cast<double>(batchValid));
            PushSmoothedGraphSample(shm, batchMeanMs);
        }

        EvaluateAdvisor(shm);
    }

    double GetAvgFps() const { return avgFps_; }
    double GetOnePercentLowFps() const { return onePercentLowFps_; }
    const AdvisorReport& GetReport() const { return currentReport_; }
    const std::array<float, 180>& GetGraphHistory() const { return graphHistoryMs_; }
    size_t GetSampleCount() const { return evalWindowMs_.size(); }

    SessionMetrics GetSessionMetrics() const {
        SessionMetrics out{};
        out.stallsOver500Ms = sessionStallsOver500Ms_;
        if (sessionFrameCount_ == 0 || sessionTotalMs_ <= 0.001) {
            return out;
        }

        out.frameCount = sessionFrameCount_;
        out.avgMs = sessionTotalMs_ / static_cast<double>(sessionFrameCount_);
        out.avgFps = (out.avgMs > 0.001) ? (1000.0 / out.avgMs) : 0.0;
        out.onBudgetPct = (static_cast<double>(sessionOnBudgetCount_) * 100.0) /
                          static_cast<double>(sessionFrameCount_);

        const uint64_t k = std::max<uint64_t>(1, sessionFrameCount_ / 100);
        uint64_t remaining = k;
        double sumWorstMs = 0.0;
        double p99Ms = 0.0;

        for (size_t b = kHistMaxBin + 1; b-- > 0 && remaining > 0;) {
            const uint32_t cnt = sessionHist_[b];
            if (cnt == 0) continue;
            const uint64_t take = std::min<uint64_t>(remaining, static_cast<uint64_t>(cnt));
            const double binMs = static_cast<double>(b) * 0.1;
            sumWorstMs += static_cast<double>(take) * binMs;
            remaining -= take;
            if (remaining == 0) {
                p99Ms = binMs;
            }
        }

        out.p99Ms = p99Ms;
        const double meanWorstMs = sumWorstMs / static_cast<double>(k);
        out.onePercentLowFps = (meanWorstMs > 0.001) ? (1000.0 / meanWorstMs) : 0.0;
        return out;
    }

private:
    static constexpr size_t kHistMaxBin = 5000; // 0.0 ms to 500.0 ms in 0.1 ms bins (~20 KB fixed)

    void PushSmoothedGraphSample(const SharedState& /*shm*/, float batchMeanMs) {
        // Plot measured batch frametimes with light damping and no artificial clamping.
        if (smoothedGraphMs_ <= 0.1f) {
            smoothedGraphMs_ = batchMeanMs;
            graphHistoryMs_.fill(smoothedGraphMs_);
        } else {
            smoothedGraphMs_ = 0.50f * smoothedGraphMs_ + 0.50f * batchMeanMs;
        }

        std::rotate(graphHistoryMs_.begin(), graphHistoryMs_.begin() + 1, graphHistoryMs_.end());
        graphHistoryMs_.back() = smoothedGraphMs_;
    }

    void ComputeMetrics() {
        if (shortWindowMs_.size() >= 15) {
            double sumMs = 0.0;
            for (float dt : shortWindowMs_) {
                sumMs += dt;
            }
            const double meanDt = sumMs / static_cast<double>(shortWindowMs_.size());
            avgFps_ = (meanDt > 0.001) ? (1000.0 / meanDt) : 0.0;
        } else {
            avgFps_ = 0.0;
        }

        if (evalWindowMs_.size() >= 60) {
            scratch_.assign(evalWindowMs_.begin(), evalWindowMs_.end());
            const size_t k = std::max<size_t>(1, evalWindowMs_.size() / 100);
            std::partial_sort(scratch_.begin(), scratch_.begin() + k, scratch_.end(), std::greater<float>());

            double sumWorstMs = 0.0;
            for (size_t i = 0; i < k; ++i) {
                sumWorstMs += scratch_[i];
            }
            const double meanWorstDt = sumWorstMs / static_cast<double>(k);
            onePercentLowFps_ = (meanWorstDt > 0.001) ? (1000.0 / meanWorstDt) : 0.0;
        } else {
            onePercentLowFps_ = (avgFps_ > 0.0) ? avgFps_ : 0.0;
        }
    }

    void EvaluateAdvisor(const SharedState& shm) {
        AdvisorReport rawReport;

        if (shm.activePid == 0 || shm.effectiveHz < 10.0) {
            rawReport.state = static_cast<int32_t>(AdvisorState::Idle);
            swprintf_s(rawReport.summaryLine, L"Advisor: Waiting for VR session...");
            ApplyReportImmediate(rawReport);
            return;
        }

        if (!initialCollectionDone_ || shortWindowMs_.size() < 30) {
            if (!hasLatchedVerdict_) {
                rawReport.state = static_cast<int32_t>(AdvisorState::Collecting);
                const uint32_t pct = static_cast<uint32_t>(std::min<size_t>(99, (evalWindowMs_.size() * 100) / 90));
                swprintf_s(rawReport.summaryLine, L"Advisor: Measuring frame pacing... (%u%%)", pct);
                ApplyReportImmediate(rawReport);
            }
            return;
        }

        bool isSsw = false;
        double targetHz = shm.effectiveHz;
        double panelHz = shm.rawPanelHz;
        ResolveDisplayMode(shm, isSsw, targetHz, panelHz);

        const double cap = (shm.appliedCap > 0.0) ? shm.appliedCap : (targetHz - 0.10);

        const bool wasSustained = hasLatchedVerdict_ && (currentReport_.state == static_cast<int32_t>(AdvisorState::Sustained));
        const double sustainThreshold = wasSustained ? (cap - 3.0) : (cap - 1.5);

        if (cap > 0.0 && avgFps_ >= sustainThreshold) {
            rawReport.state = static_cast<int32_t>(AdvisorState::Sustained);
            if (isSsw) {
                swprintf_s(rawReport.summaryLine,
                           L"Advisor: Target Sustained | %.2f FPS Cap (%.0f/%.0f Hz SSW)",
                           cap, targetHz, panelHz);
            } else {
                swprintf_s(rawReport.summaryLine,
                           L"Advisor: Target Sustained | %.2f FPS Cap (%.0f Hz Native)",
                           cap, panelHz);
            }
        } else {
            rawReport.state = static_cast<int32_t>(AdvisorState::NotSustained);

            if (avgFps_ >= 73.0) {
                constexpr double kPanelModes[] = { 120.0, 100.0, 96.0, 90.0, 80.0, 72.0 };
                double bestNativeHz = 72.0;
                for (double modeHz : kPanelModes) {
                    if (avgFps_ >= (modeHz + 1.0)) {
                        bestNativeHz = modeHz;
                        break;
                    }
                }
                swprintf_s(rawReport.summaryLine,
                           L"Advisor: Try %.0f Hz Native (%.1f FPS) | Or 60/120 Hz SSW (59.9 FPS)",
                           bestNativeHz, bestNativeHz - 0.1);
            } else if (avgFps_ >= 61.0) {
                swprintf_s(rawReport.summaryLine,
                           L"Advisor: Try 60/120 Hz SSW (59.9 FPS) | Or lower res for 72 Hz");
            } else if (avgFps_ >= 37.0) {
                double sswTarget = 36.0;
                double sswPanel = 72.0;
                double sswCap = 35.9;

                if (avgFps_ >= 51.0) {
                    sswTarget = 50.0; sswPanel = 100.0; sswCap = 49.9;
                } else if (avgFps_ >= 49.0) {
                    sswTarget = 48.0; sswPanel = 96.0; sswCap = 47.9;
                } else if (avgFps_ >= 46.0) {
                    sswTarget = 45.0; sswPanel = 90.0; sswCap = 44.9;
                } else if (avgFps_ >= 41.0) {
                    sswTarget = 40.0; sswPanel = 80.0; sswCap = 39.9;
                }

                swprintf_s(rawReport.summaryLine,
                           L"Advisor: Try %.0f/%.0f Hz SSW Always On (%.1f FPS cap)",
                           sswTarget, sswPanel, sswCap);
            } else {
                swprintf_s(rawReport.summaryLine,
                           L"Advisor: Below 36 FPS SSW floor - Reduce resolution or settings");
            }
        }

        if (!hasLatchedVerdict_) {
            hasLatchedVerdict_ = true;
            ApplyReportImmediate(rawReport);
        } else {
            ApplyReportWithHysteresis(rawReport);
        }
    }

    void ApplyReportImmediate(const AdvisorReport& report) {
        currentReport_ = report;
        pendingTicks_ = 0;
        pendingState_ = report.state;
        wcscpy_s(pendingSummary_, report.summaryLine);
    }

    void ApplyReportWithHysteresis(const AdvisorReport& report) {
        if (report.state == currentReport_.state && wcscmp(report.summaryLine, currentReport_.summaryLine) == 0) {
            pendingTicks_ = 0;
            return;
        }

        if (report.state == pendingState_ && wcscmp(report.summaryLine, pendingSummary_) == 0) {
            pendingTicks_++;
            if (pendingTicks_ >= 20) {
                currentReport_ = report;
                pendingTicks_ = 0;
            }
        } else {
            pendingState_ = report.state;
            wcscpy_s(pendingSummary_, report.summaryLine);
            pendingTicks_ = 1;
        }
    }

    std::deque<float> shortWindowMs_;
    std::deque<float> evalWindowMs_;
    std::array<uint32_t, kHistMaxBin + 1> sessionHist_{};
    uint64_t sessionFrameCount_ = 0;
    double sessionTotalMs_ = 0.0;
    uint64_t sessionOnBudgetCount_ = 0;
    uint64_t sessionStallsOver500Ms_ = 0;
    std::array<float, 180> graphHistoryMs_{};
    std::vector<float> scratch_;

    uint32_t lastPid_ = 0;
    double lastAppliedCap_ = 0.0;
    double lastDivisor_ = 1.0;
    uint32_t lastReadIdx_ = 0;

    double avgFps_ = 0.0;
    double onePercentLowFps_ = 0.0;
    float smoothedGraphMs_ = 0.0f;
    bool initialCollectionDone_ = false;
    bool hasLatchedVerdict_ = false;

    AdvisorReport currentReport_;

    uint32_t pendingTicks_ = 0;
    int32_t pendingState_ = static_cast<int32_t>(AdvisorState::Idle);
    wchar_t pendingSummary_[160]{};
};

} // namespace vrpacing
