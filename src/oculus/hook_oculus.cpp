#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "MinHook.h"

#include "common/config_json.h"
#include "common/frame_limiter_win.h"
#include "common/logging_win.h"
#include "common/shared_memory_win.h"
#include "gfx/nis_upscaler_d3d11.h"
#include "gfx/vrs_foveated_d3d11.h"
#include "openvr/hook_openvr.h"
#include "third_party/oculus/ovr_minimal.h"
#include "vrpacing/frame_limiter_math.h"
#include "vrpacing/hz_tracker.h"

using Microsoft::WRL::ComPtr;

namespace vrpacing {
namespace {

// Minimal local ABI structs for ovr_GetFovStencil from OVR_CAPI.h
struct ovrVector2f_Local {
    float x;
    float y;
};

struct ovrFovStencilDesc_Local {
    int StencilType;
    int Eye;
    int StencilFlags;
    ovrFovPort FovPort;
};

struct ovrFovStencilMeshBuffer_Local {
    int AllocVertexCount;
    int UsedVertexCount;
    ovrVector2f_Local* VertexBuffer;
    int AllocIndexCount;
    int UsedIndexCount;
    uint16_t* IndexBuffer;
};

using ovrGetFovStencilFn = ovrResult(__cdecl*)(ovrSession, const ovrFovStencilDesc_Local*, ovrFovStencilMeshBuffer_Local*);

using ovrInitializeFn = ovrResult(__cdecl*)(const ovrInitParams*);
using ovrDestroyFn = void(__cdecl*)(ovrSession);
using ovrShutdownFn = void(__cdecl*)();
using ovrSubmitFrameFn = ovrResult(__cdecl*)(ovrSession, long long, const ovrViewScaleDesc*, ovrLayerHeader const* const*, unsigned int);
using ovrWaitToBeginFrameFn = ovrResult(__cdecl*)(ovrSession, long long);
using ovrGetFovTextureSizeFn = ovrSizei(__cdecl*)(ovrSession, ovrEyeType, ovrFovPort, float);
using ovrGetPredictedDisplayTimeFn = double(__cdecl*)(ovrSession, long long);

using ovrCreateTextureSwapChainDXFn = ovrResult(__cdecl*)(ovrSession, IUnknown*, const ovrTextureSwapChainDesc*, ovrTextureSwapChain*);
using ovrGetTextureSwapChainLengthFn = ovrResult(__cdecl*)(ovrSession, ovrTextureSwapChain, int*);
using ovrGetTextureSwapChainBufferDXFn = ovrResult(__cdecl*)(ovrSession, ovrTextureSwapChain, int, IID, void**);
using ovrGetTextureSwapChainDescFn = ovrResult(__cdecl*)(ovrSession, ovrTextureSwapChain, ovrTextureSwapChainDesc*);
using ovrGetTextureSwapChainCurrentIndexFn = ovrResult(__cdecl*)(ovrSession, ovrTextureSwapChain, int*);
using ovrCommitTextureSwapChainFn = ovrResult(__cdecl*)(ovrSession, ovrTextureSwapChain);
using ovrDestroyTextureSwapChainFn = void(__cdecl*)(ovrSession, ovrTextureSwapChain);
using ovrGetFloatFn = float(__cdecl*)(ovrSession, const char*, float);

ovrInitializeFn g_origInitialize = nullptr;
ovrDestroyFn g_origDestroy = nullptr;
ovrShutdownFn g_origShutdown = nullptr;
ovrDestroyTextureSwapChainFn g_origDestroyTextureSwapChain = nullptr;
ovrSubmitFrameFn g_origSubmit = nullptr;
ovrSubmitFrameFn g_origSubmit2 = nullptr;
ovrSubmitFrameFn g_origEndFrame = nullptr;
ovrWaitToBeginFrameFn g_origWaitToBeginFrame = nullptr;
ovrGetFovTextureSizeFn g_origGetFovTextureSize = nullptr;
ovrGetFovStencilFn g_origGetFovStencil = nullptr;
ovrGetPredictedDisplayTimeFn g_ovrGetPredictedDisplayTime = nullptr;
ovrGetFloatFn g_ovrGetFloat = nullptr;

ovrCreateTextureSwapChainDXFn g_ovrCreateTextureSwapChainDX = nullptr;
ovrGetTextureSwapChainLengthFn g_ovrGetTextureSwapChainLength = nullptr;
ovrGetTextureSwapChainBufferDXFn g_ovrGetTextureSwapChainBufferDX = nullptr;
ovrGetTextureSwapChainDescFn g_ovrGetTextureSwapChainDesc = nullptr;
ovrGetTextureSwapChainCurrentIndexFn g_ovrGetTextureSwapChainCurrentIndex = nullptr;
ovrCommitTextureSwapChainFn g_ovrCommitTextureSwapChain = nullptr;
ovrDestroyTextureSwapChainFn g_ovrDestroyTextureSwapChain = nullptr;

uint32_t g_oculusVersion = 0;
std::atomic<bool> g_waitToBeginCalled{ false };
std::atomic<bool> g_waitDiagLogged{ false };
std::atomic<bool> g_submitDiagLogged{ false };
std::atomic<bool> g_realVrVrsExcludedLogged{ false };
std::atomic<int> g_fovStencilLogCount{ 0 };
std::mutex g_oculusStateMutex;
FrameLimiterWin g_limiter;
HzTracker g_hzTracker;
RuntimeConfig g_cfg;
NisUpscalerD3D11 g_upscaler;
SharedMemoryClient g_shm;

uint32_t g_lastInW = 0;
uint32_t g_lastInH = 0;
uint32_t g_lastOutW = 0;
uint32_t g_lastOutH = 0;
uint32_t g_lastFormat = 0;
int32_t g_upscaleStatus = 0;
int32_t g_lastHResult = 0;

struct OculusOutputSwapchain {
    ovrTextureSwapChain chain = nullptr;
    int length = 0;
    int width = 0;
    int height = 0;
    std::vector<ComPtr<ID3D11Texture2D>> textures;
};

struct OculusSessionContext {
    ovrSession session = nullptr;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ovrTextureSwapChain lastInputChains[ovrEye_Count] = { nullptr, nullptr };
    int lastInputWidth[ovrEye_Count] = { 0, 0 };
    int lastInputHeight[ovrEye_Count] = { 0, 0 };
    int lastInputFormat[ovrEye_Count] = { 0, 0 };
    OculusOutputSwapchain outputChains[ovrEye_Count];
    struct LoggedSwapchainDesc {
        int eye;
        int inW;
        int inH;
        int format;
        int outW;
        int outH;
    };
    std::vector<LoggedSwapchainDesc> loggedSwapchains;
};

std::unique_ptr<OculusSessionContext> g_oculusCtx;

#ifdef _WIN64
constexpr const wchar_t* kVrpLayerDllName = L"VRPacingLayer.dll";
#else
constexpr const wchar_t* kVrpLayerDllName = L"VRPacingLayer32.dll";
#endif

bool IsOpenXrLayerHandlingD3D11() {
    HMODULE hLayer = GetModuleHandleW(kVrpLayerDllName);
    if (hLayer) {
        using IsActiveFn = bool(__cdecl*)();
        auto fn = reinterpret_cast<IsActiveFn>(GetProcAddress(hLayer, "VRPacingLayer_IsActiveD3D11"));
        if (fn && fn()) {
            return true;
        }
    }
    return g_shm.IsOpenXrD3D11ActiveForCurrentProcess();
}

bool IsOpenXrLayerSessionActive() {
    HMODULE hLayer = GetModuleHandleW(kVrpLayerDllName);
    if (hLayer) {
        using IsSessionFn = bool(__cdecl*)();
        auto fn = reinterpret_cast<IsSessionFn>(GetProcAddress(hLayer, "VRPacingLayer_IsActiveSession"));
        if (fn && fn()) {
            return true;
        }
    }
    return IsOpenXrLayerHandlingD3D11();
}

bool GetSwapChainBufferD3D11(ovrSession session, ovrTextureSwapChain chain, int index, ComPtr<ID3D11Texture2D>& outTex) {
    outTex.Reset();
    if (!g_ovrGetTextureSwapChainBufferDX || !chain) return false;

    if (g_ovrGetTextureSwapChainBufferDX(session, chain, index, IID_PPV_ARGS(outTex.GetAddressOf())) >= 0 && outTex) {
        return true;
    }

    ComPtr<IUnknown> unk;
    if (g_ovrGetTextureSwapChainBufferDX(session, chain, index, IID_PPV_ARGS(unk.GetAddressOf())) >= 0 && unk) {
        if (SUCCEEDED(unk->QueryInterface(IID_PPV_ARGS(outTex.GetAddressOf()))) && outTex) {
            return true;
        }
    }
    return false;
}

void EnsureInit() {
    static std::once_flag flag;
    std::call_once(flag, []() {
        InitLogging();
        g_cfg = LoadConfig();
        g_limiter.Initialize();
        LogMessage(LogLevel::Info, "Oculus LibOVR Hook initialized.");
    });
}

// Passive hook for ovr_GetFovStencil: always passes through, logs first 4 calls
ovrResult __cdecl Hooked_ovrGetFovStencil(ovrSession session,
                                          const ovrFovStencilDesc_Local* fovStencilDesc,
                                          ovrFovStencilMeshBuffer_Local* meshBuffer) {
    ovrResult res = g_origGetFovStencil ? g_origGetFovStencil(session, fovStencilDesc, meshBuffer) : -1;
    const int idx = g_fovStencilLogCount.fetch_add(1, std::memory_order_relaxed);
    if (idx < 4) {
        EnsureInit();
        const int sType = fovStencilDesc ? fovStencilDesc->StencilType : -1;
        const int sEye = fovStencilDesc ? fovStencilDesc->Eye : -1;
        const int sFlags = fovStencilDesc ? fovStencilDesc->StencilFlags : -1;
        const float uTan = fovStencilDesc ? fovStencilDesc->FovPort.UpTan : 0.0f;
        const float dTan = fovStencilDesc ? fovStencilDesc->FovPort.DownTan : 0.0f;
        const float lTan = fovStencilDesc ? fovStencilDesc->FovPort.LeftTan : 0.0f;
        const float rTan = fovStencilDesc ? fovStencilDesc->FovPort.RightTan : 0.0f;
        const int allocV = meshBuffer ? meshBuffer->AllocVertexCount : -1;
        const int usedV = meshBuffer ? meshBuffer->UsedVertexCount : -1;
        const int allocI = meshBuffer ? meshBuffer->AllocIndexCount : -1;
        const int usedI = meshBuffer ? meshBuffer->UsedIndexCount : -1;

        LogMessage(LogLevel::Info, "Oculus [ovr_GetFovStencil] call#" + std::to_string(idx + 1) +
                   " type=" + std::to_string(sType) +
                   " eye=" + std::to_string(sEye) +
                   " flags=" + std::to_string(sFlags) +
                   " FovPort(U=" + std::to_string(uTan) + ",D=" + std::to_string(dTan) +
                   ",L=" + std::to_string(lTan) + ",R=" + std::to_string(rTan) + ")" +
                   " Verts(Alloc=" + std::to_string(allocV) + ",Used=" + std::to_string(usedV) + ")" +
                   " Idx(Alloc=" + std::to_string(allocI) + ",Used=" + std::to_string(usedI) + ")" +
                   " res=" + std::to_string(res));
    }
    return res;
}

bool IsLegacyOculusLayer(const ovrLayerHeader* header) {
    if (!header) return false;
    if (g_oculusVersion > 0) {
        return g_oculusVersion < 25;
    }

    const auto* oldL = reinterpret_cast<const ovrOldLayerEyeFov*>(header);
    const auto* newL = reinterpret_cast<const ovrLayerEyeFov*>(header);

    if (oldL->ColorTexture[0] != nullptr &&
        oldL->Viewport[0].Size.w >= 256 && oldL->Viewport[0].Size.w <= 8192 &&
        oldL->Viewport[0].Size.h >= 256 && oldL->Viewport[0].Size.h <= 8192) {
        if (!newL->ColorTexture[0] ||
            newL->Viewport[0].Size.w < 256 || newL->Viewport[0].Size.w > 8192 ||
            newL->Viewport[0].Size.h < 256 || newL->Viewport[0].Size.h > 8192) {
            g_oculusVersion = 17;
            LogMessage(LogLevel::Info, "Oculus Hook: Legacy layer layout detected (< v25, e.g. Lone Echo). Locked g_oculusVersion = 17.");
            return true;
        }
    }
    return false;
}

bool IsLukeRossRealVrActive() {
    return (GetModuleHandleW(L"RealVR64.dll") != nullptr ||
            GetModuleHandleW(L"RealVR32.dll") != nullptr);
}

void CleanupOutputChains(OculusSessionContext& ctx) {
    if (ctx.outputChains[1].chain == ctx.outputChains[0].chain) {
        ctx.outputChains[1].chain = nullptr;
    }

    auto destroyChainFn = g_origDestroyTextureSwapChain ? g_origDestroyTextureSwapChain : g_ovrDestroyTextureSwapChain;
    for (int eye = 0; eye < ovrEye_Count; ++eye) {
        if (ctx.outputChains[eye].chain && destroyChainFn) {
            destroyChainFn(ctx.session, ctx.outputChains[eye].chain);
            ctx.outputChains[eye].chain = nullptr;
        }
        ctx.outputChains[eye].textures.clear();
        ctx.outputChains[eye].length = 0;
        ctx.outputChains[eye].width = 0;
        ctx.outputChains[eye].height = 0;
        ctx.lastInputChains[eye] = nullptr;
        ctx.lastInputWidth[eye] = 0;
        ctx.lastInputHeight[eye] = 0;
        ctx.lastInputFormat[eye] = 0;
    }
    g_upscaler.ClearCache();
}

void CleanupOculusSessionStateLocked(ovrSession targetSession, bool resetGlobalFlags, const char* reason) {
    const bool matchesCtx = g_oculusCtx && (targetSession == nullptr || g_oculusCtx->session == targetSession);
    ComPtr<ID3D11DeviceContext> ctxToFlush = matchesCtx ? g_oculusCtx->context : nullptr;

    if (matchesCtx) {
        CleanupOutputChains(*g_oculusCtx);
    }

    g_upscaler.Shutdown();
    VrsFoveatedD3D11::Instance().Shutdown(reason);

    if (matchesCtx) {
        g_oculusCtx.reset();
    }

    if (ctxToFlush) {
        ctxToFlush->Flush();
        ctxToFlush.Reset();
    }

    g_waitToBeginCalled.store(false, std::memory_order_relaxed);
    g_waitDiagLogged.store(false, std::memory_order_relaxed);
    g_submitDiagLogged.store(false, std::memory_order_relaxed);
    g_realVrVrsExcludedLogged.store(false, std::memory_order_relaxed);
    g_fovStencilLogCount.store(0, std::memory_order_relaxed);
    g_hzTracker.Reset();
    g_limiter.ResetPhase();
    g_lastInW = 0;
    g_lastInH = 0;
    g_lastOutW = 0;
    g_lastOutH = 0;
    g_lastFormat = 0;
    g_upscaleStatus = 0;
    g_lastHResult = 0;

    if (resetGlobalFlags) {
        g_oculusVersion = 0;
    }
}

bool IsOculusDebugLoggingEnabled() {
    const std::string& lvl = g_cfg.logging.level;
    return (lvl == "debug" || lvl == "DEBUG" || lvl == "Debug");
}

bool HasLoggedSwapchainInput(const OculusSessionContext& ctx, int eye, int inW, int inH, int format) {
    for (const auto& entry : ctx.loggedSwapchains) {
        if (entry.eye == eye && entry.inW == inW && entry.inH == inH && entry.format == format) {
            return true;
        }
    }
    return false;
}

bool ShouldLogSwapchainCreated(OculusSessionContext& ctx, int eye, int inW, int inH, int format, int outW, int outH) {
    if (IsOculusDebugLoggingEnabled()) {
        return true;
    }
    for (const auto& entry : ctx.loggedSwapchains) {
        if (entry.eye == eye && entry.inW == inW && entry.inH == inH &&
            entry.format == format && entry.outW == outW && entry.outH == outH) {
            return false;
        }
    }
    if (ctx.loggedSwapchains.size() < 64) {
        ctx.loggedSwapchains.push_back({ eye, inW, inH, format, outW, outH });
    }
    return true;
}

bool EnsureOutputChains(ovrSession session, ovrTextureSwapChain leftInput, ovrTextureSwapChain rightInput) {
    if (!session || !leftInput || !g_ovrGetTextureSwapChainDesc ||
        !g_ovrCreateTextureSwapChainDX || !g_ovrGetTextureSwapChainLength ||
        !g_ovrGetTextureSwapChainCurrentIndex || !g_ovrCommitTextureSwapChain) {
        return false;
    }

    if (!g_oculusCtx || g_oculusCtx->session != session) {
        if (g_oculusCtx) {
            CleanupOutputChains(*g_oculusCtx);
        }
        g_oculusCtx = std::make_unique<OculusSessionContext>();
        g_oculusCtx->session = session;
    }

    auto& ctx = *g_oculusCtx;

    ovrTextureSwapChain inChains[ovrEye_Count] = { leftInput, rightInput };

    ovrTextureSwapChainDesc leftDesc{};
    bool dimOrFmtChanged = false;
    if (leftInput && g_ovrGetTextureSwapChainDesc && g_ovrGetTextureSwapChainDesc(session, leftInput, &leftDesc) >= 0) {
        if (ctx.lastInputWidth[0] > 0 &&
            (leftDesc.Width != ctx.lastInputWidth[0] ||
             leftDesc.Height != ctx.lastInputHeight[0] ||
             static_cast<int>(leftDesc.Format) != ctx.lastInputFormat[0])) {
            dimOrFmtChanged = true;
        }
    }

    const bool chainsChanged = (leftInput != ctx.lastInputChains[0]) || (rightInput != ctx.lastInputChains[1]) || dimOrFmtChanged;
    const bool singleTexture = (rightInput == nullptr || rightInput == leftInput);
    if (!chainsChanged && ctx.outputChains[0].chain != nullptr &&
        (singleTexture || ctx.outputChains[1].chain != nullptr)) {
        return true;
    }

    CleanupOutputChains(ctx);

    ctx.lastInputChains[0] = leftInput;
    ctx.lastInputChains[1] = rightInput;

    for (int eye = 0; eye < ovrEye_Count; ++eye) {
        if (eye == 1 && singleTexture) {
            ctx.outputChains[1] = ctx.outputChains[0];
            ctx.lastInputWidth[1] = ctx.lastInputWidth[0];
            ctx.lastInputHeight[1] = ctx.lastInputHeight[0];
            ctx.lastInputFormat[1] = ctx.lastInputFormat[0];
            break;
        }

        ovrTextureSwapChain curIn = inChains[eye];
        if (!curIn) continue;

        ovrTextureSwapChainDesc desc{};
        ovrResult descRes = g_ovrGetTextureSwapChainDesc(session, curIn, &desc);
        if (descRes < 0) {
            g_upscaleStatus = -1;
            g_lastHResult = descRes;
            LogMessage(LogLevel::Error, "Oculus Hook: ovr_GetTextureSwapChainDesc failed. Res=" + std::to_string(descRes));
            CleanupOutputChains(ctx);
            return false;
        }
        if (desc.Type != ovrTexture_2D || desc.Width <= 0 || desc.Height <= 0) {
            CleanupOutputChains(ctx);
            return false;
        }

        ctx.lastInputWidth[eye] = desc.Width;
        ctx.lastInputHeight[eye] = desc.Height;
        ctx.lastInputFormat[eye] = static_cast<int>(desc.Format);
        g_lastFormat = static_cast<uint32_t>(desc.Format);
        g_lastInW = desc.Width;
        g_lastInH = desc.Height;

        if (!ctx.device) {
            ComPtr<ID3D11Texture2D> inTex0;
            if (GetSwapChainBufferD3D11(session, curIn, 0, inTex0) && inTex0) {
                inTex0->GetDevice(ctx.device.ReleaseAndGetAddressOf());
                if (ctx.device) {
                    ctx.device->GetImmediateContext(ctx.context.ReleaseAndGetAddressOf());
                    if (!g_upscaler.IsInitialized()) {
                        if (!g_upscaler.Initialize(ctx.device.Get())) {
                            g_upscaleStatus = -2;
                            LogMessage(LogLevel::Error, "Oculus Hook: Failed to initialize NisUpscalerD3D11.");
                        }
                    }
                }
            } else {
                static std::atomic<bool> s_warnedNonD3D11{ false };
                if (!s_warnedNonD3D11.exchange(true)) {
                    LogMessage(LogLevel::Warn, "Oculus Hook: Could not retrieve ID3D11Texture2D from current swapchain.");
                }
                CleanupOutputChains(ctx);
                return false;
            }
        }

        if (!ctx.device) {
            g_upscaleStatus = -2;
            LogMessage(LogLevel::Error, "Oculus Hook: Could not capture ID3D11Device from swapchain.");
            CleanupOutputChains(ctx);
            return false;
        }

        const double s = (g_cfg.upscaling.scale > 1.0f) ? g_cfg.upscaling.scale : 1.0f;
        int outW = static_cast<int>((std::max)(1.0, std::floor(desc.Width * s)));
        int outH = static_cast<int>((std::max)(1.0, std::floor(desc.Height * s)));

        const uint64_t px = static_cast<uint64_t>(outW) * static_cast<uint64_t>(outH);
        if (px > g_cfg.upscaling.maxOutputPixels) {
            const double factor = std::sqrt(static_cast<double>(g_cfg.upscaling.maxOutputPixels) / static_cast<double>(px));
            outW = (std::max)(2, static_cast<int>(std::floor(outW * factor)) & ~1);
            outH = (std::max)(2, static_cast<int>(std::floor(outH * factor)) & ~1);
        }

        g_lastOutW = outW;
        g_lastOutH = outH;

        ovrTextureSwapChainDesc outDesc = desc;
        outDesc.Width = outW;
        outDesc.Height = outH;
        outDesc.SampleCount = 1;
        outDesc.MipLevels = 1;
        outDesc.BindFlags = ovrTextureBind_DX_RenderTarget | ovrTextureBind_DX_UnorderedAccess;
        outDesc.MiscFlags = desc.MiscFlags | ovrTextureMisc_DX_Typeless;

        ovrTextureSwapChain outChain = nullptr;
        ovrResult createRes = g_ovrCreateTextureSwapChainDX(session, ctx.device.Get(), &outDesc, &outChain);
        if (createRes < 0 || !outChain) {
            outDesc.BindFlags = ovrTextureBind_DX_RenderTarget;
            outDesc.MiscFlags = desc.MiscFlags;
            createRes = g_ovrCreateTextureSwapChainDX(session, ctx.device.Get(), &outDesc, &outChain);
        }

        if (createRes < 0 || !outChain) {
            g_upscaleStatus = -1;
            g_lastHResult = createRes;
            LogMessage(LogLevel::Error, "Oculus Hook: ovr_CreateTextureSwapChainDX failed. Res=" + std::to_string(createRes));
            CleanupOutputChains(ctx);
            return false;
        }

        int len = 0;
        g_ovrGetTextureSwapChainLength(session, outChain, &len);

        ctx.outputChains[eye].chain = outChain;
        ctx.outputChains[eye].length = len;
        ctx.outputChains[eye].width = outW;
        ctx.outputChains[eye].height = outH;
        ctx.outputChains[eye].textures.reserve(len);

        for (int i = 0; i < len; ++i) {
            ComPtr<ID3D11Texture2D> tex;
            GetSwapChainBufferD3D11(session, outChain, i, tex);
            ctx.outputChains[eye].textures.push_back(tex);
        }

        if (ShouldLogSwapchainCreated(ctx, eye, desc.Width, desc.Height, static_cast<int>(desc.Format), outW, outH)) {
            LogMessage(LogLevel::Info, "Oculus Output Swapchain [eye " + std::to_string(eye) + "] created: " +
                       std::to_string(desc.Width) + "x" + std::to_string(desc.Height) +
                       " (FMT=" + std::to_string(desc.Format) + ") -> " +
                       std::to_string(outW) + "x" + std::to_string(outH));
        }
    }

    return true;
}

void ProcessAndUpscaleLayer(ovrSession session,
                            ovrTextureSwapChain inLeft,
                            ovrTextureSwapChain inRight,
                            const ovrRecti inViewport[ovrEye_Count],
                            const ovrFovPort inFov[ovrEye_Count],
                            ovrTextureSwapChain outColor[ovrEye_Count],
                            ovrRecti outViewport[ovrEye_Count]) {
    if (!inLeft || !inViewport || inViewport[0].Size.w <= 0 || inViewport[0].Size.h <= 0) {
        outColor[0] = inLeft;
        outColor[1] = inRight;
        if (inViewport) {
            outViewport[0] = inViewport[0];
            outViewport[1] = inViewport[1];
        }
        return;
    }

    if (inLeft && g_oculusCtx && g_ovrGetTextureSwapChainDesc) {
        ovrTextureSwapChainDesc curDesc{};
        if (g_ovrGetTextureSwapChainDesc(session, inLeft, &curDesc) >= 0) {
            if (g_oculusCtx->lastInputWidth[0] > 0 &&
                (curDesc.Width != g_oculusCtx->lastInputWidth[0] ||
                 curDesc.Height != g_oculusCtx->lastInputHeight[0] ||
                 static_cast<int>(curDesc.Format) != g_oculusCtx->lastInputFormat[0])) {
                if (IsOculusDebugLoggingEnabled() ||
                    !HasLoggedSwapchainInput(*g_oculusCtx, 0, curDesc.Width, curDesc.Height, static_cast<int>(curDesc.Format))) {
                    LogMessage(LogLevel::Info, "Oculus Hook: Swapchain resolution/format changed (" +
                               std::to_string(g_oculusCtx->lastInputWidth[0]) + "x" + std::to_string(g_oculusCtx->lastInputHeight[0]) +
                               " FMT=" + std::to_string(g_oculusCtx->lastInputFormat[0]) +
                               " -> " + std::to_string(curDesc.Width) + "x" + std::to_string(curDesc.Height) +
                               " FMT=" + std::to_string(curDesc.Format) + "). Recreating output...");
                }
                CleanupOutputChains(*g_oculusCtx);
            }
        }
    }

    if (!EnsureOutputChains(session, inLeft, inRight)) {
        outColor[0] = inLeft;
        outColor[1] = inRight;
        outViewport[0] = inViewport[0];
        outViewport[1] = inViewport[1];
        return;
    }

    auto& ctx = *g_oculusCtx;
    const bool singleTexture = (inRight == nullptr || inRight == inLeft);
    bool anySuccess = false;

    float leftProjX = 0.5f, leftProjY = 0.5f;
    float rightProjX = 0.5f, rightProjY = 0.5f;
    if (inFov) {
        const float denomX0 = inFov[0].RightTan + inFov[0].LeftTan;
        if (std::abs(denomX0) > 0.0001f) {
            leftProjX = 0.5f * (1.0f + (inFov[0].RightTan - inFov[0].LeftTan) / denomX0);
        }
        const float denomY0 = inFov[0].DownTan + inFov[0].UpTan;
        if (std::abs(denomY0) > 0.0001f) {
            leftProjY = 0.5f * (1.0f + (inFov[0].DownTan - inFov[0].UpTan) / denomY0);
        }

        const float denomX1 = inFov[1].RightTan + inFov[1].LeftTan;
        if (std::abs(denomX1) > 0.0001f) {
            rightProjX = 0.5f * (1.0f + (inFov[1].RightTan - inFov[1].LeftTan) / denomX1);
        }
        const float denomY1 = inFov[1].DownTan + inFov[1].UpTan;
        if (std::abs(denomY1) > 0.0001f) {
            rightProjY = 0.5f * (1.0f + (inFov[1].DownTan - inFov[1].UpTan) / denomY1);
        }
    }

    ovrTextureSwapChainDesc inDesc0{};
    if (g_ovrGetTextureSwapChainDesc(session, inLeft, &inDesc0) < 0) {
        outColor[0] = inLeft;
        outColor[1] = inRight;
        outViewport[0] = inViewport[0];
        outViewport[1] = inViewport[1];
        return;
    }

    VrsTextureMode vrsMode = VrsTextureMode::SingleEye;
    if (inDesc0.ArraySize >= 2) {
        vrsMode = VrsTextureMode::TextureArray;
    } else if (singleTexture) {
        vrsMode = VrsTextureMode::CombinedSideBySide;
    }

    const uint32_t eyeW = static_cast<uint32_t>(inViewport[0].Size.w);
    const uint32_t eyeH = static_cast<uint32_t>(inViewport[0].Size.h);
    const bool realVrActive = IsLukeRossRealVrActive();
    if (realVrActive && !g_realVrVrsExcludedLogged.exchange(true, std::memory_order_relaxed)) {
        LogMessage(LogLevel::Info, "Oculus Hook: RealVR64.dll detected (Luke Ross interop). D3D11 VRS auto-excluded; NIS, SMAA and Pacing remain active.");
    }
    const bool vrsActive = g_cfg.ffr.enabled && !IsOpenXrLayerSessionActive() && !realVrActive;

    if (ctx.device && ctx.context && !realVrActive) {
        VrsFoveatedD3D11::Instance().UpdateTarget(
            ctx.device.Get(),
            ctx.context.Get(),
            vrsActive,
            eyeW,
            eyeH,
            vrsMode,
            leftProjX, leftProjY,
            rightProjX, rightProjY
        );
    }

    if (!g_cfg.upscaling.enabled || (g_cfg.upscaling.scale <= 1.0f)) {
        outColor[0] = inLeft;
        outColor[1] = inRight;
        outViewport[0] = inViewport[0];
        outViewport[1] = inViewport[1];
        return;
    }

    struct ScopedNullRenderTargets {
        ID3D11DeviceContext* ctx = nullptr;
        ID3D11RenderTargetView* prevRtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
        ID3D11DepthStencilView* prevDsv = nullptr;

        explicit ScopedNullRenderTargets(ID3D11DeviceContext* c) : ctx(c) {
            if (ctx) {
                ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, prevRtvs, &prevDsv);
                ID3D11RenderTargetView* nullRTV[1] = { nullptr };
                ctx->OMSetRenderTargets(1, nullRTV, nullptr);
            }
        }

        ~ScopedNullRenderTargets() {
            if (ctx) {
                ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, prevRtvs, prevDsv);
            }
            for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
                if (prevRtvs[i]) {
                    prevRtvs[i]->Release();
                }
            }
            if (prevDsv) {
                prevDsv->Release();
            }
        }

