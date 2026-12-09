#ifdef _WIN32

#include "openxr/vulkan_layer.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>

#include "common/frame_limiter_win.h"
#include "common/logging_win.h"
#include "common/pacing_stats.h"
#include "common/shared_memory_win.h"
#include "vrpacing/config.h"
#include "vrpacing/frame_limiter_math.h"

#if defined(_MSC_VER)
#define VKAPI_ATTR
#define VKAPI_CALL __stdcall
#define VKAPI_PTR __stdcall
#else
#define VKAPI_ATTR
#define VKAPI_CALL
#define VKAPI_PTR
#endif

namespace {

using VkResult = int32_t;
constexpr VkResult kVkSuccess = 0;
constexpr VkResult kVkErrorInitializationFailed = -3;

using VkFlags = uint32_t;
using VkBool32 = uint32_t;

struct VkInstance_T;
struct VkPhysicalDevice_T;
struct VkDevice_T;
struct VkQueue_T;

using VkInstance = VkInstance_T*;
using VkPhysicalDevice = VkPhysicalDevice_T*;
using VkDevice = VkDevice_T*;
using VkQueue = VkQueue_T*;

using PFN_vkVoidFunction = void(VKAPI_PTR*)(void);
using PFN_vkGetInstanceProcAddr = PFN_vkVoidFunction(VKAPI_PTR*)(VkInstance, const char*);
using PFN_vkGetDeviceProcAddr = PFN_vkVoidFunction(VKAPI_PTR*)(VkDevice, const char*);
using PFN_GetPhysicalDeviceProcAddr = PFN_vkVoidFunction(VKAPI_PTR*)(VkInstance, const char*);

enum VkNegotiateLayerStructType : int32_t {
    LAYER_NEGOTIATE_UNINITIALIZED = 0,
    LAYER_NEGOTIATE_INTERFACE_STRUCT = 1,
};

struct VkNegotiateLayerInterface {
    VkNegotiateLayerStructType sType;
    void* pNext;
    uint32_t loaderLayerInterfaceVersion;
    PFN_vkGetInstanceProcAddr pfnGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr pfnGetDeviceProcAddr;
    PFN_GetPhysicalDeviceProcAddr pfnGetPhysicalDeviceProcAddr;
};

enum VkLayerFunction : int32_t {
    VK_LAYER_LINK_INFO = 0,
    VK_LOADER_DATA_CALLBACK = 1,
};

constexpr int32_t kVkStructureTypeLoaderInstanceCreateInfo = 47;
constexpr int32_t kVkStructureTypeLoaderDeviceCreateInfo = 48;

struct VkLayerInstanceLink {
    VkLayerInstanceLink* pNext;
    PFN_vkGetInstanceProcAddr pfnNextGetInstanceProcAddr;
    PFN_GetPhysicalDeviceProcAddr pfnNextGetPhysicalDeviceProcAddr;
};

struct VkLayerInstanceCreateInfo {
    int32_t sType;
    const void* pNext;
    VkLayerFunction function;
    union {
        VkLayerInstanceLink* pLayerInfo;
        void* pfnSetInstanceLoaderData;
    } u;
};

struct VkLayerDeviceLink {
    VkLayerDeviceLink* pNext;
    PFN_vkGetInstanceProcAddr pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr pfnNextGetDeviceProcAddr;
};

struct VkLayerDeviceCreateInfo {
    int32_t sType;
    const void* pNext;
    VkLayerFunction function;
    union {
        VkLayerDeviceLink* pLayerInfo;
        void* pfnSetDeviceLoaderData;
    } u;
};

struct VkBaseInStructure {
    int32_t sType;
    const void* pNext;
};

struct VkInstanceCreateInfo {
    int32_t sType;
    const void* pNext;
    VkFlags flags;
    const void* pApplicationInfo;
    uint32_t enabledLayerCount;
    const char* const* ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char* const* ppEnabledExtensionNames;
};

struct VkDeviceCreateInfo {
    int32_t sType;
    const void* pNext;
    VkFlags flags;
    uint32_t queueCreateInfoCount;
    const void* pQueueCreateInfos;
    uint32_t enabledLayerCount;
    const char* const* ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char* const* ppEnabledExtensionNames;
    const void* pEnabledFeatures;
};

struct VkPresentInfoKHR {
    int32_t sType;
    const void* pNext;
    uint32_t waitSemaphoreCount;
    const void* pWaitSemaphores;
    uint32_t swapchainCount;
    const void* pSwapchains;
    const uint32_t* pImageIndices;
    VkResult* pResults;
};

using PFN_vkCreateInstance = VkResult(VKAPI_PTR*)(const VkInstanceCreateInfo*, const void*, VkInstance*);
using PFN_vkDestroyInstance = void(VKAPI_PTR*)(VkInstance, const void*);
using PFN_vkCreateDevice = VkResult(VKAPI_PTR*)(VkPhysicalDevice, const VkDeviceCreateInfo*, const void*, VkDevice*);
using PFN_vkDestroyDevice = void(VKAPI_PTR*)(VkDevice, const void*);
using PFN_vkQueuePresentKHR = VkResult(VKAPI_PTR*)(VkQueue, const VkPresentInfoKHR*);

struct InstanceDispatch {
    VkInstance instance = nullptr;
    PFN_vkGetInstanceProcAddr nextGetInstanceProcAddr = nullptr;
    PFN_vkDestroyInstance nextDestroyInstance = nullptr;
};

struct DeviceDispatch {
    PFN_vkGetDeviceProcAddr nextGetDeviceProcAddr = nullptr;
    PFN_vkDestroyDevice nextDestroyDevice = nullptr;
    PFN_vkQueuePresentKHR nextQueuePresentKHR = nullptr;
};

std::mutex g_vkDispatchMutex;
std::unordered_map<void*, InstanceDispatch> g_vkInstances;
std::unordered_map<void*, DeviceDispatch> g_vkDevices;

std::mutex g_vkPacingMutex;
vrpacing::RuntimeConfig g_vkCfg;
vrpacing::FrameLimiterWin g_vkLimiter;
vrpacing::SharedMemoryClient g_vkShm;
vrpacing::FrameIntervalStats g_vkPresentStats;
bool g_vkLimiterInitialized = false;
int64_t g_vkQpcFreq = 0;
int64_t g_vkLastPresentQpc = 0;
uint32_t g_vkWarmupFrames = 0;

void* DispatchKey(const void* dispatchableHandle) {
    return dispatchableHandle ? *reinterpret_cast<void* const*>(dispatchableHandle) : nullptr;
}

template <typename ChainStruct>
ChainStruct* FindLayerLinkInfo(const void* pNext, int32_t expectedType) {
    const auto* cur = reinterpret_cast<const VkBaseInStructure*>(pNext);
    while (cur) {
        if (cur->sType == expectedType) {
            auto* candidate = const_cast<ChainStruct*>(reinterpret_cast<const ChainStruct*>(cur));
            if (candidate->function == VK_LAYER_LINK_INFO && candidate->u.pLayerInfo) {
                return candidate;
            }
        }
        cur = reinterpret_cast<const VkBaseInStructure*>(cur->pNext);
    }
    return nullptr;
}

void FlushVulkanPacingStatsLocked(const char* reason) {
    const auto s = g_vkPresentStats.ComputeSummary();
    if (s.frames > 0) {
        char buf[320]{};
        std::snprintf(buf, sizeof(buf),
                      "Vulkan Pacing Diagnostics (%s): Frames=%llu | Avg=%.2f ms (%.1f FPS) | p99=%.1f ms | 1%% Low=%.1f FPS | OnBudget=%.1f%% | LimiterUnderCap=%llu | PresentUnderCap=%llu | Hitches(>100ms)=%llu | Stalls>500ms=%llu | MaxTimerWakeOvershootUs=%.1f",
                      reason,
                      static_cast<unsigned long long>(s.frames),
                      s.avgMs, s.avgFps, s.p99Ms, s.onePercentLowFps, s.onBudgetPct,
                      static_cast<unsigned long long>(g_vkLimiter.GetLimiterUnderCapCount()),
                      static_cast<unsigned long long>(s.underCap),
                      static_cast<unsigned long long>(s.hitchesOver100Ms),
                      static_cast<unsigned long long>(s.stallsOver500Ms),
                      g_vkLimiter.GetMaxTimerWakeOvershootUs());
        vrpacing::LogMessage(vrpacing::LogLevel::Info, buf);
    }
    g_vkPresentStats.Reset();
    g_vkLimiter.ResetDiagnostics();
    g_vkLimiter.ResetPhase();
    g_vkLastPresentQpc = 0;
    g_vkWarmupFrames = 0;
}

VKAPI_ATTR VkResult VKAPI_CALL Layer_vkCreateInstance(
    const VkInstanceCreateInfo* pCreateInfo,
    const void* pAllocator,
    VkInstance* pInstance) {
    if (!pCreateInfo || !pInstance) {
        return kVkErrorInitializationFailed;
    }

    auto* chainInfo = FindLayerLinkInfo<VkLayerInstanceCreateInfo>(
        pCreateInfo->pNext, kVkStructureTypeLoaderInstanceCreateInfo);
    if (!chainInfo || !chainInfo->u.pLayerInfo || !chainInfo->u.pLayerInfo->pfnNextGetInstanceProcAddr) {
        return kVkErrorInitializationFailed;
    }

    const PFN_vkGetInstanceProcAddr nextGIPA = chainInfo->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    chainInfo->u.pLayerInfo = chainInfo->u.pLayerInfo->pNext;

    auto nextCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(nextGIPA(nullptr, "vkCreateInstance"));
    if (!nextCreateInstance) {
        return kVkErrorInitializationFailed;
    }

    const VkResult res = nextCreateInstance(pCreateInfo, pAllocator, pInstance);
    if (res == kVkSuccess && *pInstance) {
        InstanceDispatch disp{};
        disp.instance = *pInstance;
        disp.nextGetInstanceProcAddr = nextGIPA;
        disp.nextDestroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(nextGIPA(*pInstance, "vkDestroyInstance"));

        std::lock_guard<std::mutex> lock(g_vkDispatchMutex);
        g_vkInstances[DispatchKey(*pInstance)] = disp;
    }
    return res;
}

VKAPI_ATTR void VKAPI_CALL Layer_vkDestroyInstance(VkInstance instance, const void* pAllocator) {
    PFN_vkDestroyInstance nextDestroy = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_vkDispatchMutex);
        auto it = g_vkInstances.find(DispatchKey(instance));
        if (it != g_vkInstances.end()) {
            nextDestroy = it->second.nextDestroyInstance;
            g_vkInstances.erase(it);
        }
    }
    if (nextDestroy) {
        nextDestroy(instance, pAllocator);
    }
}

