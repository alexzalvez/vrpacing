#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace vrpacing {

// Lightweight fixed-bucket frametime histogram for exact session diagnostics without dynamic allocations.
class FrameIntervalStats {
public:
    static constexpr size_t kMaxBin = 1000; // 0.0 to 100.0 ms at 0.1 ms precision

    struct Summary {
        uint64_t frames = 0;
        uint64_t underCap = 0;
        uint64_t hitchesOver100Ms = 0;
        uint64_t stallsOver500Ms = 0;
        double avgMs = 0.0;
        double avgFps = 0.0;
        double p99Ms = 0.0;
        double maxMs = 0.0;
        double onePercentLowFps = 0.0;
        double onBudgetPct = 0.0;
    };

    void Reset() {
        hist_.fill(0);
        frames_ = 0;
        onBudget_ = 0;
        underCap_ = 0;
        hitchesOver100Ms_ = 0;
        stallsOver500Ms_ = 0;
        totalMs_ = 0.0;
        maxMs_ = 0.0;
    }

    void AddSample(double dtMs, double targetPeriodMs) {
        if (dtMs <= 1.0) {
            return;
        }
        if (dtMs > 500.0) {
            stallsOver500Ms_++;
            return;
        }
        if (dtMs > 100.0) {
            hitchesOver100Ms_++;
            return;
        }
        const size_t bin = (std::min)(kMaxBin, static_cast<size_t>(std::lround(dtMs * 10.0)));
        hist_[bin]++;
        frames_++;
        totalMs_ += dtMs;
        if (dtMs > maxMs_) {
            maxMs_ = dtMs;
        }
        if (targetPeriodMs > 0.0) {
            if (dtMs <= (targetPeriodMs + 0.5)) {
                onBudget_++;
            }
            if (dtMs < (targetPeriodMs - 0.1)) {
                underCap_++;
            }
        }
    }

    Summary ComputeSummary() const {
        Summary out{};
        out.frames = frames_;
        out.underCap = underCap_;
        out.hitchesOver100Ms = hitchesOver100Ms_;
        out.stallsOver500Ms = stallsOver500Ms_;
        out.maxMs = maxMs_;
        if (frames_ == 0 || totalMs_ <= 0.001) {
            return out;
        }

        out.avgMs = totalMs_ / static_cast<double>(frames_);
        out.avgFps = (out.avgMs > 0.001) ? (1000.0 / out.avgMs) : 0.0;
        out.onBudgetPct = (static_cast<double>(onBudget_) * 100.0) / static_cast<double>(frames_);

        const uint64_t k = (std::max)(uint64_t{1}, frames_ / 100);
        uint64_t remaining = k;
        double sumWorstMs = 0.0;
        double p99Ms = 0.0;

        for (size_t b = kMaxBin + 1; b-- > 0 && remaining > 0;) {
            const uint32_t cnt = hist_[b];
            if (cnt == 0) continue;
            const uint64_t take = (std::min)(remaining, static_cast<uint64_t>(cnt));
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
    std::array<uint32_t, kMaxBin + 1> hist_{};
    uint64_t frames_ = 0;
    uint64_t onBudget_ = 0;
    uint64_t underCap_ = 0;
    uint64_t hitchesOver100Ms_ = 0;
    uint64_t stallsOver500Ms_ = 0;
    double totalMs_ = 0.0;
    double maxMs_ = 0.0;
};

} // namespace vrpacing