        ScopedNullRenderTargets(const ScopedNullRenderTargets&) = delete;
        ScopedNullRenderTargets& operator=(const ScopedNullRenderTargets&) = delete;
    };

    ScopedNullRenderTargets rtvGuard(ctx.context.Get());

    const bool hasRightVp = (inViewport[1].Size.w > 0 && inViewport[1].Size.h > 0);
    const bool identicalMonoRect = singleTexture && (inDesc0.ArraySize <= 1) && hasRightVp &&
        inViewport[0].Pos.x == inViewport[1].Pos.x &&
        inViewport[0].Pos.y == inViewport[1].Pos.y &&
        inViewport[0].Size.w == inViewport[1].Size.w &&
        inViewport[0].Size.h == inViewport[1].Size.h;

    for (int eye = 0; eye < ovrEye_Count; ++eye) {
        if (eye == 1 && singleTexture && !hasRightVp) {
            outColor[1] = inRight;
            outViewport[1] = inViewport[1];
            continue;
        }
        if (eye == 1 && identicalMonoRect) {
            outColor[1] = (inRight == nullptr) ? nullptr : outColor[0];
            outViewport[1] = outViewport[0];
            continue;
        }

        ovrTextureSwapChain curIn = (eye == 1 && singleTexture) ? inLeft : (eye == 0 ? inLeft : inRight);
        if (!curIn || inViewport[eye].Size.w <= 0 || inViewport[eye].Size.h <= 0 ||
            !ctx.outputChains[eye].chain || ctx.outputChains[eye].length <= 0 || ctx.outputChains[eye].textures.empty()) {
            outColor[eye] = (eye == 1 && inRight == nullptr) ? nullptr : curIn;
            outViewport[eye] = inViewport[eye];
            continue;
        }

        int inLen = 0;
        g_ovrGetTextureSwapChainLength(session, curIn, &inLen);
        if (inLen <= 0) continue;

        int inIdx = 0;
        g_ovrGetTextureSwapChainCurrentIndex(session, curIn, &inIdx);
        inIdx = (inIdx - 1 + inLen) % inLen;

        ComPtr<ID3D11Texture2D> inTex;
        if (!GetSwapChainBufferD3D11(session, curIn, inIdx, inTex) || !inTex) {
            continue;
        }

        int outIdx = 0;
        g_ovrGetTextureSwapChainCurrentIndex(session, ctx.outputChains[eye].chain, &outIdx);
        if (outIdx < 0 || outIdx >= static_cast<int>(ctx.outputChains[eye].textures.size())) outIdx = 0;

        ID3D11Texture2D* outTex = ctx.outputChains[eye].textures[outIdx].Get();
        if (!outTex) continue;

        ovrTextureSwapChainDesc inDesc{};
        if (g_ovrGetTextureSwapChainDesc(session, curIn, &inDesc) < 0) {
            continue;
        }

        const double sx = inDesc.Width ? static_cast<double>(ctx.outputChains[eye].width) / inDesc.Width : 1.0;
        const double sy = inDesc.Height ? static_cast<double>(ctx.outputChains[eye].height) / inDesc.Height : 1.0;

        ViewportRect srcR{};
        srcR.x = static_cast<uint32_t>(inViewport[eye].Pos.x);
        srcR.y = static_cast<uint32_t>(inViewport[eye].Pos.y);
        srcR.width = static_cast<uint32_t>(inViewport[eye].Size.w);
        srcR.height = static_cast<uint32_t>(inViewport[eye].Size.h);

        ViewportRect dstR{};
        dstR.x = static_cast<uint32_t>(std::lround(srcR.x * sx));
        dstR.y = static_cast<uint32_t>(std::lround(srcR.y * sy));
        dstR.width = static_cast<uint32_t>(std::lround(srcR.width * sx));
        dstR.height = static_cast<uint32_t>(std::lround(srcR.height * sy));

        float projX = (eye == 0) ? leftProjX : rightProjX;
        float projY = (eye == 0) ? leftProjY : rightProjY;

        UpscaleDispatchDesc desc{};
        desc.srcRect = srcR;
        desc.dstRect = dstR;
        desc.srcArrayIndex = (inDesc.ArraySize > 1) ? eye : 0;
        desc.dstArrayIndex = (inDesc.ArraySize > 1) ? eye : 0;
        desc.projCenterX = projX;
        desc.projCenterY = projY;
        desc.radius = g_cfg.upscaling.radius;
        desc.sharpness = g_cfg.upscaling.sharpness;
        desc.maskEnabled = false;
        desc.maxOutputPixels = g_cfg.upscaling.maxOutputPixels;

        if (g_upscaler.Upscale(ctx.context.Get(), inTex.Get(), outTex, desc)) {
            outColor[eye] = (eye == 1 && inRight == nullptr) ? nullptr : ctx.outputChains[eye].chain;
            outViewport[eye].Pos.x = static_cast<int>(dstR.x);
            outViewport[eye].Pos.y = static_cast<int>(dstR.y);
            outViewport[eye].Size.w = static_cast<int>(dstR.width);
            outViewport[eye].Size.h = static_cast<int>(dstR.height);
            anySuccess = true;
        } else {
            g_upscaleStatus = -3;
            outColor[eye] = (eye == 1 && inRight == nullptr) ? nullptr : curIn;
            outViewport[eye] = inViewport[eye];
        }
    }

    if (anySuccess) {
        g_upscaleStatus = 1;
        g_ovrCommitTextureSwapChain(session, ctx.outputChains[0].chain);
        if (!singleTexture && ctx.outputChains[1].chain && ctx.outputChains[1].chain != ctx.outputChains[0].chain) {
            g_ovrCommitTextureSwapChain(session, ctx.outputChains[1].chain);
        }
    } else {
        outColor[0] = inLeft;
        outColor[1] = inRight;
        outViewport[0] = inViewport[0];
        outViewport[1] = inViewport[1];
    }
}

