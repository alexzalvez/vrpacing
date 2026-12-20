#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <unknwn.h>
#include <d3d11.h>
#include <d3d12.h>
#include <wrl/client.h>

#ifndef XR_USE_GRAPHICS_API_D3D12
#define XR_USE_GRAPHICS_API_D3D12
#endif
#include <openxr/openxr.h>
#include <openxr/openxr_loader_negotiation.h>
#include <openxr/openxr_platform.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <mutex>
#include <queue>
#include <string>
#include <unordered_map>
#include <vector>

#include "common/config_json.h"
#include "common/frame_limiter_win.h"
#include "common/logging_win.h"
#include "common/pacing_stats.h"
#include "common/shared_memory_win.h"
#include "common/visibility_mask.h"
#include "common/vrs_filter.h"
#include "gfx/nis_upscaler_d3d11.h"
#include "gfx/d3d12_upscaler_bridge.h"
#include "gfx/vrs_foveated_d3d11.h"
#include "gfx/vrs_foveated_d3d12.h"
#include "openxr/vulkan_layer.h"
#include "vrpacing/frame_limiter_math.h"
#include "vrpacing/hz_tracker.h"

using Microsoft::WRL::ComPtr;

namespace vrpacing {

std::atomic<bool> g_openXrD3D11Active{ false };
std::atomic<bool> g_openXrSessionActive{ false };

namespace {

PFN_xrGetInstanceProcAddr g_nextGetInstanceProcAddr = nullptr;
PFN_xrCreateSession g_nextCreateSession = nullptr;
PFN_xrDestroySession g_nextDestroySession = nullptr;
PFN_xrDestroyInstance g_nextDestroyInstance = nullptr;
PFN_xrEnumerateViewConfigurationViews g_nextEnumerateViewConfigurationViews = nullptr;
PFN_xrCreateSwapchain g_nextCreateSwapchain = nullptr;
PFN_xrDestroySwapchain g_nextDestroySwapchain = nullptr;
PFN_xrEnumerateSwapchainImages g_nextEnumerateSwapchainImages = nullptr;
PFN_xrAcquireSwapchainImage g_nextAcquireSwapchainImage = nullptr;
PFN_xrWaitSwapchainImage g_nextWaitSwapchainImage = nullptr;
PFN_xrReleaseSwapchainImage g_nextReleaseSwapchainImage = nullptr;
PFN_xrEndFrame g_nextEndFrame = nullptr;
PFN_xrWaitFrame g_nextWaitFrame = nullptr;
PFN_xrGetVisibilityMaskKHR g_nextGetVisibilityMaskKHR = nullptr;
PFN_xrLocateViews g_nextLocateViews = nullptr;
PFN_xrPollEvent g_nextPollEvent = nullptr;
PFN_xrCreateReferenceSpace g_nextCreateReferenceSpace = nullptr;
PFN_xrDestroySpace g_nextDestroySpace = nullptr;

struct ProxySwapchain {
    XrSwapchain realSwapchain = XR_NULL_HANDLE;
    bool isD3D12 = false;
    std::vector<ComPtr<ID3D11Texture2D>> appTextures;
    std::vector<ComPtr<ID3D11Texture2D>> realTextures;
    std::vector<ComPtr<ID3D12Resource>> appTextures12;
    std::vector<ComPtr<ID3D12Resource>> realTextures12;
    std::queue<uint32_t> acquiredIndices;
    uint32_t appWidth = 0;
    uint32_t appHeight = 0;
    uint32_t realWidth = 0;
    uint32_t realHeight = 0;
    uint32_t arraySize = 1;
    int64_t format = 0;
    uint32_t sampleCount = 1;
    bool lastUsedAsQuad = false;
    bool lastReleaseWas1to1 = false;
};

std::mutex g_layerMutex;
std::unordered_map<XrSwapchain, ProxySwapchain> g_swapchains;

struct EyeTangents {
    float minX = -0.85f;
    float maxX = 0.85f;
    float minY = -0.85f;
    float maxY = 0.85f;
    bool valid = false;
};

XrSession g_activeSession = XR_NULL_HANDLE;
EyeTangents g_eyeTangents[2];
std::atomic<bool> g_pendingMaskEvent[2]{ false, false };
std::atomic<XrTime> g_lastPredictedDisplayTime{ 1 };
std::atomic<bool> g_maskWasActiveInSession{ false };

std::atomic<bool> g_vdxrBridgeStandby{ false };
std::atomic<bool> g_vdxrBridgeActive{ false };
std::atomic<uint32_t> g_vdxrWarmupFrames{ 0 };

RuntimeConfig g_cfg;
FrameLimiterWin g_limiter;
HzTracker g_hzTracker;
NisUpscalerD3D11 g_upscaler;
SharedMemoryClient g_shm;

ComPtr<ID3D11Device> g_d3d11Device;
ComPtr<ID3D11DeviceContext> g_d3d11Context;
ComPtr<ID3D12Device> g_d3d12Device;
ComPtr<ID3D12CommandQueue> g_d3d12Queue;
D3D12UpscalerBridge g_d3d12Bridge;
bool g_d3d12Use11On12 = false;

uint32_t g_lastInW = 0;
uint32_t g_lastInH = 0;
uint32_t g_lastOutW = 0;
uint32_t g_lastOutH = 0;
uint32_t g_lastFormat = 0;
int32_t g_upscaleStatus = 0;
int32_t g_lastHResult = 0;
uint32_t g_nativeViewW = 0;
uint32_t g_nativeViewH = 0;
uint32_t g_vrsTargetEyeW = 0;
uint32_t g_vrsTargetEyeH = 0;
bool g_vrsLastEnabled = false;
int g_vrsLastDebugMode = -1;

struct VrsLoggedEyeRes {
    uint32_t w;
    uint32_t h;
};
std::mutex g_vrsLogMutex;
std::vector<VrsLoggedEyeRes> g_vrsLoggedEyeResolutions;

void ResetVrsTargetEyeLogHistory() {
    std::lock_guard<std::mutex> lock(g_vrsLogMutex);
    g_vrsLoggedEyeResolutions.clear();
}

bool ShouldLogVrsTargetEye(uint32_t w, uint32_t h) {
    if (g_cfg.logging.level == "debug" || g_cfg.logging.level == "DEBUG" || g_cfg.logging.level == "Debug") {
        return true;
    }
    std::lock_guard<std::mutex> lock(g_vrsLogMutex);
    for (const auto& entry : g_vrsLoggedEyeResolutions) {
        if (entry.w == w && entry.h == h) {
            return false;
        }
    }
    if (g_vrsLoggedEyeResolutions.size() < 32) {
        g_vrsLoggedEyeResolutions.push_back({ w, h });
    }
    return true;
}

struct OpenXrPacingDiagnostics {
    uint64_t runtimeUnderCapCount = 0;
    uint64_t hmdFrames = 0;
    uint64_t hmdDroppedSlots = 0;
    double hmdMaxGapMs = 0.0;
    double lastDisplayPeriodMs = 0.0;
    double lastExpectedPeriodMs = 0.0;
    double endTargetPeriodMs = 0.0;
    int64_t qpcFreq = 0;
    int64_t lastEndFrameQpc = 0;
    bool warmupReady = false;
    XrTime prevPredictedDisplayTime = 0;
    FrameIntervalStats endFrameStats;

    void Reset() {
        runtimeUnderCapCount = 0;
        hmdFrames = 0;
        hmdDroppedSlots = 0;
        hmdMaxGapMs = 0.0;
        lastDisplayPeriodMs = 0.0;
        lastExpectedPeriodMs = 0.0;
        endTargetPeriodMs = 0.0;
        lastEndFrameQpc = 0;
        warmupReady = false;
        prevPredictedDisplayTime = 0;
        endFrameStats.Reset();
    }
} g_xrPacingDiag;

void SetOpenXrSessionActive(bool active) {
    g_openXrSessionActive.store(active, std::memory_order_relaxed);
    GetOpenXrVulkanSync().openXrSessionActive.store(active, std::memory_order_relaxed);
}

void RecordOpenXrEndFrameTiming() {
    if (!g_xrPacingDiag.warmupReady) {
        g_xrPacingDiag.lastEndFrameQpc = 0;
        return;
    }
    if (GetOpenXrVulkanSync().vulkanPresentActive.load(std::memory_order_relaxed)) {
        return;
    }
    if (g_xrPacingDiag.qpcFreq == 0) {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        g_xrPacingDiag.qpcFreq = f.QuadPart;
    }
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    if (g_xrPacingDiag.qpcFreq > 0 && g_xrPacingDiag.lastEndFrameQpc > 0) {
        const double dtMs = (static_cast<double>(now.QuadPart - g_xrPacingDiag.lastEndFrameQpc) * 1000.0) /
                            static_cast<double>(g_xrPacingDiag.qpcFreq);
        g_xrPacingDiag.endFrameStats.AddSample(dtMs, g_xrPacingDiag.endTargetPeriodMs);
    }
    g_xrPacingDiag.lastEndFrameQpc = now.QuadPart;
}

std::atomic<uint64_t> g_visMaskCallsD3D11{ 0 };

bool IsCurrentProcessBlacklisted() {
    static int s_cached = -1;
    if (s_cached != -1) return (s_cached == 1);

    wchar_t modPath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, modPath, MAX_PATH);
    std::wstring p(modPath);
    const auto pos = p.find_last_of(L"\\/");
    if (pos != std::wstring::npos) p = p.substr(pos + 1);
    std::transform(p.begin(), p.end(), p.begin(), ::towlower);

    if (p == L"cemu.exe" || p == L"ofxrbridgetray.exe" || p == L"ofxrbridge.exe") {
        s_cached = 1;
        return true;
    }
    s_cached = 0;
    return false;
}

void FlushOpenXrDiagnosticsLog() {
    if (IsCurrentProcessBlacklisted() || g_limiter.QpcFrequency() <= 0) {
        return;
    }
    const auto endSum = g_xrPacingDiag.endFrameStats.ComputeSummary();
    if (g_xrPacingDiag.hmdFrames == 0 && endSum.frames == 0 && g_limiter.GetLimiterFrames() == 0) {
        return;
    }

    const double dropPct = (g_xrPacingDiag.hmdFrames > 0)
        ? ((static_cast<double>(g_xrPacingDiag.hmdDroppedSlots) * 100.0) / static_cast<double>(g_xrPacingDiag.hmdFrames))
        : 0.0;

    char diagBuf[448]{};
    std::snprintf(diagBuf, sizeof(diagBuf),
                  "OpenXR Pacing Diagnostics: MaxTimerWakeOvershootUs=%.1f | LimiterUnderCap=%llu/%llu | RuntimeUnderCap=%llu | HmdDropped=%llu/%llu (%.2f%%, MaxGap=%.1fms, Period=%.1f/%.1fms) | EndFrame(n=%llu, Avg=%.2fms, p99=%.1fms, 1%%Low=%.1f, OnBudget=%.1f%%, Hitches=%llu)",
                  g_limiter.GetMaxTimerWakeOvershootUs(),
                  static_cast<unsigned long long>(g_limiter.GetLimiterUnderCapCount()),
                  static_cast<unsigned long long>(g_limiter.GetLimiterFrames()),
                  static_cast<unsigned long long>(g_xrPacingDiag.runtimeUnderCapCount),
                  static_cast<unsigned long long>(g_xrPacingDiag.hmdDroppedSlots),
                  static_cast<unsigned long long>(g_xrPacingDiag.hmdFrames),
                  dropPct,
                  g_xrPacingDiag.hmdMaxGapMs,
                  g_xrPacingDiag.lastDisplayPeriodMs,
                  g_xrPacingDiag.lastExpectedPeriodMs,
                  static_cast<unsigned long long>(endSum.frames),
                  endSum.avgMs,
                  endSum.p99Ms,
                  endSum.onePercentLowFps,
                  endSum.onBudgetPct,
                  static_cast<unsigned long long>(endSum.hitchesOver100Ms));
    LogMessage(LogLevel::Info, diagBuf);
    g_xrPacingDiag.Reset();
    g_limiter.ResetDiagnostics();
    g_limiter.ResetPhase();
}

bool IsCurrentProcessVrsAutoExcluded() {
    static int s_exeCached = -1;
    if (s_exeCached == -1) {
        wchar_t modPath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, modPath, MAX_PATH);
        std::wstring p(modPath);
        const auto pos = p.find_last_of(L"\\/");
        if (pos != std::wstring::npos) p = p.substr(pos + 1);
        std::transform(p.begin(), p.end(), p.begin(), ::towlower);

        if (IsVrsAutoExcludedExeName(p)) {
            s_exeCached = 1;
            std::string utf8Name;
            const int n = WideCharToMultiByte(CP_UTF8, 0, p.c_str(), -1, nullptr, 0, nullptr, nullptr);
            if (n > 1) {
                utf8Name.resize(static_cast<size_t>(n - 1));
                WideCharToMultiByte(CP_UTF8, 0, p.c_str(), -1, utf8Name.data(), n, nullptr, nullptr);
            }
            LogMessage(LogLevel::Info, "OpenXR Layer: VRS auto-excluded for " + utf8Name + " (NIS, SMAA and Pacing remain active).");
        } else {
            s_exeCached = 0;
        }
    }
    if (s_exeCached == 1) {
        return true;
    }