VKAPI_ATTR VkResult VKAPI_CALL Layer_vkCreateDevice(
    VkPhysicalDevice physicalDevice,
    const VkDeviceCreateInfo* pCreateInfo,
    const void* pAllocator,
    VkDevice* pDevice) {
    if (!pCreateInfo || !pDevice) {
        return kVkErrorInitializationFailed;
    }

    auto* chainInfo = FindLayerLinkInfo<VkLayerDeviceCreateInfo>(
        pCreateInfo->pNext, kVkStructureTypeLoaderDeviceCreateInfo);
    if (!chainInfo || !chainInfo->u.pLayerInfo ||
        !chainInfo->u.pLayerInfo->pfnNextGetInstanceProcAddr ||
        !chainInfo->u.pLayerInfo->pfnNextGetDeviceProcAddr) {
        return kVkErrorInitializationFailed;
    }

    const PFN_vkGetInstanceProcAddr nextGIPA = chainInfo->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    const PFN_vkGetDeviceProcAddr nextGDPA = chainInfo->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    chainInfo->u.pLayerInfo = chainInfo->u.pLayerInfo->pNext;

    auto nextCreateDevice = reinterpret_cast<PFN_vkCreateDevice>(nextGIPA(nullptr, "vkCreateDevice"));
    if (!nextCreateDevice) {
        std::lock_guard<std::mutex> lock(g_vkDispatchMutex);
        for (const auto& kv : g_vkInstances) {
            nextCreateDevice = reinterpret_cast<PFN_vkCreateDevice>(nextGIPA(kv.second.instance, "vkCreateDevice"));
            if (nextCreateDevice) {
                break;
            }
        }
    }
    if (!nextCreateDevice) {
        return kVkErrorInitializationFailed;
    }

    const VkResult res = nextCreateDevice(physicalDevice, pCreateInfo, pAllocator, pDevice);
    if (res == kVkSuccess && *pDevice) {
        DeviceDispatch disp{};
        disp.nextGetDeviceProcAddr = nextGDPA;
        disp.nextDestroyDevice = reinterpret_cast<PFN_vkDestroyDevice>(nextGDPA(*pDevice, "vkDestroyDevice"));
        disp.nextQueuePresentKHR = reinterpret_cast<PFN_vkQueuePresentKHR>(nextGDPA(*pDevice, "vkQueuePresentKHR"));

        std::lock_guard<std::mutex> lock(g_vkDispatchMutex);
        g_vkDevices[DispatchKey(*pDevice)] = disp;
    }
    return res;
}