ovrResult __cdecl Hooked_ovrInitialize(const ovrInitParams* params) {
    if (params) {
        g_oculusVersion = params->RequestedMinorVersion;
        LogMessage(LogLevel::Info, "Oculus Hook: ovr_Initialize intercepted with minor version " + std::to_string(g_oculusVersion));
    }
    return g_origInitialize ? g_origInitialize(params) : 0;
}

void __cdecl Hooked_ovrDestroy(ovrSession session) {
    {
        std::lock_guard<std::mutex> lock(g_oculusStateMutex);
        if (g_oculusCtx && g_oculusCtx->session == session) {
            LogMessage(LogLevel::Info, "Oculus Hook: ovr_Destroy intercepted; cleaning up session swapchains and upscaler state.");
            CleanupOculusSessionStateLocked(session, false, "ovr_Destroy");
        } else {
            g_waitToBeginCalled.store(false, std::memory_order_relaxed);
            g_waitDiagLogged.store(false, std::memory_order_relaxed);
            g_submitDiagLogged.store(false, std::memory_order_relaxed);
            g_hzTracker.Reset();
            g_limiter.ResetPhase();
        }
    }
    if (g_origDestroy) {
        g_origDestroy(session);
    }
}

void __cdecl Hooked_ovrShutdown() {
    {
        std::lock_guard<std::mutex> lock(g_oculusStateMutex);
        if (g_oculusCtx) {
            LogMessage(LogLevel::Info, "Oculus Hook: ovr_Shutdown intercepted; releasing remaining session resources.");
        } else {
            LogMessage(LogLevel::Info, "Oculus Hook: ovr_Shutdown intercepted.");
        }
        CleanupOculusSessionStateLocked(nullptr, true, "ovr_Shutdown");
    }
    if (g_origShutdown) {
        g_origShutdown();
    }
}