    if (GetModuleHandleW(L"RealVR64.dll") != nullptr || GetModuleHandleW(L"RealVR32.dll") != nullptr) {
        static std::atomic<bool> s_realVrLogged{ false };
        if (!s_realVrLogged.exchange(true, std::memory_order_relaxed)) {
            LogMessage(LogLevel::Info, "OpenXR Layer: RealVR64.dll detected (Luke Ross interop). VRS auto-excluded; NIS, SMAA and Pacing remain active.");
        }
        return true;
    }
    return false;
}

#ifdef _WIN64
constexpr const wchar_t* kVrpHookDllName = L"VRPacingHook.dll";
#else
constexpr const wchar_t* kVrpHookDllName = L"VRPacingHook32.dll";
#endif

bool IsOpenCompositeActive() {
    if (GetModuleHandleW(L"openvr_api.dll") == nullptr) {
        return false;
    }
    HMODULE hHook = GetModuleHandleW(kVrpHookDllName);
    if (!hHook) {
        return false;
    }
    using IsUsedFn = bool(__cdecl*)();
    auto fn = reinterpret_cast<IsUsedFn>(GetProcAddress(hHook, "VRPacingHook_IsOpenVrUsed"));
    return (fn != nullptr) && fn();
}

void EnsureHookDllLoadedForVdxrBridge() {
    HMODULE hSelf = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&EnsureHookDllLoadedForVdxrBridge), &hSelf)) {
        return;
    }

    wchar_t layerPath[MAX_PATH]{};
    if (!GetModuleFileNameW(hSelf, layerPath, MAX_PATH)) {
        return;
    }

    std::wstring dir(layerPath);
    const auto pos = dir.find_last_of(L"\\/");
    if (pos != std::wstring::npos) {
        dir.resize(pos);
    }

    const std::wstring hookPath = dir + L"\\" + kVrpHookDllName;
    HMODULE hHook = LoadLibraryW(hookPath.c_str());
    if (hHook) {
        using RefreshFn = void(__cdecl*)();
        auto fn = reinterpret_cast<RefreshFn>(GetProcAddress(hHook, "VRPacingHook_RefreshHooks"));
        if (fn) {
            fn();
        }
#ifdef _WIN64
        LogMessage(LogLevel::Info, "OpenXR Layer (Pure VDXR Bridge): Linked VRPacingHook.dll for post-render D3D11 NIS upscaling.");
#else
        LogMessage(LogLevel::Info, "OpenXR Layer (Pure VDXR Bridge): Linked VRPacingHook32.dll for post-render D3D11 NIS upscaling.");
#endif
    }
}

void EnsureInit() {
    static std::once_flag flag;
    std::call_once(flag, []() {
        InitLogging();
        g_cfg = LoadConfig();
        g_limiter.Initialize();
        LogMessage(LogLevel::Info, "OpenXR Layer initialized.");
    });
}

void PopulateTangentsIfNeeded(XrSession session, XrViewConfigurationType viewConfigurationType, uint32_t viewIndex,
                              float& minX, float& maxX, float& minY, float& maxY) {
    std::lock_guard<std::mutex> lock(g_layerMutex);
    if (viewIndex < 2 && g_eyeTangents[viewIndex].valid) {
        minX = g_eyeTangents[viewIndex].minX;
        maxX = g_eyeTangents[viewIndex].maxX;
        minY = g_eyeTangents[viewIndex].minY;
        maxY = g_eyeTangents[viewIndex].maxY;
        return;
    }

    if (session != XR_NULL_HANDLE && g_nextCreateReferenceSpace && g_nextLocateViews && g_nextDestroySpace) {
        XrReferenceSpaceCreateInfo spaceInfo{ XR_TYPE_REFERENCE_SPACE_CREATE_INFO };
        spaceInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
        spaceInfo.poseInReferenceSpace.orientation.w = 1.0f;
        XrSpace viewSpace = XR_NULL_HANDLE;
        if (XR_SUCCEEDED(g_nextCreateReferenceSpace(session, &spaceInfo, &viewSpace)) && viewSpace != XR_NULL_HANDLE) {
            XrViewLocateInfo locateInfo{ XR_TYPE_VIEW_LOCATE_INFO };
            locateInfo.viewConfigurationType = viewConfigurationType;
            locateInfo.displayTime = g_lastPredictedDisplayTime.load(std::memory_order_relaxed);
            locateInfo.space = viewSpace;

            XrViewState viewState{ XR_TYPE_VIEW_STATE };
            uint32_t viewCount = 0;
            XrView tmpViews[2] = { { XR_TYPE_VIEW }, { XR_TYPE_VIEW } };
            if (XR_SUCCEEDED(g_nextLocateViews(session, &locateInfo, &viewState, 2, &viewCount, tmpViews))) {
                for (uint32_t v = 0; v < (std::min)(viewCount, 2u); ++v) {
                    const float l = std::tan(tmpViews[v].fov.angleLeft);
                    const float r = std::tan(tmpViews[v].fov.angleRight);
                    const float d = std::tan(tmpViews[v].fov.angleDown);
                    const float u = std::tan(tmpViews[v].fov.angleUp);
                    if ((r - l) > 0.1f && (u - d) > 0.1f) {
                        g_eyeTangents[v].minX = l;
                        g_eyeTangents[v].maxX = r;
                        g_eyeTangents[v].minY = d;
                        g_eyeTangents[v].maxY = u;
                        g_eyeTangents[v].valid = true;
                    }
                }
                if (viewIndex < 2 && g_eyeTangents[viewIndex].valid) {
                    minX = g_eyeTangents[viewIndex].minX;
                    maxX = g_eyeTangents[viewIndex].maxX;
                    minY = g_eyeTangents[viewIndex].minY;
                    maxY = g_eyeTangents[viewIndex].maxY;
                }
            }
            g_nextDestroySpace(viewSpace);
        }
    }
}

XrResult XRAPI_CALL Impl_xrGetVisibilityMaskKHR(
    XrSession session,
    XrViewConfigurationType viewConfigurationType,
    uint32_t viewIndex,
    XrVisibilityMaskTypeKHR visibilityMaskType,
    XrVisibilityMaskKHR* visibilityMask) {
    EnsureInit();
    if (!visibilityMask) return XR_ERROR_VALIDATION_FAILURE;

    if (g_d3d12Device) {
        VrsFoveatedD3D12::Instance().RecordVisibilityMaskCall();
    } else {
        g_visMaskCallsD3D11.fetch_add(1, std::memory_order_relaxed);
    }

    g_shm.SyncConfig(g_cfg);

    if (IsCurrentProcessBlacklisted() || IsOpenCompositeActive()) {
        if (IsOpenCompositeActive()) {
            static std::atomic<bool> s_ocLogged{ false };
            if (!s_ocLogged.exchange(true)) {
                LogMessage(LogLevel::Info, "OpenXR Layer: OpenComposite detected (openvr_api.dll). Fixed Foveated Rendering (VRS) and Circular Mask automatically excluded; NIS and Pacing active.");
            }
        }
        if (g_nextGetVisibilityMaskKHR) {
            return g_nextGetVisibilityMaskKHR(session, viewConfigurationType, viewIndex, visibilityMaskType, visibilityMask);
        }
        visibilityMask->vertexCountOutput = 0;
        visibilityMask->indexCountOutput = 0;
        return XR_SUCCESS;
    }

    float minX = -0.85f, maxX = 0.85f, minY = -0.85f, maxY = 0.85f;
    PopulateTangentsIfNeeded(session, viewConfigurationType, viewIndex, minX, maxX, minY, maxY);

    VisibilityMaskKind kind{};
    bool validKind = true;
    if (visibilityMaskType == XR_VISIBILITY_MASK_TYPE_VISIBLE_TRIANGLE_MESH_KHR) {
        kind = VisibilityMaskKind::VisibleTriangles;
    } else if (visibilityMaskType == XR_VISIBILITY_MASK_TYPE_HIDDEN_TRIANGLE_MESH_KHR) {
        kind = VisibilityMaskKind::HiddenTriangles;
    } else if (visibilityMaskType == XR_VISIBILITY_MASK_TYPE_LINE_LOOP_KHR) {
        kind = VisibilityMaskKind::LineLoop;
    } else {
        validKind = false;
    }

    if (!g_cfg.mask.enabled) {
        if (!g_maskWasActiveInSession.load(std::memory_order_relaxed)) {
            if (g_nextGetVisibilityMaskKHR) {
                return g_nextGetVisibilityMaskKHR(session, viewConfigurationType, viewIndex, visibilityMaskType, visibilityMask);
            }
            visibilityMask->vertexCountOutput = 0;
            visibilityMask->indexCountOutput = 0;
            return XR_SUCCESS;
        }

        if (!validKind || kind == VisibilityMaskKind::LineLoop) {
            visibilityMask->vertexCountOutput = 0;
            visibilityMask->indexCountOutput = 0;
            return XR_SUCCESS;
        }

        GeneratedVisibilityMask resetMask = GenerateResetMaskTangentSpace(kind, minX, maxX, minY, maxY);
        visibilityMask->vertexCountOutput = static_cast<uint32_t>(resetMask.vertices.size());
        visibilityMask->indexCountOutput = static_cast<uint32_t>(resetMask.indices.size());
        if (visibilityMask->vertexCapacityInput == 0 || visibilityMask->indexCapacityInput == 0 ||
            !visibilityMask->vertices || !visibilityMask->indices) {
            return XR_SUCCESS;
        }
        if (visibilityMask->vertexCapacityInput < visibilityMask->vertexCountOutput ||
            visibilityMask->indexCapacityInput < visibilityMask->indexCountOutput) {
            return XR_ERROR_SIZE_INSUFFICIENT;
        }
        for (size_t i = 0; i < resetMask.vertices.size(); ++i) {
            visibilityMask->vertices[i] = { resetMask.vertices[i].x, resetMask.vertices[i].y };
        }
        for (size_t i = 0; i < resetMask.indices.size(); ++i) {
            visibilityMask->indices[i] = resetMask.indices[i];
        }
        return XR_SUCCESS;
    }

    if (!validKind) {
        visibilityMask->vertexCountOutput = 0;
        visibilityMask->indexCountOutput = 0;
        return XR_SUCCESS;
    }

    constexpr uint32_t kSeg = 256;
    uint32_t reqVerts = 0;
    uint32_t reqIndices = 0;
    GetCircularMaskCounts(kind, kSeg, reqVerts, reqIndices);

    visibilityMask->vertexCountOutput = reqVerts;
    visibilityMask->indexCountOutput = reqIndices;

    if (visibilityMask->vertexCapacityInput == 0 || visibilityMask->indexCapacityInput == 0 ||
        !visibilityMask->vertices || !visibilityMask->indices) {
        return XR_SUCCESS;
    }

    if (visibilityMask->vertexCapacityInput < reqVerts || visibilityMask->indexCapacityInput < reqIndices) {
        return XR_ERROR_SIZE_INSUFFICIENT;
    }

    if (kind != VisibilityMaskKind::LineLoop) {
        g_maskWasActiveInSession.store(true, std::memory_order_relaxed);
    }

    GeneratedVisibilityMask gen = GenerateCircularMaskTangentSpace(kind, minX, maxX, minY, maxY, kSeg);
    for (size_t i = 0; i < gen.vertices.size(); ++i) {
        visibilityMask->vertices[i] = { gen.vertices[i].x, gen.vertices[i].y };
    }
    for (size_t i = 0; i < gen.indices.size(); ++i) {
        visibilityMask->indices[i] = gen.indices[i];
    }

    static std::atomic<bool> s_loggedEye[2]{ false, false };
    if (viewIndex < 2 && !s_loggedEye[viewIndex].exchange(true)) {
        LogMessage(LogLevel::Info, "OpenXR Layer: Pre-Render Circular Visibility Mask (r=1.00, 256 seg) applied to eye " +
                   std::to_string(viewIndex) + " Tangents=[" + std::to_string(minX) + ", " + std::to_string(maxX) +
                   ", " + std::to_string(minY) + ", " + std::to_string(maxY) + "]");
    }

    return XR_SUCCESS;
}