VKAPI_ATTR void VKAPI_CALL Layer_vkDestroyDevice(VkDevice device, const void* pAllocator) {
    PFN_vkDestroyDevice nextDestroy = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_vkDispatchMutex);
        auto it = g_vkDevices.find(DispatchKey(device));
        if (it != g_vkDevices.end()) {
            nextDestroy = it->second.nextDestroyDevice;
            g_vkDevices.erase(it);
        }
    }

    {
        std::lock_guard<std::mutex> lock(g_vkPacingMutex);
        auto& sync = vrpacing::GetOpenXrVulkanSync();
        if (sync.vulkanPresentActive.exchange(false, std::memory_order_relaxed)) {
            sync.vulkanTornDown.store(true, std::memory_order_relaxed);
            FlushVulkanPacingStatsLocked("DestroyDevice");
        }
    }

    if (nextDestroy) {
        nextDestroy(device, pAllocator);
    }
}

VKAPI_ATTR VkResult VKAPI_CALL Layer_vkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* pPresentInfo) {
    PFN_vkQueuePresentKHR origPresent = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_vkDispatchMutex);
        auto it = g_vkDevices.find(DispatchKey(queue));
        if (it != g_vkDevices.end()) {
            origPresent = it->second.nextQueuePresentKHR;
        }
    }
    if (!origPresent) {
        return kVkErrorInitializationFailed;
    }

    auto& sync = vrpacing::GetOpenXrVulkanSync();
    if (!sync.openXrSessionActive.load(std::memory_order_relaxed) ||
        sync.openXrOwnsDxPipeline.load(std::memory_order_relaxed) ||
        !pPresentInfo || pPresentInfo->swapchainCount == 0) {
        return origPresent(queue, pPresentInfo);
    }

    double hz = 90.0;
    double targetFps = 0.0;
    double rawPanelHz = 90.0;
    uint32_t sswActive = 0;

    {
        std::lock_guard<std::mutex> lock(g_vkPacingMutex);
        if (!g_vkLimiterInitialized) {
            vrpacing::InitLogging();
            g_vkLimiterInitialized = g_vkLimiter.Initialize();
            LARGE_INTEGER f{};
            QueryPerformanceFrequency(&f);
            g_vkQpcFreq = f.QuadPart;
            vrpacing::LogMessage(vrpacing::LogLevel::Info, "Vulkan Layer: Active OpenXR/Vulkan session detected; vkQueuePresentKHR atomic limiter engaged.");
        }

        sync.vulkanTornDown.store(false, std::memory_order_relaxed);
        sync.vulkanPresentActive.store(true, std::memory_order_relaxed);
        g_vkShm.SyncConfig(g_vkCfg);

        const double xrHz = sync.resolvedHz.load(std::memory_order_relaxed);
        const double xrDivisor = sync.resolvedDivisor.load(std::memory_order_relaxed);
        rawPanelHz = sync.rawPanelHz.load(std::memory_order_relaxed);
        sswActive = sync.sswActive.load(std::memory_order_relaxed);
        hz = (g_vkCfg.pacing.hzOverride > 0.0) ? g_vkCfg.pacing.hzOverride : ((xrHz > 10.0) ? xrHz : 90.0);

        if (g_vkCfg.pacing.enabled && g_vkWarmupFrames >= 30) {
            vrpacing::LimitInputs lim{};
            lim.hz = hz;
            lim.offsetFps = g_vkCfg.pacing.offsetFps;
            lim.frameGenDivisor = (xrDivisor > 0.5) ? xrDivisor : g_vkCfg.pacing.frameGenDivisor;
            lim.afrMultiplier = g_vkCfg.pacing.afrMultiplier;
            targetFps = vrpacing::ComputeTargetFps(lim);
            g_vkLimiter.SetTargetFps(targetFps);
            g_vkLimiter.WaitBeforeRuntime();
        } else if (!g_vkCfg.pacing.enabled) {
            g_vkLimiter.ResetPhase();
        }
    }

    const VkResult res = origPresent(queue, pPresentInfo);

    LARGE_INTEGER afterPresentQpc{};
    QueryPerformanceCounter(&afterPresentQpc);

    {
        std::lock_guard<std::mutex> lock(g_vkPacingMutex);
        if (g_vkQpcFreq > 0 && g_vkLastPresentQpc > 0) {
            const double dtMs = (static_cast<double>(afterPresentQpc.QuadPart - g_vkLastPresentQpc) * 1000.0) / static_cast<double>(g_vkQpcFreq);
            if (dtMs > 3.0 && dtMs < 100.0) {
                if (g_vkWarmupFrames < 30) {
                    g_vkWarmupFrames++;
                } else {
                    const double periodMs = (targetFps > 1.0) ? (1000.0 / targetFps) : ((hz > 10.0) ? (1000.0 / hz) : 0.0);
                    g_vkPresentStats.AddSample(dtMs, periodMs);
                }
            }
        }
        g_vkLastPresentQpc = afterPresentQpc.QuadPart;

        g_vkShm.UpdateSessionTelemetry(L"OpenXR (Vulkan)", hz, targetFps,
                                       rawPanelHz, sswActive, 0, 0);
    }

    return res;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL Layer_vkGetDeviceProcAddr(VkDevice device, const char* pName) {
    if (!pName) {
        return nullptr;
    }
    if (std::strcmp(pName, "vkGetDeviceProcAddr") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(Layer_vkGetDeviceProcAddr);
    }
    if (std::strcmp(pName, "vkDestroyDevice") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(Layer_vkDestroyDevice);
    }

    PFN_vkGetDeviceProcAddr nextGDPA = nullptr;
    PFN_vkQueuePresentKHR nextPresent = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_vkDispatchMutex);
        auto it = g_vkDevices.find(DispatchKey(device));
        if (it != g_vkDevices.end()) {
            nextGDPA = it->second.nextGetDeviceProcAddr;
            nextPresent = it->second.nextQueuePresentKHR;
        }
    }

    if (std::strcmp(pName, "vkQueuePresentKHR") == 0 && nextPresent) {
        return reinterpret_cast<PFN_vkVoidFunction>(Layer_vkQueuePresentKHR);
    }
    return nextGDPA ? nextGDPA(device, pName) : nullptr;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL Layer_vkGetInstanceProcAddr(VkInstance instance, const char* pName) {
    if (!pName) {
        return nullptr;
    }
    if (std::strcmp(pName, "vkGetInstanceProcAddr") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(Layer_vkGetInstanceProcAddr);
    }
    if (std::strcmp(pName, "vkCreateInstance") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(Layer_vkCreateInstance);
    }
    if (std::strcmp(pName, "vkDestroyInstance") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(Layer_vkDestroyInstance);
    }
    if (std::strcmp(pName, "vkCreateDevice") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(Layer_vkCreateDevice);
    }
    if (std::strcmp(pName, "vkGetDeviceProcAddr") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(Layer_vkGetDeviceProcAddr);
    }

    PFN_vkGetInstanceProcAddr nextGIPA = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_vkDispatchMutex);
        auto it = g_vkInstances.find(DispatchKey(instance));
        if (it != g_vkInstances.end()) {
            nextGIPA = it->second.nextGetInstanceProcAddr;
        }
    }
    return nextGIPA ? nextGIPA(instance, pName) : nullptr;
}

} // namespace