void __cdecl Hooked_ovrDestroyTextureSwapChain(ovrSession session, ovrTextureSwapChain chain) {
    if (chain) {
        std::lock_guard<std::mutex> lock(g_oculusStateMutex);
        g_upscaler.ClearCache();
        if (g_oculusCtx && g_oculusCtx->session == session) {
            for (int eye = 0; eye < ovrEye_Count; ++eye) {
                if (g_oculusCtx->lastInputChains[eye] == chain) {
                    g_oculusCtx->lastInputChains[eye] = nullptr;
                    g_oculusCtx->lastInputWidth[eye] = 0;
                    g_oculusCtx->lastInputHeight[eye] = 0;
                    g_oculusCtx->lastInputFormat[eye] = 0;
                }
            }
        }
    }
    if (g_origDestroyTextureSwapChain) {
        g_origDestroyTextureSwapChain(session, chain);
    } else if (g_ovrDestroyTextureSwapChain) {
        g_ovrDestroyTextureSwapChain(session, chain);
    }
}

void SampleOculusRefreshHz(ovrSession session,
                           long long frameIndex,
                           double& outDtMs,
                           double& outSampledHz,
                           bool& outFromProp) {
    outDtMs = 0.0;
    outSampledHz = 0.0;
    outFromProp = false;

    if (g_ovrGetPredictedDisplayTime) {
        const double t0 = g_ovrGetPredictedDisplayTime(session, frameIndex);
        const double t1 = g_ovrGetPredictedDisplayTime(session, frameIndex + 1);
        const double dt = t1 - t0;
        if (dt > 0.004 && dt < 0.025) {
            outDtMs = dt * 1000.0;
            outSampledHz = std::round(1.0 / dt);
            g_hzTracker.PushHz(outSampledHz);
            return;
        }
    }

    if (g_ovrGetFloat && session) {
        const float propHz = g_ovrGetFloat(session, "DisplayRefreshRate", 0.0f);
        if (propHz >= 59.0f && propHz <= 245.0f) {
            outSampledHz = static_cast<double>(propHz);
            outDtMs = 1000.0 / outSampledHz;
            g_hzTracker.PushHz(outSampledHz);
            outFromProp = true;
        }
    }
}