XrResult XRAPI_CALL Impl_xrLocateViews(
    XrSession session,
    const XrViewLocateInfo* viewLocateInfo,
    XrViewState* viewState,
    uint32_t viewCapacityInput,
    uint32_t* viewCountOutput,
    XrView* views) {
    if (!g_nextLocateViews) return XR_ERROR_HANDLE_INVALID;
    XrResult res = g_nextLocateViews(session, viewLocateInfo, viewState, viewCapacityInput, viewCountOutput, views);
    if (XR_SUCCEEDED(res) && views && viewCountOutput && !IsCurrentProcessBlacklisted() && !IsOpenCompositeActive()) {
        const uint32_t count = (std::min)(*viewCountOutput, 2u);
        for (uint32_t i = 0; i < count; ++i) {
            const float l = std::tan(views[i].fov.angleLeft);
            const float r = std::tan(views[i].fov.angleRight);
            const float d = std::tan(views[i].fov.angleDown);
            const float u = std::tan(views[i].fov.angleUp);
            if ((r - l) > 0.1f && (u - d) > 0.1f) {
                std::lock_guard<std::mutex> lock(g_layerMutex);
                const bool wasValid = g_eyeTangents[i].valid;
                const bool changed = wasValid && (
                                     std::abs(g_eyeTangents[i].minX - l) > 0.005f ||
                                     std::abs(g_eyeTangents[i].maxX - r) > 0.005f ||
                                     std::abs(g_eyeTangents[i].minY - d) > 0.005f ||
                                     std::abs(g_eyeTangents[i].maxY - u) > 0.005f);
                g_eyeTangents[i].minX = l;
                g_eyeTangents[i].maxX = r;
                g_eyeTangents[i].minY = d;
                g_eyeTangents[i].maxY = u;
                g_eyeTangents[i].valid = true;
                if (changed && g_cfg.mask.enabled) {
                    g_pendingMaskEvent[i].store(true, std::memory_order_relaxed);
                }
            }
        }
    }
    return res;
}

XrResult XRAPI_CALL Impl_xrPollEvent(XrInstance instance, XrEventDataBuffer* eventData) {
    if (eventData && g_activeSession != XR_NULL_HANDLE && !IsCurrentProcessBlacklisted() && !IsOpenCompositeActive()) {
        for (uint32_t eye = 0; eye < 2; ++eye) {
            if (g_pendingMaskEvent[eye].exchange(false, std::memory_order_relaxed)) {
                auto* ev = reinterpret_cast<XrEventDataVisibilityMaskChangedKHR*>(eventData);
                ev->type = XR_TYPE_EVENT_DATA_VISIBILITY_MASK_CHANGED_KHR;
                ev->next = nullptr;
                ev->session = g_activeSession;
                ev->viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                ev->viewIndex = eye;
                return XR_SUCCESS;
            }
        }
    }
    return g_nextPollEvent ? g_nextPollEvent(instance, eventData) : XR_EVENT_UNAVAILABLE;
}

XrResult XRAPI_CALL Impl_xrCreateSession(XrInstance instance, const XrSessionCreateInfo* createInfo, XrSession* session) {
    EnsureInit();
    if (!createInfo || !session || !g_nextCreateSession) return XR_ERROR_VALIDATION_FAILURE;

    g_cfg = LoadConfig();
    g_d3d11Device.Reset();
    g_d3d11Context.Reset();
    g_d3d12Bridge.Reset();
    g_d3d12Use11On12 = false;
    g_d3d12Queue.Reset();
    g_d3d12Device.Reset();
    g_vdxrBridgeStandby.store(false, std::memory_order_relaxed);
    g_vdxrBridgeActive.store(false, std::memory_order_relaxed);
    g_vdxrWarmupFrames.store(0, std::memory_order_relaxed);

    const auto* next = reinterpret_cast<const XrBaseInStructure*>(createInfo->next);
    while (next) {
        if (next->type == XR_TYPE_GRAPHICS_BINDING_D3D11_KHR) {
            const auto* d3d = reinterpret_cast<const XrGraphicsBindingD3D11KHR*>(next);
            if (d3d->device) {
                g_d3d11Device = d3d->device;
                g_d3d11Device->GetImmediateContext(g_d3d11Context.ReleaseAndGetAddressOf());
                LogMessage(LogLevel::Info, "OpenXR Layer: Captured ID3D11Device in xrCreateSession.");

                if (!IsCurrentProcessBlacklisted()) {
                    g_openXrD3D11Active.store(true, std::memory_order_relaxed);
                    g_shm.OpenOrCreate();
                    g_shm.SetOpenXrD3D11Pid(GetCurrentProcessId());
                }
            }
            break;
        } else if (next->type == XR_TYPE_GRAPHICS_BINDING_D3D12_KHR) {
            const auto* d3d12 = reinterpret_cast<const XrGraphicsBindingD3D12KHR*>(next);
            if (d3d12->device) {
                g_d3d12Device = d3d12->device;
                g_d3d12Queue = d3d12->queue;
                LogMessage(LogLevel::Info, "OpenXR Layer: Captured ID3D12Device in xrCreateSession.");
                if (!IsCurrentProcessBlacklisted() && !IsOpenCompositeActive() && !IsCurrentProcessVrsAutoExcluded()) {
                    VrsFoveatedD3D12::Instance().OnSessionCreated(g_d3d12Device.Get(), g_cfg.vrs12.extraFormats);
                }
            }
            break;
        }
        next = next->next;
    }

    if (!g_d3d11Device) {
        g_openXrD3D11Active.store(false, std::memory_order_relaxed);
    }

    XrResult res = g_nextCreateSession(instance, createInfo, session);
    if (XR_SUCCEEDED(res) && session) {
        {
            std::lock_guard<std::mutex> lock(g_layerMutex);
            g_activeSession = *session;
            g_eyeTangents[0].valid = false;
            g_eyeTangents[1].valid = false;
            g_maskWasActiveInSession.store(false, std::memory_order_relaxed);
        }
        g_vrsTargetEyeW = 0;
        g_vrsTargetEyeH = 0;
        g_vrsLastEnabled = false;
        g_vrsLastDebugMode = -1;
        ResetVrsTargetEyeLogHistory();
        g_xrPacingDiag.Reset();
        g_limiter.ResetDiagnostics();
        g_limiter.ResetPhase();

        auto& vkSync = GetOpenXrVulkanSync();
        vkSync.vulkanPresentActive.store(false, std::memory_order_relaxed);
        vkSync.vulkanTornDown.store(false, std::memory_order_relaxed);
        vkSync.openXrOwnsDxPipeline.store((g_d3d11Device || g_d3d12Device), std::memory_order_relaxed);

        if (g_d3d11Device && !IsCurrentProcessBlacklisted()) {
            SetOpenXrSessionActive(true);
        } else if (!IsCurrentProcessBlacklisted()) {
            SetOpenXrSessionActive(true);
#ifdef _WIN64
            const bool isVdxrPresent = (GetModuleHandleW(L"VirtualDesktop.LibOVRRT64_1.dll") != nullptr);
#else
            const bool isVdxrPresent = (GetModuleHandleW(L"VirtualDesktop.LibOVRRT32_1.dll") != nullptr);
#endif
            if (g_d3d12Device && g_d3d12Queue && !isVdxrPresent &&
                g_d3d12Bridge.Initialize(g_d3d12Device.Get(), g_d3d12Queue.Get())) {
                g_d3d12Use11On12 = true;
                LogMessage(LogLevel::Info, "OpenXR Layer: Non-VDXR D3D12 runtime detected. Native D3D11On12 NIS/SMAA bridge enabled.");
            } else {
                g_vdxrBridgeStandby.store(true, std::memory_order_relaxed);
                LogMessage(LogLevel::Info, "OpenXR Layer: Non-D3D11 session (DX12/Vulkan) detected. Pure VDXR Bridge standby active.");
            }
        }
    }
    return res;
}

XrResult XRAPI_CALL Impl_xrDestroySession(XrSession session) {
    {
        std::lock_guard<std::mutex> lock(g_layerMutex);
        if (g_d3d11Device && !IsCurrentProcessBlacklisted()) {
            if (g_d3d11Context) {
                VrsFoveatedD3D11::Instance().DisableVRS(g_d3d11Context.Get(), true);
            }
            VrsFoveatedD3D11::Instance().Shutdown("DestroySession");
            VrsFoveatedD3D11::Instance().ClearExcludedTextures();
        }
        if (g_d3d12Device && !IsCurrentProcessBlacklisted()) {
            VrsFoveatedD3D12::Instance().Shutdown("DestroySession");
            VrsFoveatedD3D12::Instance().ClearSwapchainTextures();
        }
        g_d3d12Bridge.Reset();
        g_d3d12Use11On12 = false;
        g_d3d12Queue.Reset();
        g_vrsTargetEyeW = 0;
        g_vrsTargetEyeH = 0;
        g_vrsLastEnabled = false;
        g_vrsLastDebugMode = -1;
        ResetVrsTargetEyeLogHistory();
        g_swapchains.clear();
        g_upscaler.Shutdown();
        if (g_d3d11Context) {
            g_d3d11Context->Flush();
        }
        g_d3d11Context.Reset();
        g_d3d11Device.Reset();
        g_d3d12Device.Reset();
        g_openXrD3D11Active.store(false, std::memory_order_relaxed);
        SetOpenXrSessionActive(false);
        GetOpenXrVulkanSync().openXrOwnsDxPipeline.store(false, std::memory_order_relaxed);
        GetOpenXrVulkanSync().vulkanPresentActive.store(false, std::memory_order_relaxed);
        GetOpenXrVulkanSync().vulkanTornDown.store(false, std::memory_order_relaxed);
        g_vdxrBridgeStandby.store(false, std::memory_order_relaxed);
        g_vdxrBridgeActive.store(false, std::memory_order_relaxed);
        g_vdxrWarmupFrames.store(0, std::memory_order_relaxed);
        if (g_shm.IsOpenXrD3D11ActiveForCurrentProcess()) {
            g_shm.SetOpenXrD3D11Pid(0);
        }
        FlushOpenXrDiagnosticsLog();
        ShutdownVulkanPacingStats();
        if (g_activeSession == session) {
            g_activeSession = XR_NULL_HANDLE;
        }
    }
    return g_nextDestroySession ? g_nextDestroySession(session) : XR_SUCCESS;
}

XrResult XRAPI_CALL Impl_xrDestroyInstance(XrInstance instance) {
    {
        std::lock_guard<std::mutex> lock(g_layerMutex);
        if (g_d3d11Context) {
            VrsFoveatedD3D11::Instance().DisableVRS(g_d3d11Context.Get(), true);
        }
        VrsFoveatedD3D11::Instance().Shutdown("DestroyInstance");
        VrsFoveatedD3D11::Instance().ClearExcludedTextures();
        if (g_d3d12Device) {
            VrsFoveatedD3D12::Instance().Shutdown("DestroyInstance");
            VrsFoveatedD3D12::Instance().ClearSwapchainTextures();
        }
        g_d3d12Bridge.Reset();
        g_d3d12Use11On12 = false;
        g_d3d12Queue.Reset();
        g_swapchains.clear();
        g_upscaler.Shutdown();
        if (g_d3d11Context) {
            g_d3d11Context->Flush();
        }
        g_d3d11Context.Reset();
        g_d3d11Device.Reset();
        g_d3d12Device.Reset();
        g_openXrD3D11Active.store(false, std::memory_order_relaxed);
        GetOpenXrVulkanSync().openXrOwnsDxPipeline.store(false, std::memory_order_relaxed);
        GetOpenXrVulkanSync().vulkanPresentActive.store(false, std::memory_order_relaxed);
        GetOpenXrVulkanSync().vulkanTornDown.store(false, std::memory_order_relaxed);
        g_vdxrBridgeStandby.store(false, std::memory_order_relaxed);
        g_vdxrBridgeActive.store(false, std::memory_order_relaxed);
        g_vdxrWarmupFrames.store(0, std::memory_order_relaxed);
        if (g_shm.IsOpenXrD3D11ActiveForCurrentProcess()) {
            g_shm.SetOpenXrD3D11Pid(0);
        }
        g_activeSession = XR_NULL_HANDLE;
        FlushOpenXrDiagnosticsLog();
        ShutdownVulkanPacingStats();
        SetOpenXrSessionActive(false);
    }
    if (g_nextDestroyInstance) {
        return g_nextDestroyInstance(instance);
    }
    return XR_SUCCESS;
}

