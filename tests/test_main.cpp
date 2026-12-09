#include <cmath>
#include <cstdint>
#include <exception>
#include <iostream>
#include <string>

#include <cstddef>
#include "vrpacing/frame_limiter_math.h"
#include "vrpacing/hz_tracker.h"
#include "vrpacing/mask_geometry.h"
#include "vrpacing/shared_state.h"
#include "vrpacing/telemetry_advisor.h"
#include "common/pacing_stats.h"
#ifdef _WIN32
#include "common/vrs_filter.h"
#endif

namespace {

int g_failed = 0;

void Check(bool cond, const std::string& name) {
    if (cond) {
        std::cout << "[OK] " << name << "\n";
    } else {
        std::cout << "[FAIL] " << name << "\n";
        ++g_failed;
    }
}

void TestMaskGeometry() {
    vrpacing::EllipseMaskParams p{};
    p.centerX = 0.0f;
    p.centerY = 0.0f;
    p.radiusX = 0.8f;
    p.radiusY = 0.6f;
    p.segments = 64;

    auto tris = vrpacing::BuildEllipseOutsideMaskTriangles(p);
    auto mesh = vrpacing::BuildEllipseOutsideMaskIndexed(p);

    Check(tris.size() == 128, "mask: 2 triangles per segment");
    Check(mesh.vertices.size() == 128, "mask: expected indexed vertices");
    Check(mesh.indices.size() == 384, "mask: expected indices");

    Check(vrpacing::IsPointInsideEllipse(0.0f, 0.0f, p), "mask: center inside");
    Check(!vrpacing::IsPointInsideEllipse(1.0f, 1.0f, p), "mask: corner outside");
}

void TestLimiterMath() {
    vrpacing::LimitInputs in{};
    in.hz = 90.0;
    in.afrMultiplier = 1.0;
    in.frameGenDivisor = 1.0;
    in.offsetFps = 0.1;

    const double target1x = vrpacing::ComputeTargetFps(in);
    Check(std::abs(target1x - 89.9) < 1e-6, "limiter: 1x native panel (89.90 FPS)");

    in.frameGenDivisor = 2.0;
    const double targetHalf = vrpacing::ComputeTargetFps(in);
    Check(std::abs(targetHalf - 44.9) < 1e-6, "limiter: 1/2x fractional cap (44.90 FPS)");

    in.frameGenDivisor = 3.0;
    const double targetThird = vrpacing::ComputeTargetFps(in);
    Check(std::abs(targetThird - 29.9) < 1e-6, "limiter: 1/3x fractional cap (29.90 FPS)");

    in.hz = 0.0;
    Check(vrpacing::ComputeTargetFps(in) == 0.0, "limiter: invalid hz zero");

    const int64_t ticks = vrpacing::ComputeFramePeriodTicks(90.0, 9000000);
    Check(ticks == 100000, "limiter: exact ticks");

    const int64_t ceilTicks = vrpacing::ComputeFramePeriodTicks(44.9, 10000000);
    Check(ceilTicks == 222718, "limiter: fractional period rounds up so FPS never exceeds cap");

    const int64_t next = vrpacing::AdvanceDeadlineNoDrift(1000, 5000, 1000);
    Check(next >= 5000, "limiter: drift-free resync");

    const int64_t slightLate = vrpacing::AdvanceDeadlineNoDrift(1000, 2400, 1000);
    Check(slightLate == 2000, "limiter: sub-period lateness preserves cadence grid");
    const int64_t nextGrid = vrpacing::AdvanceDeadlineNoDrift(slightLate, 2800, 1000);
    Check(nextGrid == 3000, "limiter: next frame stays aligned to cadence grid");

    // Atomic strict upper-bound clock tests (1 tick = 1 us, period = 22272 us)
    const int64_t periodUs = 22272;
    const int64_t firstDeadline = vrpacing::ComputeAtomicDeadline(0, 100000, periodUs);
    Check(firstDeadline == (100000 + periodUs), "limiter: initial atomic deadline schedules one period ahead");

    const int64_t onTime = vrpacing::ComputeAtomicDeadline(100000, 110000, periodUs);
    Check(onTime == (100000 + periodUs), "limiter: on-time frame keeps zero-drift cadence");

    const int64_t gameOverrun = vrpacing::ComputeAtomicDeadline(100000, 125000, periodUs);
    Check(gameOverrun == 125000, "limiter: overrun clamps to now to avoid compressed <period catch-up");

    const int64_t normalWake = vrpacing::ClampPostWakeDeadline(122272, 122275, 250);
    Check(normalWake == 122272, "limiter: normal spin wake jitter preserves zero-drift grid");

    const int64_t preemptedWake = vrpacing::ClampPostWakeDeadline(122272, 124500, 250);
    Check(preemptedWake == 124500, "limiter: OS preemption >0.25ms re-anchors post-wake deadline");
}

void TestHzTracker() {
    vrpacing::HzTracker tracker;
    for (int i = 0; i < 20; ++i) {
        tracker.PushHz(89.9 + ((i % 2) ? 0.1 : -0.1));
    }

    const auto hz = tracker.GetEffectiveHz();
    Check(hz.has_value(), "hz_tracker: effective value available");
    if (hz) {
        Check(*hz > 89.0 && *hz < 91.0, "hz_tracker: stable smoothing");
    }

    vrpacing::LimitInputs in{};
    in.offsetFps = 0.1;
    const double target = tracker.ComputeTargetFps(in);
    Check(target > 88.0 && target < 91.0, "hz_tracker: derived target");
}

void TestSharedStateAbi() {
    Check(sizeof(vrpacing::SharedState) == 1944, "shared_state: fixed 1944-byte size across x86/x64");
    Check(offsetof(vrpacing::SharedState, avgFps) == 336, "shared_state: exact avgFps offset");
}

void TestTelemetryAdvisorMode() {
    vrpacing::SharedState shm{};
    shm.effectiveHz = 90.0;
    shm.rawPanelHz = 90.0;
    shm.frameGenDivisor = 2.0;
    shm.sswActive = 0;

    bool isSsw = false;
    double targetHz = 0.0, panelHz = 0.0;
    vrpacing::TelemetryAnalyzer::ResolveDisplayMode(shm, isSsw, targetHz, panelHz);
    Check(isSsw && std::abs(targetHz - 45.0) < 0.1 && std::abs(panelHz - 90.0) < 0.1,
          "advisor: manual half-rate SSW mode");

    shm.frameGenDivisor = 1.0;
    vrpacing::TelemetryAnalyzer::ResolveDisplayMode(shm, isSsw, targetHz, panelHz);
    Check(!isSsw && std::abs(targetHz - 90.0) < 0.1 && std::abs(panelHz - 90.0) < 0.1,
          "advisor: native refresh mode");

    // Verify full-session metrics (p99, 1% Low, no 100ms drop bias, no artificial graph clamp)
    vrpacing::TelemetryAnalyzer analyzer;
    vrpacing::SharedState s{};
    s.activePid = 4242;
    s.effectiveHz = 60.0;
    s.rawPanelHz = 120.0;
    s.appliedCap = 59.90;
    s.sswActive = 1;
    s.frameGenDivisor = 1.0;

    // Attach analyzer to the new PID at writeIdx=0 before pushing samples
    analyzer.Ingest(s);

    // Warmup (90 frames) + steady session (99 continuous at 16.70ms + 1 load hitch at 150ms + 1 stall at 600ms)
    for (int i = 0; i < 191; ++i) {
        const float dt = (i == 150) ? 150.0f : ((i == 180) ? 600.0f : 16.70f);
        const uint32_t idx = s.frameTimeWriteIdx % 256u;
        s.frameTimesMs[idx] = dt;
        s.frameTimeWriteIdx = (idx + 1u) % 256u;
        if ((i % 10) == 9) {
            analyzer.Ingest(s);
        }
    }
    analyzer.Ingest(s);

    const auto sm = analyzer.GetSessionMetrics();
    Check(sm.frameCount == 99, "advisor: continuous session excludes >100ms hitch from continuous count");
    Check(sm.hitchesOver100Ms == 1, "advisor: counts 100-500ms load hitch separately");
    Check(sm.stallsOver500Ms == 1, "advisor: counts >500ms stall transparently");
    Check(sm.onBudgetPct >= 99.9, "advisor: continuous OnBudget is 100%");
    Check(sm.p99Ms >= 16.6 && sm.p99Ms <= 16.8, "advisor: continuous p99 unaffected by 150ms load hitch");
    Check(sm.onePercentLowFps >= 59.0, "advisor: continuous 1% low unaffected by 150ms load hitch");
    Check(sm.sessionAdvice.find("Session too short") != std::string::npos,
          "advisor: <150 session frames reports session too short");

    // Teardown drop of appliedCap to 0.0 must preserve accumulated session frames
    s.appliedCap = 0.0;
    analyzer.Ingest(s);
    Check(analyzer.GetSessionMetrics().frameCount == 99, "advisor: teardown appliedCap=0 preserves session summary");

    // Verify dominant-regime preservation and full-session SessionAdvice across BetterVR-like teardown flip
    vrpacing::TelemetryAnalyzer dominantTest;
    vrpacing::SharedState b{};
    b.activePid = 5252;
    b.effectiveHz = 45.0;
    b.rawPanelHz = 90.0;
    b.appliedCap = 44.90;
    b.sswActive = 1;
    b.frameGenDivisor = 1.0;
    dominantTest.Ingest(b);

    for (int i = 0; i < 290; ++i) { // 90 warmup + 200 steady 44.90 FPS frames
        const uint32_t idx = b.frameTimeWriteIdx % 256u;
        b.frameTimesMs[idx] = 22.27f;
        b.frameTimeWriteIdx = (idx + 1u) % 256u;
        if ((i % 10) == 9) {
            dominantTest.Ingest(b);
        }
    }
    dominantTest.Ingest(b);

    // Simulate 30 frames of teardown switching appliedCap to 89.90 FPS with slow shutdown frames
    b.effectiveHz = 90.0;
    b.sswActive = 0;
    b.appliedCap = 89.90;
    dominantTest.Ingest(b);
    for (int i = 0; i < 30; ++i) {
        const uint32_t idx = b.frameTimeWriteIdx % 256u;
        b.frameTimesMs[idx] = 25.0f;
        b.frameTimeWriteIdx = (idx + 1u) % 256u;
        if ((i % 10) == 9) {
            dominantTest.Ingest(b);
        }
    }
    dominantTest.Ingest(b);

    const auto domSm = dominantTest.GetSessionMetrics();
    Check(domSm.frameCount == 200, "advisor: dominant session preserved across brief shutdown cap flip");
    Check(domSm.onBudgetPct >= 99.9, "advisor: dominant session OnBudget preserved");
    Check(domSm.sessionAdvice.find("Target Sustained") != std::string::npos &&
          domSm.sessionAdvice.find("44.90 FPS Cap") != std::string::npos,
          "advisor: full-session advice reflects sustained dominant regime");

    // Verify full-session advice still recommends lowering target when continuous gameplay drops
    vrpacing::TelemetryAnalyzer dropTest;
    vrpacing::SharedState d{};
    d.activePid = 6262;
    d.effectiveHz = 45.0;
    d.rawPanelHz = 90.0;
    d.appliedCap = 44.90;
    d.sswActive = 1;
    d.frameGenDivisor = 1.0;
    dropTest.Ingest(d);
    for (int i = 0; i < 290; ++i) { // 90 warmup + 200 continuous 39.2 FPS frames
        const uint32_t idx = d.frameTimeWriteIdx % 256u;
        d.frameTimesMs[idx] = 25.5f;
        d.frameTimeWriteIdx = (idx + 1u) % 256u;
        if ((i % 10) == 9) {
            dropTest.Ingest(d);
        }
    }
    dropTest.Ingest(d);
    const auto dropSm = dropTest.GetSessionMetrics();
    Check(dropSm.onBudgetPct < 1.0 &&
          dropSm.sessionAdvice.find("36/72 Hz SSW") != std::string::npos,
          "advisor: full-session advice recommends step-down when continuous FPS misses target");
}

void TestPacingStats() {
    vrpacing::FrameIntervalStats stats;
    for (int i = 0; i < 99; ++i) {
        stats.AddSample(22.27, 22.27);
    }
    stats.AddSample(21.90, 22.27);
    stats.AddSample(33.30, 22.27);
    stats.AddSample(400.0, 22.27);
    stats.AddSample(600.0, 22.27);

    const auto sum = stats.ComputeSummary();
    Check(sum.frames == 101, "pacing_stats: accumulates <=100ms continuous samples separately");
    Check(sum.hitchesOver100Ms == 1, "pacing_stats: counts 100-500ms hitches");
    Check(sum.stallsOver500Ms == 1, "pacing_stats: counts >500ms stalls");
    Check(sum.underCap == 1, "pacing_stats: counts under-cap intervals below targetPeriod - 0.1ms");
    Check(sum.onBudgetPct >= 98.5 && sum.onBudgetPct <= 99.5, "pacing_stats: exact OnBudget%");
    Check(sum.p99Ms >= 33.2 && sum.p99Ms <= 33.4, "pacing_stats: captures p99 hitch");
}

#ifdef _WIN32
void TestVrsFilter() {
    vrpacing::VrsFilterInput in{};
    in.rtW = 1648;
    in.rtH = 1800;
    in.rtArraySize = 1;
    in.rtSamples = 1;
    in.rtResourceFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    in.validViewDim = true;
    in.rtvSlices = 1;
    in.hasDsv = true;
    in.dsvW = 1648;
    in.dsvH = 1800;
    in.dsvArraySize = 1;
    in.dsvSamples = 1;
    in.targetEyeW = 1648;
    in.targetEyeH = 1800;
    in.allowArrayAndDoubleWide = true;

    const auto okSingle = vrpacing::EvaluateVrsCandidate(in);
    Check(okSingle.accepted && !okSingle.doubleWide && !okSingle.isArray, "vrs_filter: accepts matching single-eye RT");

    in.hasDsv = false;
    Check(!vrpacing::EvaluateVrsCandidate(in).accepted, "vrs_filter: rejects RT without DSV");

    in.hasDsv = true;
    in.rtW = 3296;
    in.dsvW = 3296;
    const auto okDw = vrpacing::EvaluateVrsCandidate(in);
    Check(okDw.accepted && okDw.doubleWide, "vrs_filter: accepts matching double-wide RT");

    Check(vrpacing::IsVrsAutoExcludedExeName(L"hlvr.exe"), "vrs_filter: auto-excludes hlvr.exe");
    Check(vrpacing::IsVrsAutoExcludedExeName(L"thelab.exe"), "vrs_filter: auto-excludes thelab.exe");
    Check(!vrpacing::IsVrsAutoExcludedExeName(L"metroexodus.exe"), "vrs_filter: does not exclude metroexodus.exe");
}
#endif

} // namespace

int main() {
    try {
        TestMaskGeometry();
        TestLimiterMath();
        TestHzTracker();
        TestSharedStateAbi();
        TestTelemetryAdvisorMode();
        TestPacingStats();
#ifdef _WIN32
        TestVrsFilter();
#endif
    } catch (const std::exception& e) {
        std::cout << "[EXCEPTION] " << e.what() << "\n";
        return 1;
    }

    if (g_failed == 0) {
        std::cout << "All unit tests passed.\n";
        return 0;
    }

    std::cout << "Failures: " << g_failed << "\n";
    return 1;
}