ovrResult __cdecl Hooked_ovrWaitToBeginFrame(ovrSession session, long long frameIndex) {
    if (!g_origWaitToBeginFrame) return 0;

    if (IsOpenXrLayerSessionActive() || g_openVrHandlingFrames.load(std::memory_order_relaxed)) {
        return g_origWaitToBeginFrame(session, frameIndex);
    }

    g_waitToBeginCalled.store(true, std::memory_order_relaxed);
    EnsureInit();
    g_shm.SyncConfig(g_cfg);
    if (!IsLukeRossRealVrActive()) {
        VrsFoveatedD3D11::Instance().EndFrame();
    }

    double sampledDtMs = 0.0;
    double sampledHz = 0.0;
    bool sampledFromProp = false;
    SampleOculusRefreshHz(session, frameIndex, sampledDtMs, sampledHz, sampledFromProp);

    double hz = 0.0;
    double targetFps = 0.0;
    auto preparePacing = [&]() {
        hz = (g_cfg.pacing.hzOverride > 0.0) ? g_cfg.pacing.hzOverride : g_hzTracker.GetEffectiveHz().value_or(90.0);
        if (g_cfg.pacing.enabled) {
            LimitInputs lim{};
            lim.hz = hz;
            lim.offsetFps = g_cfg.pacing.offsetFps;
            lim.frameGenDivisor = g_cfg.pacing.frameGenDivisor;
            lim.afrMultiplier = g_cfg.pacing.afrMultiplier;
            targetFps = ComputeTargetFps(lim);
            g_limiter.SetTargetFps(targetFps);
            g_limiter.WaitBeforeRuntime();
        } else {
            g_limiter.ResetPhase();
        }
    };
    auto finishTelemetry = [&]() {
        const int32_t vrsStatus = IsLukeRossRealVrActive() ? 0 : VrsFoveatedD3D11::Instance().GetVrsStatus();
        g_shm.UpdateSessionTelemetry(L"LibOVR", hz, targetFps,
                                     hz, 0u, vrsStatus, 0,
                                     g_lastInW, g_lastInH, g_lastOutW, g_lastOutH,
                                     g_lastFormat, g_upscaleStatus, g_lastHResult);
    };

    preparePacing();

    if (!g_waitDiagLogged.exchange(true, std::memory_order_relaxed)) {
        char buf[320]{};
        if (sampledHz > 0.0) {
            std::snprintf(buf, sizeof(buf),
                          "Oculus [Pacing] WaitToBeginFrame active (dtMs=%.2f, sampledHz=%.1f%s, resolvedHz=%.1f, targetFps=%.2f).",
                          sampledDtMs, sampledHz, sampledFromProp ? " [prop]" : "", hz, targetFps);
        } else {
            std::snprintf(buf, sizeof(buf),
                          "Oculus [Pacing] WaitToBeginFrame active (dtMs=0.00 (VD LibOVR static timestamp), sampledHz=0.0, resolvedHz=%.1f, targetFps=%.2f).",
                          hz, targetFps);
        }
        LogMessage(LogLevel::Info, buf);
    }

    ovrResult res = g_origWaitToBeginFrame(session, frameIndex);
    finishTelemetry();
    return res;
}