XrResult XRAPI_CALL Impl_xrEnumerateViewConfigurationViews(
    XrInstance instance,
    XrSystemId systemId,
    XrViewConfigurationType viewConfigurationType,
    uint32_t viewCapacityInput,
    uint32_t* viewCountOutput,
    XrViewConfigurationView* views) {
    EnsureInit();
    if (!g_nextEnumerateViewConfigurationViews) return XR_ERROR_HANDLE_INVALID;
    XrResult res = g_nextEnumerateViewConfigurationViews(instance, systemId, viewConfigurationType, viewCapacityInput, viewCountOutput, views);
    if (XR_FAILED(res) || !views || viewCapacityInput == 0) return res;

    g_shm.SyncConfig(g_cfg);

    if (viewCountOutput && *viewCountOutput > 0) {
        g_nativeViewW = views[0].recommendedImageRectWidth;
        g_nativeViewH = views[0].recommendedImageRectHeight;
    }

    static std::atomic<bool> s_viewsLogged{ false };
    if (!s_viewsLogged.exchange(true) && viewCountOutput) {
        for (uint32_t i = 0; i < *viewCountOutput; ++i) {
            LogMessage(LogLevel::Info, "OpenXR ViewConfig[" + std::to_string(i) + "]: Native=" +
                       std::to_string(views[i].recommendedImageRectWidth) + "x" +
                       std::to_string(views[i].recommendedImageRectHeight));
        }
    }

    return res;
}

XrResult XRAPI_CALL Impl_xrCreateSwapchain(XrSession session, const XrSwapchainCreateInfo* createInfo, XrSwapchain* swapchain) {
    EnsureInit();
    if (!createInfo || !swapchain || !g_nextCreateSwapchain) return XR_ERROR_VALIDATION_FAILURE;

    if ((!g_d3d11Device && !g_d3d12Use11On12) || IsCurrentProcessBlacklisted()) {
        return g_nextCreateSwapchain(session, createInfo, swapchain);
    }

    g_shm.SyncConfig(g_cfg);

    const bool isStatic = (createInfo->createFlags & XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT) != 0;
    const bool isColor = !isStatic &&
                         (createInfo->usageFlags & XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT) != 0 &&
                         (createInfo->usageFlags & XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) == 0;

    bool isEyeResolution = false;
    if (g_nativeViewW > 0 && g_nativeViewH > 0) {
        const bool heightMatches = (createInfo->height >= 720) &&
                                   (createInfo->height >= (g_nativeViewH / 2)) &&
                                   (createInfo->height <= (g_nativeViewH * 8 / 5));
        const bool widthMatchesSingle = (createInfo->width >= 720) &&
                                        (createInfo->width >= (g_nativeViewW / 2)) &&
                                        (createInfo->width <= (g_nativeViewW * 8 / 5));
        const bool widthMatchesSbs = (createInfo->arraySize <= 1) &&
                                     (createInfo->width >= (g_nativeViewW * 8 / 5)) &&
                                     (createInfo->width <= (g_nativeViewW * 16 / 5));
        const float nativeAspect = static_cast<float>(g_nativeViewW) / static_cast<float>(g_nativeViewH);
        const float swapAspect = (createInfo->height > 0)
            ? (static_cast<float>(createInfo->width) / static_cast<float>(createInfo->height))
            : 0.0f;
        const bool aspectMatchesSingle = (std::abs(swapAspect - nativeAspect) <= 0.04f);
        const bool aspectMatchesSbs = (std::abs(swapAspect - (nativeAspect * 2.0f)) <= 0.08f);
        isEyeResolution = heightMatches &&
                          ((widthMatchesSingle && aspectMatchesSingle) ||
                           (widthMatchesSbs && aspectMatchesSbs));
    } else {
        isEyeResolution = (createInfo->width >= 1400 && createInfo->height >= 1400);
    }

    if (!isColor || !isEyeResolution || !g_cfg.upscaling.enabled || (g_cfg.upscaling.scale <= 1.0f)) {
        return g_nextCreateSwapchain(session, createInfo, swapchain);
    }

    const uint32_t appW = createInfo->width;
    const uint32_t appH = createInfo->height;
    const uint32_t arrSize = createInfo->arraySize ? createInfo->arraySize : 1;
    const double s = g_cfg.upscaling.scale;
    uint32_t realW = static_cast<uint32_t>((std::max)(1.0, std::floor(appW * s)));
    uint32_t realH = static_cast<uint32_t>((std::max)(1.0, std::floor(appH * s)));

    const uint64_t px = static_cast<uint64_t>(realW) * static_cast<uint64_t>(realH);
    if (px > g_cfg.upscaling.maxOutputPixels) {
        const double factor = std::sqrt(static_cast<double>(g_cfg.upscaling.maxOutputPixels) / static_cast<double>(px));
        realW = (std::max)(2u, static_cast<uint32_t>(std::floor(realW * factor)) & ~1u);
        realH = (std::max)(2u, static_cast<uint32_t>(std::floor(realH * factor)) & ~1u);
    }

    g_lastInW = appW;
    g_lastInH = appH;
    g_lastOutW = realW;
    g_lastOutH = realH;
    g_lastFormat = static_cast<uint32_t>(createInfo->format);

    if (g_d3d12Use11On12 && !g_d3d11Device) {
        XrSwapchainCreateInfo realDesc = *createInfo;
        realDesc.width = realW;
        realDesc.height = realH;

        XrSwapchain real = XR_NULL_HANDLE;
        XrResult r = g_nextCreateSwapchain(session, &realDesc, &real);
        if (XR_FAILED(r)) {
            g_upscaleStatus = -1;
            g_lastHResult = r;
            LogMessage(LogLevel::Error, "OpenXR Layer (D3D12): Failed to create native upscaled swapchain.");
            return r;
        }

        uint32_t imgCount = 0;
        g_nextEnumerateSwapchainImages(real, 0, &imgCount, nullptr);
        std::vector<XrSwapchainImageD3D12KHR> realImgs12(imgCount, { XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR });
        g_nextEnumerateSwapchainImages(real, imgCount, &imgCount, reinterpret_cast<XrSwapchainImageBaseHeader*>(realImgs12.data()));

        ID3D12Device* dev12 = g_d3d12Bridge.GetRealD3D12Device();
        if (!dev12 || imgCount == 0 || !realImgs12[0].texture) {
            g_nextDestroySwapchain(real);
            return g_nextCreateSwapchain(session, createInfo, swapchain);
        }

        D3D12_RESOURCE_DESC appDesc12 = realImgs12[0].texture->GetDesc();
        appDesc12.Width = appW;
        appDesc12.Height = appH;
        appDesc12.DepthOrArraySize = static_cast<UINT16>(arrSize);
        appDesc12.MipLevels = 1;
        appDesc12.SampleDesc.Count = createInfo->sampleCount ? createInfo->sampleCount : 1;
        appDesc12.SampleDesc.Quality = 0;
        appDesc12.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

        D3D12_HEAP_PROPERTIES heapProps{};
        heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;

        ProxySwapchain proxy{};
        proxy.realSwapchain = real;
        proxy.isD3D12 = true;
        proxy.appWidth = appW;
        proxy.appHeight = appH;
        proxy.realWidth = realW;
        proxy.realHeight = realH;
        proxy.arraySize = arrSize;
        proxy.format = createInfo->format;
        proxy.sampleCount = appDesc12.SampleDesc.Count;

        for (uint32_t i = 0; i < imgCount; ++i) {
            ComPtr<ID3D12Resource> appRes12;
            HRESULT hr = dev12->CreateCommittedResource(
                &heapProps,
                D3D12_HEAP_FLAG_NONE,
                &appDesc12,
                D3D12_RESOURCE_STATE_RENDER_TARGET,
                nullptr,
                IID_PPV_ARGS(appRes12.GetAddressOf()));

            ComPtr<ID3D11Texture2D> wrappedApp;
            ComPtr<ID3D11Texture2D> wrappedReal;
            if (FAILED(hr) || !appRes12 ||
                !g_d3d12Bridge.WrapResource(appRes12.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, wrappedApp) ||
                !g_d3d12Bridge.WrapResource(realImgs12[i].texture, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, wrappedReal)) {
                LogMessage(LogLevel::Error, "OpenXR Layer (D3D12): Failed to create/wrap intermediate D3D11On12 textures. Falling back to native swapchain.");
                g_nextDestroySwapchain(real);
                return g_nextCreateSwapchain(session, createInfo, swapchain);
            }

            VrsFoveatedD3D12::Instance().RegisterSwapchainTexture(appRes12.Get());
            VrsFoveatedD3D12::Instance().RegisterSwapchainTexture(realImgs12[i].texture);

            proxy.appTextures12.push_back(appRes12);
            proxy.realTextures12.push_back(realImgs12[i].texture);
            proxy.appTextures.push_back(wrappedApp);
            proxy.realTextures.push_back(wrappedReal);
        }

        std::lock_guard<std::mutex> lock(g_layerMutex);
        g_swapchains[real] = std::move(proxy);
        *swapchain = real;

        const uint64_t bpp12 = (createInfo->format == DXGI_FORMAT_R32G32B32A32_FLOAT || createInfo->format == DXGI_FORMAT_R32G32B32A32_TYPELESS) ? 16ull
                             : (createInfo->format == DXGI_FORMAT_R16G16B16A16_FLOAT || createInfo->format == DXGI_FORMAT_R16G16B16A16_UNORM || createInfo->format == DXGI_FORMAT_R16G16B16A16_TYPELESS) ? 8ull : 4ull;
        const uint64_t vramMb12 = (static_cast<uint64_t>(realW) * realH * arrSize * imgCount * bpp12) / (1024ull * 1024ull);
        LogMessage(LogLevel::Info, "OpenXR D3D12 Proxy Swapchain created (D3D11On12): " +
                   std::to_string(appW) + "x" + std::to_string(appH) +
                   " (ArraySize=" + std::to_string(arrSize) + ") -> " +
                   std::to_string(realW) + "x" + std::to_string(realH) +
                   " x" + std::to_string(imgCount) + " FMT=" + std::to_string(createInfo->format) +
                   " (~" + std::to_string(vramMb12) + " MB)");
        return XR_SUCCESS;
    }

    XrSwapchainCreateInfo realDesc = *createInfo;
    realDesc.width = realW;
    realDesc.height = realH;
    realDesc.usageFlags |= XR_SWAPCHAIN_USAGE_UNORDERED_ACCESS_BIT;

    XrSwapchain real = XR_NULL_HANDLE;
    XrResult r = g_nextCreateSwapchain(session, &realDesc, &real);
    if (XR_FAILED(r)) {
        realDesc.usageFlags = createInfo->usageFlags;
        r = g_nextCreateSwapchain(session, &realDesc, &real);
    }

    if (XR_FAILED(r)) {
        g_upscaleStatus = -1;
        g_lastHResult = r;
        LogMessage(LogLevel::Error, "OpenXR Layer: Failed to create native upscaled swapchain.");
        return r;
    }

    uint32_t imgCount = 0;
    g_nextEnumerateSwapchainImages(real, 0, &imgCount, nullptr);
    std::vector<XrSwapchainImageD3D11KHR> realImgs(imgCount, { XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR });
    g_nextEnumerateSwapchainImages(real, imgCount, &imgCount, reinterpret_cast<XrSwapchainImageBaseHeader*>(realImgs.data()));

    D3D11_TEXTURE2D_DESC appDesc{};
    if (imgCount > 0 && realImgs[0].texture) {
        realImgs[0].texture->GetDesc(&appDesc);
    } else {
        appDesc.Format = static_cast<DXGI_FORMAT>(createInfo->format);
    }
    appDesc.Width = appW;
    appDesc.Height = appH;
    appDesc.ArraySize = arrSize;
    appDesc.SampleDesc.Count = createInfo->sampleCount ? createInfo->sampleCount : 1;
    appDesc.SampleDesc.Quality = 0;
    appDesc.MipLevels = 1;
    appDesc.Usage = D3D11_USAGE_DEFAULT;
    appDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    appDesc.CPUAccessFlags = 0;
    appDesc.MiscFlags = 0;

    if (appDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || appDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM) {
        appDesc.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
    } else if (appDesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB || appDesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM) {
        appDesc.Format = DXGI_FORMAT_B8G8R8A8_TYPELESS;
    }

    ProxySwapchain proxy{};
    proxy.realSwapchain = real;
    proxy.appWidth = appW;
    proxy.appHeight = appH;
    proxy.realWidth = realW;
    proxy.realHeight = realH;
    proxy.arraySize = arrSize;
    proxy.format = createInfo->format;
    proxy.sampleCount = appDesc.SampleDesc.Count;

    for (uint32_t i = 0; i < imgCount; ++i) {
        proxy.realTextures.push_back(realImgs[i].texture);

        ComPtr<ID3D11Texture2D> appTex;
        HRESULT hr = g_d3d11Device->CreateTexture2D(&appDesc, nullptr, appTex.GetAddressOf());
        if (FAILED(hr)) {
            g_upscaleStatus = -1;
            g_lastHResult = hr;
            LogMessage(LogLevel::Error, "OpenXR Layer: Failed to create intermediate D3D11 texture. HR=" + std::to_string(hr));
            g_nextDestroySwapchain(real);
            return XR_ERROR_RUNTIME_FAILURE;
        }
        proxy.appTextures.push_back(appTex);
    }

    std::lock_guard<std::mutex> lock(g_layerMutex);
    g_swapchains[real] = std::move(proxy);
    *swapchain = real;

    const uint64_t bpp11 = (createInfo->format == DXGI_FORMAT_R32G32B32A32_FLOAT || createInfo->format == DXGI_FORMAT_R32G32B32A32_TYPELESS) ? 16ull
                         : (createInfo->format == DXGI_FORMAT_R16G16B16A16_FLOAT || createInfo->format == DXGI_FORMAT_R16G16B16A16_UNORM || createInfo->format == DXGI_FORMAT_R16G16B16A16_TYPELESS) ? 8ull : 4ull;
    const uint64_t vramMb11 = (static_cast<uint64_t>(realW) * realH * arrSize * imgCount * bpp11) / (1024ull * 1024ull);
    LogMessage(LogLevel::Info, "OpenXR Proxy Swapchain created: " +
               std::to_string(appW) + "x" + std::to_string(appH) +
               " (ArraySize=" + std::to_string(arrSize) + ") -> " +
               std::to_string(realW) + "x" + std::to_string(realH) +
               " x" + std::to_string(imgCount) + " FMT=" + std::to_string(createInfo->format) +
               " (~" + std::to_string(vramMb11) + " MB)");

    return XR_SUCCESS;
}