namespace vrpacing {

OpenXrVulkanSync& GetOpenXrVulkanSync() {
    static OpenXrVulkanSync s_sync;
    return s_sync;
}

void ShutdownVulkanPacingStats() {
    std::lock_guard<std::mutex> lock(g_vkPacingMutex);
    FlushVulkanPacingStatsLocked("DestroySession");
}

} // namespace vrpacing

#if defined(_MSC_VER) && !defined(_WIN64)
#pragma comment(linker, "/EXPORT:vkNegotiateLoaderLayerInterfaceVersion=_vkNegotiateLoaderLayerInterfaceVersion@4")
#endif

extern "C" __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(
    VkNegotiateLayerInterface* pVersionStruct) {
    if (!pVersionStruct || pVersionStruct->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT) {
        return kVkErrorInitializationFailed;
    }
    if (pVersionStruct->loaderLayerInterfaceVersion > 2) {
        pVersionStruct->loaderLayerInterfaceVersion = 2;
    }
    pVersionStruct->pfnGetInstanceProcAddr = Layer_vkGetInstanceProcAddr;
    pVersionStruct->pfnGetDeviceProcAddr = Layer_vkGetDeviceProcAddr;
    pVersionStruct->pfnGetPhysicalDeviceProcAddr = nullptr;
    return kVkSuccess;
}

#endif