ovrSizei __cdecl Hooked_ovrGetFovTextureSize(ovrSession session, ovrEyeType eye, ovrFovPort fov, float pixelsPerDisplayPixel) {
    return g_origGetFovTextureSize ? g_origGetFovTextureSize(session, eye, fov, pixelsPerDisplayPixel) : ovrSizei{ 0, 0 };
}

ovrResult SubmitFrameInternal(const char* entryName,
                              ovrSubmitFrameFn origFn,
                              ovrSession session,
                              long long frameIndex,
                              const ovrViewScaleDesc* viewScaleDesc,
                              ovrLayerHeader const* const* layerPtrList,
                              unsigned int layerCount) {
    if (!origFn) return 0;

    if (IsOpenXrLayerHandlingD3D11() || g_openVrHandlingFrames.load(std::memory_order_relaxed)) {
        return origFn(session, frameIndex, viewScaleDesc, layerPtrList, layerCount);
    }

    thread_local bool inOculusSubmit = false;
    if (inOculusSubmit) {
        return origFn(session, frameIndex, viewScaleDesc, layerPtrList, layerCount);
    }
    inOculusSubmit = true;

    EnsureInit();
    g_shm.SyncConfig(g_cfg);

    const bool realVrActive = IsLukeRossRealVrActive();
    if (!g_waitToBeginCalled.load(std::memory_order_relaxed)) {
        if (!IsOpenXrLayerSessionActive() && !realVrActive) {
            VrsFoveatedD3D11::Instance().EndFrame();
        }
        double dummyDtMs = 0.0;
        double dummyHz = 0.0;
        bool dummyProp = false;
        SampleOculusRefreshHz(session, frameIndex, dummyDtMs, dummyHz, dummyProp);
    }

    if (!g_submitDiagLogged.exchange(true, std::memory_order_relaxed)) {
        int layerType = -1;
        bool isLegacy = false;
        int hasRightTex = 0;
        int sameTex = 0;
        int fmt = 0;
        ovrRecti vp0{};
        ovrRecti vp1{};

        if (layerPtrList && layerCount > 0) {
            for (unsigned int i = 0; i < layerCount; ++i) {
                const auto* hdr = layerPtrList[i];
                if (!hdr) continue;
                if (layerType == -1) {
                    layerType = static_cast<int>(hdr->Type);
                }
                if (hdr->Type == ovrLayerType_EyeFov || hdr->Type == ovrLayerType_EyeFovDepth) {
                    layerType = static_cast<int>(hdr->Type);
                    isLegacy = IsLegacyOculusLayer(hdr);
                    ovrTextureSwapChain c0 = nullptr;
                    ovrTextureSwapChain c1 = nullptr;
                    if (isLegacy) {
                        const auto* el = reinterpret_cast<const ovrOldLayerEyeFov*>(hdr);
                        c0 = el->ColorTexture[0];
                        c1 = el->ColorTexture[1];
                        vp0 = el->Viewport[0];
                        vp1 = el->Viewport[1];
                    } else {
                        const auto* el = reinterpret_cast<const ovrLayerEyeFov*>(hdr);
                        c0 = el->ColorTexture[0];
                        c1 = el->ColorTexture[1];
                        vp0 = el->Viewport[0];
                        vp1 = el->Viewport[1];
                    }
                    hasRightTex = (c1 != nullptr) ? 1 : 0;
                    sameTex = (c0 != nullptr && c1 == c0) ? 1 : 0;
                    if (c0 && g_ovrGetTextureSwapChainDesc) {
                        ovrTextureSwapChainDesc d{};
                        if (g_ovrGetTextureSwapChainDesc(session, c0, &d) >= 0) {
                            fmt = static_cast<int>(d.Format);
                        }
                    }
                    break;
                }
            }
        }

        const double diagHz = (g_cfg.pacing.hzOverride > 0.0)
            ? g_cfg.pacing.hzOverride
            : g_hzTracker.GetEffectiveHz().value_or(90.0);
        char diagBuf[384]{};
        std::snprintf(diagBuf, sizeof(diagBuf),
                      "Oculus [%s] First frame: waitToBegin=%d layers=%u layerType=%d legacy=%d hasRightTex=%d sameTex=%d fmt=%d vp0=[%d,%d,%d,%d] vp1=[%d,%d,%d,%d] hz=%.1f scale=%.2f",
                      entryName ? entryName : "Submit",
                      g_waitToBeginCalled.load(std::memory_order_relaxed) ? 1 : 0,
                      layerCount,
                      layerType,
                      isLegacy ? 1 : 0,
                      hasRightTex,
                      sameTex,
                      fmt,
                      vp0.Pos.x, vp0.Pos.y, vp0.Size.w, vp0.Size.h,
                      vp1.Pos.x, vp1.Pos.y, vp1.Size.w, vp1.Size.h,
                      diagHz,
                      g_cfg.upscaling.scale);
        LogMessage(LogLevel::Info, diagBuf);
    }

    const bool fallbackPacingActive = (!IsOpenXrLayerSessionActive() && !g_waitToBeginCalled.load(std::memory_order_relaxed));
    const double fallbackHz = (g_cfg.pacing.hzOverride > 0.0) ? g_cfg.pacing.hzOverride : g_hzTracker.GetEffectiveHz().value_or(90.0);
    double fallbackTargetFps = 0.0;
    if (fallbackPacingActive) {
        if (g_cfg.pacing.enabled) {
            LimitInputs lim{};
            lim.hz = fallbackHz;
            lim.offsetFps = g_cfg.pacing.offsetFps;
            lim.frameGenDivisor = g_cfg.pacing.frameGenDivisor;
            lim.afrMultiplier = g_cfg.pacing.afrMultiplier;
            fallbackTargetFps = ComputeTargetFps(lim);
            g_limiter.SetTargetFps(fallbackTargetFps);
            g_limiter.WaitBeforeRuntime();
        } else {
            g_limiter.ResetPhase();
        }
    }

    auto publishFallbackTelemetry = [&]() {
        const int32_t vrsStatus = realVrActive ? 0 : VrsFoveatedD3D11::Instance().GetVrsStatus();
        g_shm.UpdateSessionTelemetry(L"LibOVR (VDXR)", fallbackHz, fallbackTargetFps,
                                     fallbackHz, 0u, vrsStatus, 0,
                                     g_lastInW, g_lastInH, g_lastOutW, g_lastOutH,
                                     g_lastFormat, g_upscaleStatus, g_lastHResult);
    };

    const bool doUpscale = g_cfg.upscaling.enabled && (g_cfg.upscaling.scale > 1.0f);
    const bool doVrs = g_cfg.ffr.enabled && !IsOpenXrLayerSessionActive() && !realVrActive;
    if (!layerPtrList || layerCount == 0 || (!doUpscale && !doVrs)) {
        ovrResult res = origFn(session, frameIndex, viewScaleDesc, layerPtrList, layerCount);
        if (fallbackPacingActive) {
            publishFallbackTelemetry();
        }
        inOculusSubmit = false;
        return res;
    }

    std::vector<const ovrLayerHeader*> modifiedLayers(layerPtrList, layerPtrList + layerCount);

    ovrLayerEyeFov eyeFovCopy{};
    ovrLayerEyeFovDepth depthLayerCopy{};

    ovrOldLayerEyeFov oldEyeFovCopy{};
    ovrOldLayerEyeFovDepth oldDepthCopy{};

    {
        std::lock_guard<std::mutex> lock(g_oculusStateMutex);
        for (unsigned int i = 0; i < layerCount; ++i) {
            const auto* header = layerPtrList[i];
            if (!header) continue;

            const bool isLegacy = IsLegacyOculusLayer(header);

            if (header->Type == ovrLayerType_EyeFov) {
                if (isLegacy) {
                    const auto* eyeLayer = reinterpret_cast<const ovrOldLayerEyeFov*>(header);
                    oldEyeFovCopy = *eyeLayer;

                    ProcessAndUpscaleLayer(
                        session,
                        eyeLayer->ColorTexture[0],
                        eyeLayer->ColorTexture[1],
                        eyeLayer->Viewport,
                        eyeLayer->Fov,
                        oldEyeFovCopy.ColorTexture,
                        oldEyeFovCopy.Viewport
                    );

                    modifiedLayers[i] = reinterpret_cast<const ovrLayerHeader*>(&oldEyeFovCopy.Header);
                } else {
                    const auto* eyeLayer = reinterpret_cast<const ovrLayerEyeFov*>(header);
                    eyeFovCopy = *eyeLayer;

                    ProcessAndUpscaleLayer(
                        session,
                        eyeLayer->ColorTexture[0],
                        eyeLayer->ColorTexture[1],
                        eyeLayer->Viewport,
                        eyeLayer->Fov,
                        eyeFovCopy.ColorTexture,
                        eyeFovCopy.Viewport
                    );

                    modifiedLayers[i] = &eyeFovCopy.Header;
                }
                break;
            } else if (header->Type == ovrLayerType_EyeFovDepth) {
                if (isLegacy) {
                    const auto* depthLayer = reinterpret_cast<const ovrOldLayerEyeFovDepth*>(header);
                    oldDepthCopy = *depthLayer;

                    ProcessAndUpscaleLayer(
                        session,
                        depthLayer->ColorTexture[0],
                        depthLayer->ColorTexture[1],
                        depthLayer->Viewport,
                        depthLayer->Fov,
                        oldDepthCopy.ColorTexture,
                        oldDepthCopy.Viewport
                    );

                    modifiedLayers[i] = reinterpret_cast<const ovrLayerHeader*>(&oldDepthCopy.Header);
                } else {
                    const auto* depthLayer = reinterpret_cast<const ovrLayerEyeFovDepth*>(header);
                    depthLayerCopy = *depthLayer;

                    ProcessAndUpscaleLayer(
                        session,
                        depthLayer->ColorTexture[0],
                        depthLayer->ColorTexture[1],
                        depthLayer->Viewport,
                        depthLayer->Fov,
                        depthLayerCopy.ColorTexture,
                        depthLayerCopy.Viewport
                    );

                    modifiedLayers[i] = &depthLayerCopy.Header;
                }
                break;
            }
        }
    }

    g_shm.UpdateResolutionAndStatus(g_lastInW, g_lastInH, g_lastOutW, g_lastOutH, g_lastFormat, g_upscaleStatus, g_lastHResult);

    ovrResult res = origFn(session, frameIndex, viewScaleDesc, modifiedLayers.data(), layerCount);
    if (fallbackPacingActive) {
        publishFallbackTelemetry();
    }
    inOculusSubmit = false;
    return res;
}