XrResult XRAPI_CALL Impl_xrDestroySwapchain(XrSwapchain swapchain) {
    {
        std::lock_guard<std::mutex> lock(g_layerMutex);
        auto it = g_swapchains.find(swapchain);
        if (it != g_swapchains.end()) {
            for (auto& tex : it->second.appTextures) {
                VrsFoveatedD3D11::Instance().UnregisterExcludedTexture(tex.Get());
            }
            for (auto& tex : it->second.realTextures) {
                VrsFoveatedD3D11::Instance().UnregisterExcludedTexture(tex.Get());
            }
            g_swapchains.erase(it);
        }
        g_upscaler.ClearCache();
    }
    return g_nextDestroySwapchain ? g_nextDestroySwapchain(swapchain) : XR_SUCCESS;
}

XrResult XRAPI_CALL Impl_xrEnumerateSwapchainImages(XrSwapchain swapchain, uint32_t imageCapacityInput, uint32_t* imageCountOutput, XrSwapchainImageBaseHeader* images) {
    if (!g_nextEnumerateSwapchainImages) return XR_ERROR_HANDLE_INVALID;
    std::lock_guard<std::mutex> lock(g_layerMutex);
    auto it = g_swapchains.find(swapchain);
    if (it == g_swapchains.end()) {
        XrResult r_enum = g_nextEnumerateSwapchainImages(swapchain, imageCapacityInput, imageCountOutput, images);
        if (XR_SUCCEEDED(r_enum) && images && imageCapacityInput > 0) {
            const uint32_t writtenCount = imageCountOutput
                ? (std::min)(imageCapacityInput, *imageCountOutput)
                : imageCapacityInput;
            if (images->type == XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR) {
                auto* realD3d = reinterpret_cast<XrSwapchainImageD3D11KHR*>(images);
                for (uint32_t j = 0; j < writtenCount; ++j) {
                    if (realD3d[j].texture) {
                        VrsFoveatedD3D11::Instance().RegisterExcludedTexture(realD3d[j].texture);
                    }
                }
            } else if (images->type == XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR) {
                auto* realD3d12 = reinterpret_cast<XrSwapchainImageD3D12KHR*>(images);
                for (uint32_t j = 0; j < writtenCount; ++j) {
                    if (realD3d12[j].texture) {
                        VrsFoveatedD3D12::Instance().RegisterSwapchainTexture(realD3d12[j].texture);
                    }
                }
            }
        }
        return r_enum;
    }

    const auto& proxy = it->second;
    if (proxy.isD3D12) {
        const uint32_t count = static_cast<uint32_t>(proxy.appTextures12.size());
        if (imageCountOutput) *imageCountOutput = count;
        if (imageCapacityInput == 0 || !images) return XR_SUCCESS;

        auto* d3d12Imgs = reinterpret_cast<XrSwapchainImageD3D12KHR*>(images);
        for (uint32_t i = 0; i < (std::min)(imageCapacityInput, count); ++i) {
            d3d12Imgs[i].type = XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR;
            d3d12Imgs[i].texture = proxy.appTextures12[i].Get();
        }
        return XR_SUCCESS;
    }

    const uint32_t count = static_cast<uint32_t>(proxy.appTextures.size());
    if (imageCountOutput) *imageCountOutput = count;
    if (imageCapacityInput == 0 || !images) return XR_SUCCESS;

    auto* d3dImgs = reinterpret_cast<XrSwapchainImageD3D11KHR*>(images);
    for (uint32_t i = 0; i < (std::min)(imageCapacityInput, count); ++i) {
        d3dImgs[i].type = XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR;
        d3dImgs[i].texture = proxy.appTextures[i].Get();
        VrsFoveatedD3D11::Instance().RegisterExcludedTexture(proxy.appTextures[i].Get());
    }
    return XR_SUCCESS;
}

XrResult XRAPI_CALL Impl_xrAcquireSwapchainImage(XrSwapchain swapchain, const XrSwapchainImageAcquireInfo* acquireInfo, uint32_t* index) {
    if (!g_nextAcquireSwapchainImage) return XR_ERROR_HANDLE_INVALID;
    if ((!g_d3d11Device && !g_d3d12Use11On12) || IsCurrentProcessBlacklisted()) {
        return g_nextAcquireSwapchainImage(swapchain, acquireInfo, index);
    }

    std::lock_guard<std::mutex> lock(g_layerMutex);
    auto it = g_swapchains.find(swapchain);
    if (it == g_swapchains.end()) {
        return g_nextAcquireSwapchainImage(swapchain, acquireInfo, index);
    }

    uint32_t realIdx = 0;
    XrResult r = g_nextAcquireSwapchainImage(it->second.realSwapchain, acquireInfo, &realIdx);
    if (XR_SUCCEEDED(r) && index) {
        *index = realIdx;
        it->second.acquiredIndices.push(realIdx);
    }
    return r;
}

XrResult XRAPI_CALL Impl_xrWaitSwapchainImage(XrSwapchain swapchain, const XrSwapchainImageWaitInfo* waitInfo) {
    if (!g_nextWaitSwapchainImage) return XR_ERROR_HANDLE_INVALID;
    if ((!g_d3d11Device && !g_d3d12Use11On12) || IsCurrentProcessBlacklisted()) {
        return g_nextWaitSwapchainImage(swapchain, waitInfo);
    }

    std::lock_guard<std::mutex> lock(g_layerMutex);
    auto it = g_swapchains.find(swapchain);
    if (it == g_swapchains.end()) {
        return g_nextWaitSwapchainImage(swapchain, waitInfo);
    }
    return g_nextWaitSwapchainImage(it->second.realSwapchain, waitInfo);
}

XrResult XRAPI_CALL Impl_xrReleaseSwapchainImage(XrSwapchain swapchain, const XrSwapchainImageReleaseInfo* releaseInfo) {
    if (!g_nextReleaseSwapchainImage) return XR_ERROR_HANDLE_INVALID;
    if ((!g_d3d11Device && !g_d3d12Use11On12) || IsCurrentProcessBlacklisted()) {
        return g_nextReleaseSwapchainImage(swapchain, releaseInfo);
    }

    std::lock_guard<std::mutex> lock(g_layerMutex);
    auto it = g_swapchains.find(swapchain);
    if (it == g_swapchains.end()) {
        return g_nextReleaseSwapchainImage(swapchain, releaseInfo);
    }

    auto& proxy = it->second;
    if (proxy.acquiredIndices.empty()) {
        return g_nextReleaseSwapchainImage(proxy.realSwapchain, releaseInfo);
    }

    const uint32_t idx = proxy.acquiredIndices.front();
    proxy.acquiredIndices.pop();

    if (proxy.isD3D12 && g_d3d12Bridge.IsInitialized() && idx < proxy.appTextures.size() && idx < proxy.realTextures.size()) {
        const uint32_t numSlices = (proxy.arraySize > 0) ? proxy.arraySize : 1;
        const bool isSideBySide = (numSlices == 1) && (proxy.appWidth >= (proxy.appHeight * 3 / 2));

        static std::atomic<bool> s_firstFrame12Logged{ false };
        if (!s_firstFrame12Logged.exchange(true)) {
            LogMessage(LogLevel::Info, "OpenXR D3D12 [Release] First frame (D3D11On12): App=" +
                       std::to_string(proxy.appWidth) + "x" + std::to_string(proxy.appHeight) +
                       " ArraySize=" + std::to_string(numSlices) +
                       " FMT=" + std::to_string(proxy.format) +
                       " -> Real=" + std::to_string(proxy.realWidth) + "x" + std::to_string(proxy.realHeight) +
                       " Scale=" + std::to_string(g_cfg.upscaling.scale));
        }

        if (proxy.lastUsedAsQuad && proxy.sampleCount <= 1 &&
            proxy.appWidth <= proxy.realWidth && proxy.appHeight <= proxy.realHeight) {
            g_d3d12Bridge.CopyWrapped1to1(proxy.appTextures[idx].Get(), proxy.realTextures[idx].Get(), numSlices);
            proxy.lastReleaseWas1to1 = true;
            return g_nextReleaseSwapchainImage(proxy.realSwapchain, releaseInfo);
        }
        proxy.lastReleaseWas1to1 = false;

        bool allSlicesOk = true;
        if (isSideBySide) {
            const uint32_t halfAppW = proxy.appWidth / 2;
            const uint32_t halfRealW = proxy.realWidth / 2;
            for (uint32_t eye = 0; eye < 2; ++eye) {
                UpscaleDispatchDesc desc{};
                desc.srcRect = { eye * halfAppW, 0, halfAppW, proxy.appHeight };
                desc.dstRect = { eye * halfRealW, 0, halfRealW, proxy.realHeight };
                desc.srcArrayIndex = 0;
                desc.dstArrayIndex = 0;
                desc.projCenterX = 0.5f;
                desc.projCenterY = 0.5f;
                desc.radius = g_cfg.upscaling.radius;
                desc.sharpness = g_cfg.upscaling.sharpness;
                desc.maskEnabled = false;
                desc.maxOutputPixels = g_cfg.upscaling.maxOutputPixels;

                if (!g_d3d12Bridge.UpscaleWrapped(proxy.appTextures[idx].Get(), proxy.realTextures[idx].Get(), desc)) {
                    allSlicesOk = false;
                }
            }
        } else {
            for (uint32_t slice = 0; slice < numSlices; ++slice) {
                UpscaleDispatchDesc desc{};
                desc.srcRect = { 0, 0, proxy.appWidth, proxy.appHeight };
                desc.dstRect = { 0, 0, proxy.realWidth, proxy.realHeight };
                desc.srcArrayIndex = static_cast<int>(slice);
                desc.dstArrayIndex = static_cast<int>(slice);
                desc.projCenterX = 0.5f;
                desc.projCenterY = 0.5f;
                desc.radius = g_cfg.upscaling.radius;
                desc.sharpness = g_cfg.upscaling.sharpness;
                desc.maskEnabled = false;
                desc.maxOutputPixels = g_cfg.upscaling.maxOutputPixels;

                if (!g_d3d12Bridge.UpscaleWrapped(proxy.appTextures[idx].Get(), proxy.realTextures[idx].Get(), desc)) {
                    allSlicesOk = false;
                }
            }
        }
        g_upscaleStatus = allSlicesOk ? 1 : -3;
    } else if (g_d3d11Context && idx < proxy.appTextures.size() && idx < proxy.realTextures.size()) {
        const uint32_t numSlices = (proxy.arraySize > 0) ? proxy.arraySize : 1;
        const bool isSideBySide = (numSlices == 1) && (proxy.appWidth >= (proxy.appHeight * 3 / 2));

        static std::atomic<bool> s_firstFrameLogged{ false };
        if (!s_firstFrameLogged.exchange(true)) {
            LogMessage(LogLevel::Info, "OpenXR [Release] First frame: App=" +
                       std::to_string(proxy.appWidth) + "x" + std::to_string(proxy.appHeight) +
                       " ArraySize=" + std::to_string(numSlices) +
                       " FMT=" + std::to_string(proxy.format) +
                       " -> Real=" + std::to_string(proxy.realWidth) + "x" + std::to_string(proxy.realHeight) +
                       " Scale=" + std::to_string(g_cfg.upscaling.scale));
        }

        if (proxy.lastUsedAsQuad && proxy.sampleCount <= 1 &&
            proxy.appWidth <= proxy.realWidth && proxy.appHeight <= proxy.realHeight) {
            for (uint32_t slice = 0; slice < numSlices; ++slice) {
                const UINT sub = D3D11CalcSubresource(0, slice, 1);
                g_d3d11Context->CopySubresourceRegion(
                    proxy.realTextures[idx].Get(), sub, 0, 0, 0,
                    proxy.appTextures[idx].Get(), sub, nullptr);
            }
            proxy.lastReleaseWas1to1 = true;
            return g_nextReleaseSwapchainImage(proxy.realSwapchain, releaseInfo);
        }
        proxy.lastReleaseWas1to1 = false;

        if (g_vrsLastEnabled) {
            VrsFoveatedD3D11::Instance().DisableVRS(g_d3d11Context.Get(), true);
        }
        VrsSuppressScope vrsSuppress;
        bool allSlicesOk = true;

        if (isSideBySide) {
            const uint32_t halfAppW = proxy.appWidth / 2;
            const uint32_t halfRealW = proxy.realWidth / 2;
            for (uint32_t eye = 0; eye < 2; ++eye) {
                UpscaleDispatchDesc desc{};
                desc.srcRect = { eye * halfAppW, 0, halfAppW, proxy.appHeight };
                desc.dstRect = { eye * halfRealW, 0, halfRealW, proxy.realHeight };
                desc.srcArrayIndex = 0;
                desc.dstArrayIndex = 0;
                desc.projCenterX = 0.5f;
                desc.projCenterY = 0.5f;
                desc.radius = g_cfg.upscaling.radius;
                desc.sharpness = g_cfg.upscaling.sharpness;
                desc.maskEnabled = false;
                desc.maxOutputPixels = g_cfg.upscaling.maxOutputPixels;

                if (!g_upscaler.Upscale(g_d3d11Context.Get(), proxy.appTextures[idx].Get(), proxy.realTextures[idx].Get(), desc)) {
                    allSlicesOk = false;
                }
            }
        } else {
            for (uint32_t slice = 0; slice < numSlices; ++slice) {
                UpscaleDispatchDesc desc{};
                desc.srcRect = { 0, 0, proxy.appWidth, proxy.appHeight };
                desc.dstRect = { 0, 0, proxy.realWidth, proxy.realHeight };
                desc.srcArrayIndex = static_cast<int>(slice);
                desc.dstArrayIndex = static_cast<int>(slice);
                desc.projCenterX = 0.5f;
                desc.projCenterY = 0.5f;
                desc.radius = g_cfg.upscaling.radius;
                desc.sharpness = g_cfg.upscaling.sharpness;
                desc.maskEnabled = false;
                desc.maxOutputPixels = g_cfg.upscaling.maxOutputPixels;

                if (!g_upscaler.Upscale(g_d3d11Context.Get(), proxy.appTextures[idx].Get(), proxy.realTextures[idx].Get(), desc)) {
                    allSlicesOk = false;
                }
            }
        }

        g_upscaleStatus = allSlicesOk ? 1 : -3;
    }

    return g_nextReleaseSwapchainImage(proxy.realSwapchain, releaseInfo);
}

