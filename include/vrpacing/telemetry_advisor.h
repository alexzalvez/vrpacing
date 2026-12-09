#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <deque>
#include <string>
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
    uint64_t hitchesOver100Ms = 0;
    uint64_t stallsOver500Ms = 0;
    double cap = 0.0;
    bool isSsw = false;
    double targetHz = 0.0;
    double panelHz = 0.0;
    std::string capModeLabel;
    std::string sessionAdvice;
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
        currentSession_ = SessionBucket{};
        dominantSession_ = SessionBucket{};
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
            bool isSsw = false;
            double targetHz = shm.effectiveHz;
            double panelHz = shm.rawPanelHz;
            if (shm.effectiveHz >= 10.0) {
                ResolveDisplayMode(shm, isSsw, targetHz, panelHz);
            }

            if (lastAppliedCap_ > 0.0 && std::abs(shm.appliedCap - lastAppliedCap_) > 0.5) {
                if (currentSession_.frameCount > dominantSession_.frameCount) {
                    dominantSession_ = currentSession_;
                }
                currentSession_ = SessionBucket{};
                shortWindowMs_.clear();
                smoothedGraphMs_ = 0.0f;
                graphHistoryMs_.fill(0.0f);
                hasLatchedVerdict_ = false;
                pendingTicks_ = 0;
            }
            lastAppliedCap_ = shm.appliedCap;
            lastDivisor_ = shm.frameGenDivisor;
            currentSession_.cap = shm.appliedCap;
            if (shm.effectiveHz >= 10.0) {
                currentSession_.isSsw = isSsw;
                currentSession_.targetHz = targetHz;
                currentSession_.panelHz = panelHz;
            }
        } else if (currentSession_.targetHz < 10.0 && shm.effectiveHz >= 10.0) {
            bool isSsw = false;
            double targetHz = shm.effectiveHz;
            double panelHz = shm.rawPanelHz;
            ResolveDisplayMode(shm, isSsw, targetHz, panelHz);
            currentSession_.isSsw = isSsw;
            currentSession_.targetHz = targetHz;
            currentSession_.panelHz = panelHz;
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
                    currentSession_.stallsOver500Ms++;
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
                if (dtMs > 100.0f) {
                    currentSession_.hitchesOver100Ms++;
                } else {
                    const size_t bin = std::min<size_t>(
                        kHistMaxBin,
                        static_cast<size_t>(std::lround(static_cast<double>(dtMs) * 10.0)));
                    currentSession_.hist[bin]++;
                    currentSession_.totalMs += static_cast<double>(dtMs);
                    currentSession_.frameCount++;
                    const double targetCapForBudget = (shm.appliedCap > 0.0)
                        ? shm.appliedCap
                        : ((shm.effectiveHz > 10.0) ? shm.effectiveHz : 0.0);
                    const double budgetMs = (targetCapForBudget > 0.0) ? ((1000.0 / targetCapForBudget) + 0.5) : 0.0;
                    if (budgetMs > 0.0 && static_cast<double>(dtMs) <= budgetMs) {
                        currentSession_.onBudgetCount++;
                    }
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
        const SessionBucket& best = (dominantSession_.frameCount > currentSession_.frameCount)
            ? dominantSession_
            : currentSession_;

        SessionMetrics out{};
        out.hitchesOver100Ms = best.hitchesOver100Ms;
        out.stallsOver500Ms = best.stallsOver500Ms;
        out.cap = best.cap;
        out.isSsw = best.isSsw;
        out.targetHz = best.targetHz;
        out.panelHz = best.panelHz;

        if (best.targetHz >= 10.0) {
            char modeBuf[64]{};
            if (best.cap > 0.0) {
                if (best.isSsw) {
                    std::snprintf(modeBuf, sizeof(modeBuf), "%.2f FPS (%.0f/%.0f Hz SSW)", best.cap, best.targetHz, best.panelHz);
                } else {
                    std::snprintf(modeBuf, sizeof(modeBuf), "%.2f FPS (%.0f Hz Native)", best.cap, best.panelHz);
                }
            } else {
                std::snprintf(modeBuf, sizeof(modeBuf), "Uncapped (%.0f Hz)", best.panelHz);
            }
            out.capModeLabel = modeBuf;
        }

        if (best.frameCount == 0 || best.totalMs <= 0.001) {
            out.sessionAdvice = "Session too short (<150 frames)";
            return out;
        }

        out.frameCount = best.frameCount;
        out.avgMs = best.totalMs / static_cast<double>(best.frameCount);
        out.avgFps = (out.avgMs > 0.001) ? (1000.0 / out.avgMs) : 0.0;
        out.onBudgetPct = (static_cast<double>(best.onBudgetCount) * 100.0) /
                          static_cast<double>(best.frameCount);

        const uint64_t k = std::max<uint64_t>(1, best.frameCount / 100);
        uint64_t remaining = k;
        double sumWorstMs = 0.0;
        double p99Ms = 0.0;

        for (size_t b = kHistMaxBin + 1; b-- > 0 && remaining > 0;) {
            const uint32_t cnt = best.hist[b];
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

        if (out.frameCount < 150) {
            out.sessionAdvice = "Session too short (<150 frames)";
        } else if (best.targetHz < 10.0) {
            out.sessionAdvice = "No active display rate recorded";
        } else {
            const double evalCap = (best.cap > 0.0) ? best.cap : (best.targetHz - 0.10);
            const bool sessionSustained = (out.onBudgetPct >= 90.0) ||
                                          (evalCap > 0.0 && out.avgFps >= (evalCap - 1.5));
            const AdvisorReport rep = BuildAdvisorReport(
                best.isSsw, best.targetHz, best.panelHz, evalCap, out.avgFps, sessionSustained);
            std::string advice;
            for (size_t idx = 0; rep.summaryLine[idx] != L'\0'; ++idx) {
                const wchar_t ch = rep.summaryLine[idx];
                advice.push_back((ch <= 0x7Fu) ? static_cast<char>(ch) : '?');
            }
            if (advice.rfind("Advisor: ", 0) == 0) {
                advice.erase(0, 9);
            }
            out.sessionAdvice = advice;
        }
        return out;
    }

private:
    static constexpr size_t kHistMaxBin = 1000; // 0.0 ms to 100.0 ms in 0.1 ms bins (~4 KB fixed; excludes >100ms loads/hitches)

    struct SessionBucket {
        std::array<uint32_t, kHistMaxBin + 1> hist{};
        uint64_t frameCount = 0;
        double totalMs = 0.0;
        uint64_t onBudgetCount = 0;
        uint64_t hitchesOver100Ms = 0;
        uint64_t stallsOver500Ms = 0;
        double cap = 0.0;
        bool isSsw = false;
        double targetHz = 0.0;
        double panelHz = 0.0;
    };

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

    static AdvisorReport BuildAdvisorReport(bool isSsw,
                                            double targetHz,
                                            double panelHz,
                                            double cap,
                                            double avgFps,
                                            bool isSustained) {
        AdvisorReport rawReport;
        if (isSustained) {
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
            return rawReport;
        }

        rawReport.state = static_cast<int32_t>(AdvisorState::NotSustained);

        if (avgFps >= 73.0) {
            constexpr double kPanelModes[] = { 120.0, 100.0, 96.0, 90.0, 80.0, 72.0 };
            double bestNativeHz = 72.0;
            for (double modeHz : kPanelModes) {
                if (avgFps >= (modeHz + 1.0)) {
                    bestNativeHz = modeHz;
                    break;
                }
            }
            swprintf_s(rawReport.summaryLine,
                       L"Advisor: Try %.0f Hz Native (%.1f FPS) | Or 60/120 Hz SSW (59.9 FPS)",
                       bestNativeHz, bestNativeHz - 0.1);
        } else if (avgFps >= 61.0) {
            swprintf_s(rawReport.summaryLine,
                       L"Advisor: Try 60/120 Hz SSW (59.9 FPS) | Or lower res for 72 Hz");
        } else if (avgFps >= 37.0) {
            double sswTarget = 36.0;
            double sswPanel = 72.0;
            double sswCap = 35.9;

            if (avgFps >= 51.0) {
                sswTarget = 50.0; sswPanel = 100.0; sswCap = 49.9;
            } else if (avgFps >= 49.0) {
                sswTarget = 48.0; sswPanel = 96.0; sswCap = 47.9;
            } else if (avgFps >= 46.0) {
                sswTarget = 45.0; sswPanel = 90.0; sswCap = 44.9;
            } else if (avgFps >= 41.0) {
                sswTarget = 40.0; sswPanel = 80.0; sswCap = 39.9;
            }

            swprintf_s(rawReport.summaryLine,
                       L"Advisor: Try %.0f/%.0f Hz SSW Always On (%.1f FPS cap)",
                       sswTarget, sswPanel, sswCap);
        } else {
            swprintf_s(rawReport.summaryLine,
                       L"Advisor: Below 36 FPS SSW floor - Reduce resolution or settings");
        }
        return rawReport;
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
        const bool isSustained = (cap > 0.0 && avgFps_ >= sustainThreshold);
        rawReport = BuildAdvisorReport(isSsw, targetHz, panelHz, cap, avgFps_, isSustained);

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
    SessionBucket currentSession_{};
    SessionBucket dominantSession_{};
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