ovrResult __cdecl Hooked_ovrSubmitFrame(ovrSession session,
                                       long long frameIndex,
                                       const ovrViewScaleDesc* viewScaleDesc,
                                       ovrLayerHeader const* const* layerPtrList,
                                       unsigned int layerCount) {
    return SubmitFrameInternal("SubmitFrame", g_origSubmit, session, frameIndex, viewScaleDesc, layerPtrList, layerCount);
}

ovrResult __cdecl Hooked_ovrSubmitFrame2(ovrSession session,
                                        long long frameIndex,
                                        const ovrViewScaleDesc* viewScaleDesc,
                                        ovrLayerHeader const* const* layerPtrList,
                                        unsigned int layerCount) {
    return SubmitFrameInternal("SubmitFrame2", g_origSubmit2 ? g_origSubmit2 : g_origSubmit, session, frameIndex, viewScaleDesc, layerPtrList, layerCount);
}

ovrResult __cdecl Hooked_ovrEndFrame(ovrSession session,
                                     long long frameIndex,
                                     const ovrViewScaleDesc* viewScaleDesc,
                                     ovrLayerHeader const* const* layerPtrList,
                                     unsigned int layerCount) {
    return SubmitFrameInternal("EndFrame",
                               g_origEndFrame ? g_origEndFrame : (g_origSubmit ? g_origSubmit : g_origSubmit2),
                               session, frameIndex, viewScaleDesc, layerPtrList, layerCount);
}

} // namespace