XrResult XRAPI_CALL Impl_xrWaitFrame(XrSession session, const XrFrameWaitInfo* info, XrFrameState* state) {
    EnsureInit();
    if (!g_nextWaitFrame) return XR_ERROR_HANDLE_INVALID;

    if (IsCurrentProcessBlacklisted()) {
        return g_nextWaitFrame(session, info, state);
    }

    g_shm.SyncConfig(g_cfg);

    static int s_lastMaskState = -1;
    const int curMaskState = g_cfg.mask.enabled ? 1 : 0;
    if (!IsOpenCompositeActive() && s_lastMaskState != -1 && s_lastMaskState != curMaskState) {
        g_pendingMaskEvent[0].store(true, std::memory_order_relaxed);
        g_pendingMaskEvent[1].store(true, std::memory_order_relaxed);
    }
    s_lastMaskState = curMaskState;

    auto& vkSync = GetOpenXrVulkanSync();
    if (!g_d3d11Device && !g_vdxrBridgeActive.load(std::memory_order_relaxed) && !vkSync.vulkanPresentActive.load(std::memory_order_relaxed)) {
        XrResult res = g_nextWaitFrame(session, info, state);
        if (XR_SUCCEEDED(res) && state && state->predictedDisplayTime > 0) {
            g_lastPredictedDisplayTime.store(state->predictedDisplayTime, std::memory_order_relaxed);
        }
        return res;
    }

    static int64_t s_qpcFreq = 0;
    static int64_t s_lastWaitExitQpc = 0;
    static uint32_t s_warmupFrames = 0;
    static uint32_t s_sswHalfRateHits = 0;
    static uint32_t s_sswFullRateHits = 0;
    static double s_panelHz = 90.0;
    static bool s_sswHalfRateActive = false;

    if (s_qpcFreq == 0) {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        s_qpcFreq = f.QuadPart;
        g_xrPacingDiag.qpcFreq = f.QuadPart;
    }

    const bool manualSubRate = (g_cfg.pacing.frameGenDivisor > 1.05);
    if (manualSubRate && s_sswHalfRateActive) {
        s_sswHalfRateActive = false;
        s_sswHalfRateHits = 0;
        s_sswFullRateHits = 0;
    }

    const bool panelAlreadyHalf = (s_panelHz <= 60.5);
    const double effectiveHz = (!manualSubRate && !panelAlreadyHalf && s_sswHalfRateActive) ? (s_panelHz * 0.5) : s_panelHz;
    const double hz = (g_cfg.pacing.hzOverride > 0.0) ? g_cfg.pacing.hzOverride : effectiveHz;
    const double activeDivisor = (manualSubRate && panelAlreadyHalf) ? 1.0 : g_cfg.pacing.frameGenDivisor;
    const double reportedRawHz = (s_panelHz <= 60.5) ? (s_panelHz * 2.0) : s_panelHz;
    const uint32_t reportedSsw = (s_sswHalfRateActive || (s_panelHz <= 60.5) || manualSubRate) ? 1u : 0u;
    const bool vulkanOwnsPacing = (!g_d3d11Device && !g_d3d12Device && vkSync.vulkanPresentActive.load(std::memory_order_relaxed));
    const bool vulkanTornDown = (!g_d3d11Device && !g_d3d12Device && !vulkanOwnsPacing && vkSync.vulkanTornDown.load(std::memory_order_relaxed));

    vkSync.resolvedHz.store(hz, std::memory_order_relaxed);
    vkSync.resolvedDivisor.store(activeDivisor, std::memory_order_relaxed);
    vkSync.rawPanelHz.store(reportedRawHz, std::memory_order_relaxed);
    vkSync.sswActive.store(reportedSsw, std::memory_order_relaxed);

    double targetFps = 0.0;
    g_xrPacingDiag.warmupReady = (s_warmupFrames >= 30);

    if (!vulkanOwnsPacing && !vulkanTornDown && g_cfg.pacing.enabled && s_warmupFrames >= 30) {
        LimitInputs lim{};
        lim.hz = hz;
        lim.offsetFps = g_cfg.pacing.offsetFps;
        lim.frameGenDivisor = activeDivisor;
        lim.afrMultiplier = g_cfg.pacing.afrMultiplier;
        targetFps = ComputeTargetFps(lim);
        g_xrPacingDiag.endTargetPeriodMs = (targetFps > 1.0) ? (1000.0 / targetFps) : 0.0;
        g_limiter.SetTargetFps(targetFps);
        g_limiter.WaitBeforeRuntime();
    } else {
        g_xrPacingDiag.endTargetPeriodMs = (hz > 10.0) ? (1000.0 / (hz / activeDivisor)) : 0.0;
        if (!g_cfg.pacing.enabled || vulkanOwnsPacing || vulkanTornDown) {
            g_limiter.ResetPhase();
        }
    }

    XrResult res = g_nextWaitFrame(session, info, state);

    LARGE_INTEGER afterWaitQpc{};
    QueryPerformanceCounter(&afterWaitQpc);

    if (XR_SUCCEEDED(res) && state) {
        if (state->predictedDisplayTime > 0) {
            g_lastPredictedDisplayTime.store(state->predictedDisplayTime, std::memory_order_relaxed);
        }
        if (state->predictedDisplayPeriod > 0) {
            const double rawDisplayHz = 1e9 / static_cast<double>(state->predictedDisplayPeriod);
            if (rawDisplayHz > 20.0 && rawDisplayHz < 200.0) {
                const double snappedPanel = HzTracker::SnapToCommonHz(rawDisplayHz).value_or(std::round(rawDisplayHz));
                if (std::abs(snappedPanel - s_panelHz) > 0.5) {
                    s_panelHz = snappedPanel;
                    s_sswHalfRateHits = 0;
                    s_sswFullRateHits = 0;
                    s_sswHalfRateActive = false;
                }
            }
            if (state->predictedDisplayTime > 0) {
                const double effectiveDisplayHz = (hz > 10.0) ? (hz / activeDivisor) : (1e9 / static_cast<double>(state->predictedDisplayPeriod));
                const int64_t expectedPeriodNs = (effectiveDisplayHz > 1.0) ? static_cast<int64_t>(std::llround(1e9 / effectiveDisplayHz)) : 0;
                g_xrPacingDiag.lastDisplayPeriodMs = static_cast<double>(state->predictedDisplayPeriod) * 1e-6;
                g_xrPacingDiag.lastExpectedPeriodMs = static_cast<double>(expectedPeriodNs) * 1e-6;
                if (s_warmupFrames >= 30 && g_xrPacingDiag.prevPredictedDisplayTime > 0 && expectedPeriodNs > 0) {
                    const int64_t displayDeltaNs = state->predictedDisplayTime - g_xrPacingDiag.prevPredictedDisplayTime;
                    if (displayDeltaNs > 0 && displayDeltaNs < 250000000LL) {
                        ++g_xrPacingDiag.hmdFrames;
                        const double gapMs = static_cast<double>(displayDeltaNs) * 1e-6;
                        if (gapMs > g_xrPacingDiag.hmdMaxGapMs) {
                            g_xrPacingDiag.hmdMaxGapMs = gapMs;
                        }
                        if (displayDeltaNs > static_cast<int64_t>(static_cast<double>(expectedPeriodNs) * 1.5)) {
                            ++g_xrPacingDiag.hmdDroppedSlots;
                        }
                    }
                }
                g_xrPacingDiag.prevPredictedDisplayTime = state->predictedDisplayTime;
            }
        }
    }

    if (s_qpcFreq > 0) {
        if (s_lastWaitExitQpc > 0) {
            const int64_t exitDeltaTicks = afterWaitQpc.QuadPart - s_lastWaitExitQpc;
            const double dt = static_cast<double>(exitDeltaTicks) / static_cast<double>(s_qpcFreq);
            if (!vulkanOwnsPacing && !vulkanTornDown && g_cfg.pacing.enabled && s_warmupFrames >= 30 && g_limiter.PeriodTicks() > 0) {
                const int64_t tolTicks = (std::max)(int64_t{1}, static_cast<int64_t>(std::llround(0.0001 * static_cast<double>(s_qpcFreq))));
                if (exitDeltaTicks < (g_limiter.PeriodTicks() - tolTicks)) {
                    ++g_xrPacingDiag.runtimeUnderCapCount;
                }
            }
            if (dt > 0.250) {
                s_sswHalfRateHits = 0;
                s_sswFullRateHits = 0;
            } else if (dt > 0.004 && dt < 0.050) {
                if (s_warmupFrames < 30) {
                    s_warmupFrames++;
                }

                const double measuredHz = 1.0 / dt;
                const double halfPanel = s_panelHz * 0.5;
                if (!manualSubRate && !panelAlreadyHalf && !s_sswHalfRateActive) {
                    if (std::abs(measuredHz - halfPanel) <= (halfPanel * 0.035)) {
                        s_sswHalfRateHits++;
                        if (s_sswHalfRateHits >= 40) {
                            s_sswHalfRateActive = true;
                            s_sswHalfRateHits = 0;
                            s_sswFullRateHits = 0;
                            LogMessage(LogLevel::Info, "OpenXR Pacing: SSW half-rate lock detected (" +
                                       std::to_string(static_cast<int>(std::lround(halfPanel))) + " Hz / " +
                                       std::to_string(static_cast<int>(std::lround(s_panelHz))) + " Hz panel).");
                        }
                    } else if (measuredHz > (halfPanel * 1.10)) {
                        s_sswHalfRateHits = 0;
                    } else if (s_sswHalfRateHits > 0) {
                        s_sswHalfRateHits--;
                    }
                } else if (!manualSubRate && !panelAlreadyHalf && s_sswHalfRateActive) {
                    if (measuredHz >= (s_panelHz * 0.85)) {
                        s_sswFullRateHits++;
                        if (s_sswFullRateHits >= 40) {
                            s_sswHalfRateActive = false;
                            s_sswFullRateHits = 0;
                            s_sswHalfRateHits = 0;
                            LogMessage(LogLevel::Info, "OpenXR Pacing: SSW half-rate disengaged; returning to native panel rate (" +
                                       std::to_string(static_cast<int>(std::lround(s_panelHz))) + " Hz).");
                        }
                    } else if (measuredHz <= (halfPanel * 1.10)) {
                        s_sswFullRateHits = 0;
                    } else if (s_sswFullRateHits > 0) {
                        s_sswFullRateHits--;
                    }
                }
            }
        }
        s_lastWaitExitQpc = afterWaitQpc.QuadPart;
    }

    if (!vulkanOwnsPacing && !vulkanTornDown) {
        const wchar_t* apiLabel = g_d3d11Device ? L"OpenXR (D3D11)" : (g_d3d12Use11On12 ? L"OpenXR (D3D12)" : L"OpenXR (VDXR Bridge)");
        int32_t vrsStatus = 0;
        if (IsOpenCompositeActive() || IsCurrentProcessVrsAutoExcluded()) {
            vrsStatus = -1;
        } else if (g_d3d12Device) {
            const int32_t st12 = VrsFoveatedD3D12::Instance().GetVrsStatus();
            vrsStatus = (st12 > 0) ? 2 : st12;
        } else if (g_d3d11Device) {
            vrsStatus = VrsFoveatedD3D11::Instance().GetVrsStatus();
        }

        int32_t maskStatus = 0;
        if (IsOpenCompositeActive()) {
            maskStatus = -1;
        } else if (!g_cfg.mask.enabled) {
            maskStatus = 0;
        } else {
            maskStatus = g_maskWasActiveInSession.load(std::memory_order_relaxed) ? 1 : 0;
        }
        g_shm.UpdateSessionTelemetry(apiLabel, hz, targetFps,
                                     reportedRawHz, reportedSsw,
                                     vrsStatus, maskStatus,
                                     g_lastInW, g_lastInH, g_lastOutW, g_lastOutH,
                                     g_lastFormat, g_upscaleStatus, g_lastHResult);
    }
    return res;
}

XrResult XRAPI_CALL Impl_xrEndFrame(XrSession session, const XrFrameEndInfo* frameEndInfo) {
    if (!g_nextEndFrame) return XR_ERROR_HANDLE_INVALID;
    if (!g_d3d11Device) {
        if (g_d3d12Device && !IsCurrentProcessBlacklisted() && frameEndInfo && frameEndInfo->layerCount > 0 && frameEndInfo->layers) {
            uint32_t projEyeW = 0;
            uint32_t projEyeH = 0;
            for (uint32_t i = 0; i < frameEndInfo->layerCount; ++i) {
                const auto* layer = frameEndInfo->layers[i];
                if (layer && layer->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
                    const auto* proj = reinterpret_cast<const XrCompositionLayerProjection*>(layer);
                    if (proj->viewCount >= 2 && proj->views) {
                        const int32_t extW = proj->views[0].subImage.imageRect.extent.width;
                        const int32_t extH = proj->views[0].subImage.imageRect.extent.height;
                        if (extW > 0 && extH > 0) {
                            projEyeW = static_cast<uint32_t>(extW);
                            projEyeH = static_cast<uint32_t>(extH);
                            break;
                        }
                    }
                }
            }
            if (projEyeW > 0 && projEyeH > 0) {
                const bool ffr12Enabled = !IsOpenCompositeActive() && !IsCurrentProcessVrsAutoExcluded() && (g_cfg.ffr.openxrEnabled || (g_cfg.vrs12.debugMode > 0));
                const int dbg12 = g_cfg.vrs12.debugMode;
                if ((projEyeW != g_vrsTargetEyeW || projEyeH != g_vrsTargetEyeH) &&
                    ShouldLogVrsTargetEye(projEyeW, projEyeH)) {
                    LogMessage(LogLevel::Info, "VRS12: OpenXR target eye " + std::to_string(projEyeW) + "x" + std::to_string(projEyeH) + " (from projection layer)");
                }
                if (projEyeW != g_vrsTargetEyeW || projEyeH != g_vrsTargetEyeH || ffr12Enabled != g_vrsLastEnabled || dbg12 != g_vrsLastDebugMode) {
                    g_vrsTargetEyeW = projEyeW;
                    g_vrsTargetEyeH = projEyeH;
                    g_vrsLastEnabled = ffr12Enabled;
                    g_vrsLastDebugMode = dbg12;
                    VrsFoveatedD3D12::Instance().UpdateTarget(g_d3d12Device.Get(), ffr12Enabled, projEyeW, projEyeH, dbg12);
                }
            }
            VrsFoveatedD3D12::Instance().EndFrame();
        }

        if (!g_d3d12Use11On12) {
            if (g_vdxrBridgeStandby.load(std::memory_order_relaxed) && !g_vdxrBridgeActive.load(std::memory_order_relaxed)) {
                const uint32_t frames = g_vdxrWarmupFrames.fetch_add(1, std::memory_order_relaxed) + 1;
                if (frames >= 60) {
#ifdef _WIN64
                    if (GetModuleHandleW(L"VirtualDesktop.LibOVRRT64_1.dll") ||
                        GetModuleHandleW(L"LibOVRRT64_1.dll") ||
                        GetModuleHandleW(L"LibPVRRT64_1_X.dll")) {
#else
                    if (GetModuleHandleW(L"VirtualDesktop.LibOVRRT32_1.dll") ||
                        GetModuleHandleW(L"LibOVRRT32_1.dll") ||
                        GetModuleHandleW(L"LibPVRRT32_1_X.dll")) {
#endif
                        g_vdxrBridgeStandby.store(false, std::memory_order_relaxed);
                        SetOpenXrSessionActive(true);
                        g_vdxrBridgeActive.store(true, std::memory_order_relaxed);
                        EnsureHookDllLoadedForVdxrBridge();
                    } else if (frames >= 300) {
                        g_vdxrBridgeStandby.store(false, std::memory_order_relaxed);
                    }
                }
            }
            const XrResult endRes = g_nextEndFrame(session, frameEndInfo);
            RecordOpenXrEndFrameTiming();
            return endRes;
        }
    }

    if (IsCurrentProcessBlacklisted() || !frameEndInfo || frameEndInfo->layerCount == 0 || !frameEndInfo->layers) {
        const XrResult endRes = g_nextEndFrame(session, frameEndInfo);
        RecordOpenXrEndFrameTiming();
        return endRes;
    }

    if (g_d3d11Device && g_d3d11Context) {
        uint32_t projEyeW = 0;
        uint32_t projEyeH = 0;
        for (uint32_t i = 0; i < frameEndInfo->layerCount; ++i) {
            const auto* layer = frameEndInfo->layers[i];
            if (layer && layer->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
                const auto* proj = reinterpret_cast<const XrCompositionLayerProjection*>(layer);
                if (proj->viewCount >= 2 && proj->views) {
                    const int32_t extW = proj->views[0].subImage.imageRect.extent.width;
                    const int32_t extH = proj->views[0].subImage.imageRect.extent.height;
                    if (extW > 0 && extH > 0) {
                        projEyeW = static_cast<uint32_t>(extW);
                        projEyeH = static_cast<uint32_t>(extH);
                        break;
                    }
                }
            }
        }

        if (projEyeW > 0 && projEyeH > 0) {
            const bool ffrEnabled = !IsOpenCompositeActive() && !IsCurrentProcessVrsAutoExcluded() && (g_cfg.ffr.openxrEnabled || (g_cfg.ffr.debugMode > 0));
            const int dbgMode = g_cfg.ffr.debugMode;

            if ((projEyeW != g_vrsTargetEyeW || projEyeH != g_vrsTargetEyeH) &&
                ShouldLogVrsTargetEye(projEyeW, projEyeH)) {
                LogMessage(LogLevel::Info, "VRS: OpenXR target eye " + std::to_string(projEyeW) + "x" + std::to_string(projEyeH) + " (from projection layer)");
            }

            if (projEyeW != g_vrsTargetEyeW || projEyeH != g_vrsTargetEyeH || ffrEnabled != g_vrsLastEnabled || dbgMode != g_vrsLastDebugMode) {
                g_vrsTargetEyeW = projEyeW;
                g_vrsTargetEyeH = projEyeH;
                g_vrsLastEnabled = ffrEnabled;
                g_vrsLastDebugMode = dbgMode;
                VrsFoveatedD3D11::Instance().UpdateTarget(g_d3d11Device.Get(), g_d3d11Context.Get(), ffrEnabled, projEyeW, projEyeH, dbgMode);
            }
        }
        VrsFoveatedD3D11::Instance().EndFrame();
    }

    std::vector<const XrCompositionLayerBaseHeader*> remapped(frameEndInfo->layerCount);
    std::vector<XrCompositionLayerProjection> projCopies;
    std::vector<std::vector<XrCompositionLayerProjectionView>> viewsCopies;
    std::vector<XrCompositionLayerQuad> quadCopies;
    projCopies.reserve(frameEndInfo->layerCount);
    viewsCopies.reserve(frameEndInfo->layerCount);
    quadCopies.reserve(frameEndInfo->layerCount);

    std::lock_guard<std::mutex> lock(g_layerMutex);

    for (uint32_t i = 0; i < frameEndInfo->layerCount; ++i) {
        const auto* layer = frameEndInfo->layers[i];
        if (!layer) continue;

        if (layer->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
            const auto* proj = reinterpret_cast<const XrCompositionLayerProjection*>(layer);
            XrCompositionLayerProjection copy = *proj;
            std::vector<XrCompositionLayerProjectionView> vCopy(proj->views, proj->views + proj->viewCount);

            for (uint32_t v = 0; v < copy.viewCount; ++v) {
                auto& view = vCopy[v];
                auto it = g_swapchains.find(view.subImage.swapchain);
                if (it != g_swapchains.end()) {
                    auto& p = it->second;
                    p.lastUsedAsQuad = false;
                    if (!p.lastReleaseWas1to1) {
                        const double sx = static_cast<double>(p.realWidth) / p.appWidth;
                        const double sy = static_cast<double>(p.realHeight) / p.appHeight;

                        view.subImage.imageRect.offset.x = static_cast<int32_t>(std::lround(view.subImage.imageRect.offset.x * sx));
                        view.subImage.imageRect.offset.y = static_cast<int32_t>(std::lround(view.subImage.imageRect.offset.y * sy));
                        view.subImage.imageRect.extent.width = static_cast<int32_t>(std::lround(view.subImage.imageRect.extent.width * sx));
                        view.subImage.imageRect.extent.height = static_cast<int32_t>(std::lround(view.subImage.imageRect.extent.height * sy));
                    }
                }
            }
            viewsCopies.push_back(std::move(vCopy));
            copy.views = viewsCopies.back().data();
            projCopies.push_back(copy);
            remapped[i] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projCopies.back());
        } else if (layer->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
            const auto* quad = reinterpret_cast<const XrCompositionLayerQuad*>(layer);
            auto it = g_swapchains.find(quad->subImage.swapchain);
            if (it != g_swapchains.end()) {
                auto& p = it->second;
                p.lastUsedAsQuad = true;
                if (!p.lastReleaseWas1to1) {
                    XrCompositionLayerQuad qCopy = *quad;
                    const double sx = static_cast<double>(p.realWidth) / p.appWidth;
                    const double sy = static_cast<double>(p.realHeight) / p.appHeight;

                    qCopy.subImage.imageRect.offset.x = static_cast<int32_t>(std::lround(qCopy.subImage.imageRect.offset.x * sx));
                    qCopy.subImage.imageRect.offset.y = static_cast<int32_t>(std::lround(qCopy.subImage.imageRect.offset.y * sy));
                    qCopy.subImage.imageRect.extent.width = static_cast<int32_t>(std::lround(qCopy.subImage.imageRect.extent.width * sx));
                    qCopy.subImage.imageRect.extent.height = static_cast<int32_t>(std::lround(qCopy.subImage.imageRect.extent.height * sy));
                    quadCopies.push_back(qCopy);
                    remapped[i] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quadCopies.back());
                } else {
                    remapped[i] = layer;
                }
            } else {
                remapped[i] = layer;
            }
        } else {
            remapped[i] = layer;
        }
    }

    XrFrameEndInfo modified = *frameEndInfo;
    modified.layers = remapped.data();
    const XrResult endRes = g_nextEndFrame(session, &modified);
    RecordOpenXrEndFrameTiming();
    return endRes;
}