bool InstallOculusHooks() {
    HMODULE mod = nullptr;
    const wchar_t* matchedDllName = nullptr;
    const wchar_t* dllNames[] = {
#ifdef _WIN64
        L"LibOVRRT64_1.dll",
        L"VirtualDesktop.LibOVRRT64_1.dll",
        L"LibPVRRT64_1_X.dll"
#else
        L"LibOVRRT32_1.dll",
        L"VirtualDesktop.LibOVRRT32_1.dll",
        L"LibPVRRT32_1_X.dll"
#endif
    };

    for (const auto* name : dllNames) {
        mod = GetModuleHandleW(name);
        if (mod) {
            matchedDllName = name;
            break;
        }
    }

    if (!mod) {
        return false;
    }

    static std::mutex s_installMutex;
    std::lock_guard<std::mutex> lock(s_installMutex);

    static bool s_installed = false;
    static bool s_installSucceeded = false;
    if (s_installed) {
        return s_installSucceeded;
    }

    // Pin the LibOVR module for process lifetime so FreeLibrary between ovr_Shutdown/ovr_Initialize
    // cycles never unmaps MinHook trampolines or hook target addresses.
    HMODULE hPinnedOvr = nullptr;
    if (matchedDllName) {
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN, matchedDllName, &hPinnedOvr);
    }

    EnsureInit();

    g_ovrCreateTextureSwapChainDX = reinterpret_cast<ovrCreateTextureSwapChainDXFn>(GetProcAddress(mod, "ovr_CreateTextureSwapChainDX"));
    g_ovrGetTextureSwapChainLength = reinterpret_cast<ovrGetTextureSwapChainLengthFn>(GetProcAddress(mod, "ovr_GetTextureSwapChainLength"));
    g_ovrGetTextureSwapChainBufferDX = reinterpret_cast<ovrGetTextureSwapChainBufferDXFn>(GetProcAddress(mod, "ovr_GetTextureSwapChainBufferDX"));
    g_ovrGetTextureSwapChainDesc = reinterpret_cast<ovrGetTextureSwapChainDescFn>(GetProcAddress(mod, "ovr_GetTextureSwapChainDesc"));
    g_ovrGetTextureSwapChainCurrentIndex = reinterpret_cast<ovrGetTextureSwapChainCurrentIndexFn>(GetProcAddress(mod, "ovr_GetTextureSwapChainCurrentIndex"));
    g_ovrCommitTextureSwapChain = reinterpret_cast<ovrCommitTextureSwapChainFn>(GetProcAddress(mod, "ovr_CommitTextureSwapChain"));
    g_ovrDestroyTextureSwapChain = reinterpret_cast<ovrDestroyTextureSwapChainFn>(GetProcAddress(mod, "ovr_DestroyTextureSwapChain"));
    g_ovrGetPredictedDisplayTime = reinterpret_cast<ovrGetPredictedDisplayTimeFn>(GetProcAddress(mod, "ovr_GetPredictedDisplayTime"));
    g_ovrGetFloat = reinterpret_cast<ovrGetFloatFn>(GetProcAddress(mod, "ovr_GetFloat"));

    auto initFn = reinterpret_cast<ovrInitializeFn>(GetProcAddress(mod, "ovr_Initialize"));
    auto destroyFn = reinterpret_cast<ovrDestroyFn>(GetProcAddress(mod, "ovr_Destroy"));
    auto shutdownFn = reinterpret_cast<ovrShutdownFn>(GetProcAddress(mod, "ovr_Shutdown"));
    auto submit = reinterpret_cast<ovrSubmitFrameFn>(GetProcAddress(mod, "ovr_SubmitFrame"));
    auto submit2 = reinterpret_cast<ovrSubmitFrameFn>(GetProcAddress(mod, "ovr_SubmitFrame2"));
    auto endFrame = reinterpret_cast<ovrSubmitFrameFn>(GetProcAddress(mod, "ovr_EndFrame"));
    auto waitBegin = reinterpret_cast<ovrWaitToBeginFrameFn>(GetProcAddress(mod, "ovr_WaitToBeginFrame"));
    auto getSize = reinterpret_cast<ovrGetFovTextureSizeFn>(GetProcAddress(mod, "ovr_GetFovTextureSize"));
    auto getStencil = reinterpret_cast<ovrGetFovStencilFn>(GetProcAddress(mod, "ovr_GetFovStencil"));

    if (!hPinnedOvr) {
        const void* pinAddr = submit ? reinterpret_cast<const void*>(submit)
                                     : (submit2 ? reinterpret_cast<const void*>(submit2)
                                                : reinterpret_cast<const void*>(endFrame));
        if (pinAddr) {
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                               reinterpret_cast<LPCWSTR>(pinAddr), &hPinnedOvr);
        }
    }

    const MH_STATUS stInit = MH_Initialize();
    if (stInit != MH_OK && stInit != MH_ERROR_ALREADY_INITIALIZED) {
        LogMessage(LogLevel::Error, std::string("Oculus Hook: MH_Initialize failed: ") + MH_StatusToString(stInit));
        return false;
    }

    auto enableHook = [](void* target, void* detour, void** orig) -> bool {
        if (!target) return false;
        const MH_STATUS stCreate = MH_CreateHook(target, detour, orig);
        if (stCreate != MH_OK && stCreate != MH_ERROR_ALREADY_CREATED) {
            return false;
        }
        const MH_STATUS stEnable = MH_EnableHook(target);
        return (stEnable == MH_OK || stEnable == MH_ERROR_ENABLED);
    };

    (void)enableHook(reinterpret_cast<void*>(initFn), reinterpret_cast<void*>(&Hooked_ovrInitialize), reinterpret_cast<void**>(&g_origInitialize));
    (void)enableHook(reinterpret_cast<void*>(destroyFn), reinterpret_cast<void*>(&Hooked_ovrDestroy), reinterpret_cast<void**>(&g_origDestroy));
    (void)enableHook(reinterpret_cast<void*>(shutdownFn), reinterpret_cast<void*>(&Hooked_ovrShutdown), reinterpret_cast<void**>(&g_origShutdown));
    (void)enableHook(reinterpret_cast<void*>(g_ovrDestroyTextureSwapChain), reinterpret_cast<void*>(&Hooked_ovrDestroyTextureSwapChain), reinterpret_cast<void**>(&g_origDestroyTextureSwapChain));
    const bool okSubmit = enableHook(reinterpret_cast<void*>(submit), reinterpret_cast<void*>(&Hooked_ovrSubmitFrame), reinterpret_cast<void**>(&g_origSubmit));
    const bool okSubmit2 = (submit2 && submit2 != submit)
        ? enableHook(reinterpret_cast<void*>(submit2), reinterpret_cast<void*>(&Hooked_ovrSubmitFrame2), reinterpret_cast<void**>(&g_origSubmit2))
        : false;
    const bool okEndFrame = (endFrame && endFrame != submit && endFrame != submit2)
        ? enableHook(reinterpret_cast<void*>(endFrame), reinterpret_cast<void*>(&Hooked_ovrEndFrame), reinterpret_cast<void**>(&g_origEndFrame))
        : false;
    (void)enableHook(reinterpret_cast<void*>(waitBegin), reinterpret_cast<void*>(&Hooked_ovrWaitToBeginFrame), reinterpret_cast<void**>(&g_origWaitToBeginFrame));
    (void)enableHook(reinterpret_cast<void*>(getSize), reinterpret_cast<void*>(&Hooked_ovrGetFovTextureSize), reinterpret_cast<void**>(&g_origGetFovTextureSize));
    // Hook ovr_GetFovStencil passively
    (void)enableHook(reinterpret_cast<void*>(getStencil), reinterpret_cast<void*>(&Hooked_ovrGetFovStencil), reinterpret_cast<void**>(&g_origGetFovStencil));

    s_installSucceeded = (okSubmit || okSubmit2 || okEndFrame);
    if (s_installSucceeded) {
        s_installed = true;
        LogMessage(LogLevel::Info, "Oculus LibOVR hooks installed with full D3D11 NIS support (SubmitFrame, SubmitFrame2, EndFrame, Destroy, Shutdown, GetFovStencil).");
    } else {
        LogMessage(LogLevel::Warn, "Oculus LibOVR hooks could not hook SubmitFrame/SubmitFrame2/EndFrame yet.");
    }
    return s_installSucceeded;
}

} // namespace vrpacing

#endif