void ResolveProcPointers(XrInstance instance) {
    if (!g_nextGetInstanceProcAddr || instance == XR_NULL_HANDLE) return;
    g_nextCreateSession = nullptr;
    g_nextGetInstanceProcAddr(instance, "xrCreateSession", reinterpret_cast<PFN_xrVoidFunction*>(&g_nextCreateSession));
    g_nextDestroySession = nullptr;
    g_nextGetInstanceProcAddr(instance, "xrDestroySession", reinterpret_cast<PFN_xrVoidFunction*>(&g_nextDestroySession));
    g_nextDestroyInstance = nullptr;
    g_nextGetInstanceProcAddr(instance, "xrDestroyInstance", reinterpret_cast<PFN_xrVoidFunction*>(&g_nextDestroyInstance));
    g_nextEnumerateViewConfigurationViews = nullptr;
    g_nextGetInstanceProcAddr(instance, "xrEnumerateViewConfigurationViews", reinterpret_cast<PFN_xrVoidFunction*>(&g_nextEnumerateViewConfigurationViews));
    g_nextCreateSwapchain = nullptr;
    g_nextGetInstanceProcAddr(instance, "xrCreateSwapchain", reinterpret_cast<PFN_xrVoidFunction*>(&g_nextCreateSwapchain));
    g_nextDestroySwapchain = nullptr;
    g_nextGetInstanceProcAddr(instance, "xrDestroySwapchain", reinterpret_cast<PFN_xrVoidFunction*>(&g_nextDestroySwapchain));
    g_nextEnumerateSwapchainImages = nullptr;
    g_nextGetInstanceProcAddr(instance, "xrEnumerateSwapchainImages", reinterpret_cast<PFN_xrVoidFunction*>(&g_nextEnumerateSwapchainImages));
    g_nextAcquireSwapchainImage = nullptr;
    g_nextGetInstanceProcAddr(instance, "xrAcquireSwapchainImage", reinterpret_cast<PFN_xrVoidFunction*>(&g_nextAcquireSwapchainImage));
    g_nextWaitSwapchainImage = nullptr;
    g_nextGetInstanceProcAddr(instance, "xrWaitSwapchainImage", reinterpret_cast<PFN_xrVoidFunction*>(&g_nextWaitSwapchainImage));
    g_nextReleaseSwapchainImage = nullptr;
    g_nextGetInstanceProcAddr(instance, "xrReleaseSwapchainImage", reinterpret_cast<PFN_xrVoidFunction*>(&g_nextReleaseSwapchainImage));
    g_nextEndFrame = nullptr;
    g_nextGetInstanceProcAddr(instance, "xrEndFrame", reinterpret_cast<PFN_xrVoidFunction*>(&g_nextEndFrame));
    g_nextWaitFrame = nullptr;
    g_nextGetInstanceProcAddr(instance, "xrWaitFrame", reinterpret_cast<PFN_xrVoidFunction*>(&g_nextWaitFrame));
    g_nextGetVisibilityMaskKHR = nullptr;
    g_nextGetInstanceProcAddr(instance, "xrGetVisibilityMaskKHR", reinterpret_cast<PFN_xrVoidFunction*>(&g_nextGetVisibilityMaskKHR));
    g_nextLocateViews = nullptr;
    g_nextGetInstanceProcAddr(instance, "xrLocateViews", reinterpret_cast<PFN_xrVoidFunction*>(&g_nextLocateViews));
    g_nextPollEvent = nullptr;
    g_nextGetInstanceProcAddr(instance, "xrPollEvent", reinterpret_cast<PFN_xrVoidFunction*>(&g_nextPollEvent));
    g_nextCreateReferenceSpace = nullptr;
    g_nextGetInstanceProcAddr(instance, "xrCreateReferenceSpace", reinterpret_cast<PFN_xrVoidFunction*>(&g_nextCreateReferenceSpace));
    g_nextDestroySpace = nullptr;
    g_nextGetInstanceProcAddr(instance, "xrDestroySpace", reinterpret_cast<PFN_xrVoidFunction*>(&g_nextDestroySpace));
}

} // namespace

XRAPI_ATTR XrResult XRAPI_CALL Layer_xrGetInstanceProcAddr(XrInstance instance, const char* name, PFN_xrVoidFunction* function);

XRAPI_ATTR XrResult XRAPI_CALL Layer_xrCreateApiLayerInstance(const XrInstanceCreateInfo* info,
                                                              const XrApiLayerCreateInfo* layerInfo,
                                                              XrInstance* instance) {
    auto nextInfo = layerInfo ? layerInfo->nextInfo : nullptr;
    if (!nextInfo || !nextInfo->nextGetInstanceProcAddr || !nextInfo->nextCreateApiLayerInstance) {
        return XR_ERROR_INITIALIZATION_FAILED;
    }

    XrApiLayerCreateInfo localLayerInfo = *layerInfo;
    localLayerInfo.nextInfo = nextInfo->next;

    if (nextInfo->nextGetInstanceProcAddr == &Layer_xrGetInstanceProcAddr) {
        return nextInfo->nextCreateApiLayerInstance(info, &localLayerInfo, instance);
    }

    // Store nextGetInstanceProcAddr BEFORE calling nextCreateApiLayerInstance so any downstream
    // queries during instance creation never see a null g_nextGetInstanceProcAddr.
    g_nextGetInstanceProcAddr = nextInfo->nextGetInstanceProcAddr;

    XrResult res = nextInfo->nextCreateApiLayerInstance(info, &localLayerInfo, instance);
    if (XR_FAILED(res)) return res;

    if (instance && *instance != XR_NULL_HANDLE) {
        ResolveProcPointers(*instance);
    }
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL Layer_xrGetInstanceProcAddr(XrInstance instance, const char* name, PFN_xrVoidFunction* function) {
    if (!name || !function) return XR_ERROR_VALIDATION_FAILURE;

    // For pre-instance calls (instance == XR_NULL_HANDLE), always delegate to the runtime
    if (instance == XR_NULL_HANDLE) {
        return g_nextGetInstanceProcAddr ? g_nextGetInstanceProcAddr(instance, name, function) : XR_ERROR_HANDLE_INVALID;
    }

    // Lazily resolve if the application queries instance functions before our table is populated
    if (!g_nextCreateSession && g_nextGetInstanceProcAddr) {
        ResolveProcPointers(instance);
    }

    if (strcmp(name, "xrDestroyInstance") == 0 && g_nextDestroyInstance) *function = reinterpret_cast<PFN_xrVoidFunction>(Impl_xrDestroyInstance);
    else if (strcmp(name, "xrCreateSession") == 0 && g_nextCreateSession) *function = reinterpret_cast<PFN_xrVoidFunction>(Impl_xrCreateSession);
    else if (strcmp(name, "xrDestroySession") == 0 && g_nextDestroySession) *function = reinterpret_cast<PFN_xrVoidFunction>(Impl_xrDestroySession);
    else if (strcmp(name, "xrEnumerateViewConfigurationViews") == 0 && g_nextEnumerateViewConfigurationViews) *function = reinterpret_cast<PFN_xrVoidFunction>(Impl_xrEnumerateViewConfigurationViews);
    else if (strcmp(name, "xrCreateSwapchain") == 0 && g_nextCreateSwapchain) *function = reinterpret_cast<PFN_xrVoidFunction>(Impl_xrCreateSwapchain);
    else if (strcmp(name, "xrDestroySwapchain") == 0 && g_nextDestroySwapchain) *function = reinterpret_cast<PFN_xrVoidFunction>(Impl_xrDestroySwapchain);
    else if (strcmp(name, "xrEnumerateSwapchainImages") == 0 && g_nextEnumerateSwapchainImages) *function = reinterpret_cast<PFN_xrVoidFunction>(Impl_xrEnumerateSwapchainImages);
    else if (strcmp(name, "xrAcquireSwapchainImage") == 0 && g_nextAcquireSwapchainImage) *function = reinterpret_cast<PFN_xrVoidFunction>(Impl_xrAcquireSwapchainImage);
    else if (strcmp(name, "xrWaitSwapchainImage") == 0 && g_nextWaitSwapchainImage) *function = reinterpret_cast<PFN_xrVoidFunction>(Impl_xrWaitSwapchainImage);
    else if (strcmp(name, "xrReleaseSwapchainImage") == 0 && g_nextReleaseSwapchainImage) *function = reinterpret_cast<PFN_xrVoidFunction>(Impl_xrReleaseSwapchainImage);
    else if (strcmp(name, "xrEndFrame") == 0 && g_nextEndFrame) *function = reinterpret_cast<PFN_xrVoidFunction>(Impl_xrEndFrame);
    else if (strcmp(name, "xrWaitFrame") == 0 && g_nextWaitFrame) *function = reinterpret_cast<PFN_xrVoidFunction>(Impl_xrWaitFrame);
    else if (strcmp(name, "xrGetVisibilityMaskKHR") == 0) *function = reinterpret_cast<PFN_xrVoidFunction>(Impl_xrGetVisibilityMaskKHR);
    else if (strcmp(name, "xrLocateViews") == 0 && g_nextLocateViews) *function = reinterpret_cast<PFN_xrVoidFunction>(Impl_xrLocateViews);
    else if (strcmp(name, "xrPollEvent") == 0 && g_nextPollEvent) *function = reinterpret_cast<PFN_xrVoidFunction>(Impl_xrPollEvent);
    else return g_nextGetInstanceProcAddr ? g_nextGetInstanceProcAddr(instance, name, function) : XR_ERROR_FUNCTION_UNSUPPORTED;

    return XR_SUCCESS;
}

} // namespace vrpacing

extern "C" __declspec(dllexport) bool __cdecl VRPacingLayer_IsActiveD3D11() {
    return vrpacing::g_openXrD3D11Active.load(std::memory_order_relaxed);
}

extern "C" __declspec(dllexport) bool __cdecl VRPacingLayer_IsActiveSession() {
    return vrpacing::g_openXrSessionActive.load(std::memory_order_relaxed);
}

#if defined(_MSC_VER) && !defined(_WIN64)
#pragma comment(linker, "/EXPORT:xrNegotiateLoaderApiLayerInterface=_xrNegotiateLoaderApiLayerInterface@12")
#endif

extern "C" __declspec(dllexport) XRAPI_ATTR XrResult XRAPI_CALL xrNegotiateLoaderApiLayerInterface(
    const XrNegotiateLoaderInfo* loaderInfo,
    const char* layerName,
    XrNegotiateApiLayerRequest* apiLayerRequest) {
    (void)layerName;
    if (!loaderInfo || !apiLayerRequest) {
        return XR_ERROR_INITIALIZATION_FAILED;
    }

    if (loaderInfo->structType != XR_LOADER_INTERFACE_STRUCT_LOADER_INFO ||
        loaderInfo->structVersion != XR_LOADER_INFO_STRUCT_VERSION ||
        loaderInfo->structSize != sizeof(XrNegotiateLoaderInfo)) {
        return XR_ERROR_INITIALIZATION_FAILED;
    }

    if (apiLayerRequest->structType != XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST ||
        apiLayerRequest->structVersion != XR_API_LAYER_INFO_STRUCT_VERSION ||
        apiLayerRequest->structSize != sizeof(XrNegotiateApiLayerRequest)) {
        return XR_ERROR_INITIALIZATION_FAILED;
    }

    apiLayerRequest->layerInterfaceVersion = XR_CURRENT_LOADER_API_LAYER_VERSION;
    apiLayerRequest->layerApiVersion = XR_CURRENT_API_VERSION;
    apiLayerRequest->getInstanceProcAddr = vrpacing::Layer_xrGetInstanceProcAddr;
    apiLayerRequest->createApiLayerInstance = vrpacing::Layer_xrCreateApiLayerInstance;

    vrpacing::InitLogging();
    vrpacing::LogMessage(vrpacing::LogLevel::Info, "OpenXR Layer negotiated successfully with runtime.");

    return XR_SUCCESS;
}

#endif




