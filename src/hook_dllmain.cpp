#ifdef _WIN32

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cwchar>
#include <mutex>
#include <string>

#include "common/logging_win.h"
#include "openvr/hook_openvr.h"
#include "oculus/hook_oculus.h"

namespace vrpacing {
bool InstallOpenVRHooksWithStatus();
}

namespace {

enum class BackendStatus {
    NotPresent,
    TransientFailure,
    ReadyVerified,
    UnverifiedInvoked,
    TerminalFailure
};

// Hook lifecycle policy:
// 1. Dynamic unloading (FreeLibrary) is not supported. Before installing any hook,
//    the module is pinned in the process address space via GET_MODULE_HANDLE_EX_FLAG_PIN.
//    If pinning fails, all hook installations are aborted and the Failed event is signaled.
// 2. DllMain and LdrRegisterDllNotification callbacks never acquire g_lifecycleMutex,
//    never allocate/log, and never invoke MinHook under the Windows Loader Lock.
// 3. HookWatcherThread and VRPacingHook_RefreshHooks share a single serialized state (g_state).
struct LifecycleState {
    bool loggingInitialized = false;
    bool modulePinned = false;
    bool pinFailedTerminal = false;
    bool loadedSignaled = false;
    bool readySignaled = false;
    bool failedSignaled = false;
    bool oculusLateReadyLogged = false;
    BackendStatus openvrStatus = BackendStatus::NotPresent;
    int openvrFailures = 0;
    BackendStatus oculusStatus = BackendStatus::NotPresent;
    int oculusFailures = 0;
};

constexpr int kMaxOpenVrInstallAttempts = 10;
constexpr ULONG kLdrDllNotificationReasonLoaded = 1;

using PFN_LdrDllNotification = VOID(CALLBACK*)(ULONG, const void*, PVOID);
using PFN_LdrRegisterDllNotification = LONG(NTAPI*)(ULONG, PFN_LdrDllNotification, PVOID, PVOID*);
using PFN_LdrUnregisterDllNotification = LONG(NTAPI*)(PVOID);

std::atomic<bool> g_stopWatcher{ false };
std::atomic<HANDLE> g_hDllNotifyEvent{ nullptr };
std::atomic<HANDLE> g_hStopEvent{ nullptr };
std::mutex g_lifecycleMutex;
LifecycleState g_state{};
HANDLE g_hLoadedEvent = nullptr;
HANDLE g_hReadyEvent = nullptr;
HANDLE g_hFailedEvent = nullptr;

VOID CALLBACK LdrDllLoadNotifyCallback(ULONG notificationReason, const void*, PVOID) {
    if (notificationReason == kLdrDllNotificationReasonLoaded) {
        HANDLE ev = g_hDllNotifyEvent.load(std::memory_order_acquire);
        if (ev) {
            SetEvent(ev);
        }
    }
}

uint64_t GetCurrentProcessCreationTime() {
    FILETIME ftCreate{}, ftExit{}, ftKernel{}, ftUser{};
    if (GetProcessTimes(GetCurrentProcess(), &ftCreate, &ftExit, &ftKernel, &ftUser)) {
        ULARGE_INTEGER uli{};
        uli.LowPart = ftCreate.dwLowDateTime;
        uli.HighPart = ftCreate.dwHighDateTime;
        return uli.QuadPart;
    }
    return 0;
}

bool TryPinSelfModule() {
    HMODULE hPin = nullptr;
    return (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                               reinterpret_cast<LPCWSTR>(&TryPinSelfModule), &hPin) != FALSE &&
            hPin != nullptr);
}

bool SignalNamedProcessEventLocked(const wchar_t* prefix, HANDLE& outHandle) {
    const DWORD pid = GetCurrentProcessId();
    const uint64_t createTime = GetCurrentProcessCreationTime();
    if (createTime == 0) {
        const DWORD err = GetLastError();
        vrpacing::LogMessage(vrpacing::LogLevel::Error,
                             "HookLifecycle: GetCurrentProcessCreationTime failed (GLE=" +
                             std::to_string(err) + "); refusing to signal event with invalid identity.");
        return false;
    }

    wchar_t evName[128]{};
    swprintf_s(evName, L"%s%lu_%llX", prefix, pid, static_cast<unsigned long long>(createTime));
    if (!outHandle) {
        outHandle = CreateEventW(nullptr, TRUE, FALSE, evName);
        if (!outHandle) {
            const DWORD err = GetLastError();
            vrpacing::LogMessage(vrpacing::LogLevel::Error,
                                 "HookLifecycle: CreateEventW failed (GLE=" + std::to_string(err) + ").");
            return false;
        }
    }

    if (!SetEvent(outHandle)) {
        const DWORD err = GetLastError();
        vrpacing::LogMessage(vrpacing::LogLevel::Error,
                             "HookLifecycle: SetEvent failed (GLE=" + std::to_string(err) + ").");
        return false;
    }
    return true;
}

void AdvanceHookLifecycleLocked() {
    if (!g_state.loggingInitialized) {
        vrpacing::InitLogging();
        vrpacing::LogMessage(vrpacing::LogLevel::Info,
                             std::string("VRPacingHook worker initialized outside Loader Lock (Build: ") +
                             __DATE__ + " " + __TIME__ + ").");
        g_state.loggingInitialized = true;
    }

    if (!g_state.loadedSignaled) {
        if (SignalNamedProcessEventLocked(L"Local\\VRPacingHookLoaded_", g_hLoadedEvent)) {
            g_state.loadedSignaled = true;
        }
    }

    if (g_state.pinFailedTerminal) {
        if (!g_state.readySignaled && !g_state.failedSignaled) {
            if (SignalNamedProcessEventLocked(L"Local\\VRPacingHookFailed_", g_hFailedEvent)) {
                g_state.failedSignaled = true;
            }
        }
        return;
    }

    const bool hasOpenVrMod = (GetModuleHandleW(L"openvr_api.dll") != nullptr);
#ifdef _WIN64
    const bool hasOculusMod = (GetModuleHandleW(L"LibOVRRT64_1.dll") != nullptr ||
                               GetModuleHandleW(L"VirtualDesktop.LibOVRRT64_1.dll") != nullptr ||
                               GetModuleHandleW(L"LibPVRRT64_1_X.dll") != nullptr);
#else
    const bool hasOculusMod = (GetModuleHandleW(L"LibOVRRT32_1.dll") != nullptr ||
                               GetModuleHandleW(L"VirtualDesktop.LibOVRRT32_1.dll") != nullptr ||
                               GetModuleHandleW(L"LibPVRRT32_1_X.dll") != nullptr);
#endif

    if (!hasOpenVrMod && !hasOculusMod) {
        return;
    }

    // Pin the DLL in process memory before installing any hooks.
    if (!g_state.modulePinned) {
        if (TryPinSelfModule()) {
            g_state.modulePinned = true;
        } else {
            g_state.pinFailedTerminal = true;
            vrpacing::LogMessage(vrpacing::LogLevel::Error,
                                 "CRITICAL: GET_MODULE_HANDLE_EX_FLAG_PIN failed. Aborting all hook installations.");
            if (!g_state.readySignaled && !g_state.failedSignaled) {
                if (SignalNamedProcessEventLocked(L"Local\\VRPacingHookFailed_", g_hFailedEvent)) {
                    g_state.failedSignaled = true;
                }
            }
            return;
        }
    }

    // 1. OpenVR path (verified via VR_GetGenericInterface)
    if (hasOpenVrMod &&
        g_state.openvrStatus != BackendStatus::ReadyVerified &&
        g_state.openvrStatus != BackendStatus::TerminalFailure) {
        if (vrpacing::InstallOpenVRHooksWithStatus()) {
            g_state.openvrStatus = BackendStatus::ReadyVerified;
            g_state.openvrFailures = 0;
        } else {
            g_state.openvrFailures++;
            if (g_state.openvrFailures >= kMaxOpenVrInstallAttempts) {
                g_state.openvrStatus = BackendStatus::TerminalFailure;
                vrpacing::LogMessage(vrpacing::LogLevel::Error,
                                     "HookLifecycle: OpenVR hook installation reached terminal failure after " +
                                     std::to_string(g_state.openvrFailures) + " attempts.");
            } else {
                g_state.openvrStatus = BackendStatus::TransientFailure;
            }
        }
    }

    // Decoupled Ready/Failed event publication so transient SetEvent failures retry without reinstalling hooks.
    if (g_state.openvrStatus == BackendStatus::ReadyVerified &&
        !g_state.readySignaled && !g_state.failedSignaled) {
        if (SignalNamedProcessEventLocked(L"Local\\VRPacingHookReady_", g_hReadyEvent)) {
            g_state.readySignaled = true;
            vrpacing::LogMessage(vrpacing::LogLevel::Info,
                                 "HookLifecycle: OpenVR VR_GetGenericInterface acquisition hook verified READY.");
        }
    } else if (g_state.openvrStatus == BackendStatus::TerminalFailure &&
               !g_state.readySignaled && !g_state.failedSignaled) {
        if (SignalNamedProcessEventLocked(L"Local\\VRPacingHookFailed_", g_hFailedEvent)) {
            g_state.failedSignaled = true;
        }
    }

    // 2. Verified Oculus LibOVR path
    if (hasOculusMod &&
        g_state.oculusStatus != BackendStatus::ReadyVerified &&
        g_state.oculusStatus != BackendStatus::TerminalFailure) {
        if (vrpacing::InstallOculusHooks()) {
            g_state.oculusStatus = BackendStatus::ReadyVerified;
            g_state.oculusFailures = 0;
        } else {
            g_state.oculusFailures++;
            if (g_state.oculusFailures >= kMaxOpenVrInstallAttempts) {
                g_state.oculusStatus = BackendStatus::TerminalFailure;
                vrpacing::LogMessage(vrpacing::LogLevel::Error,
                                     "HookLifecycle: Oculus LibOVR hook installation reached terminal failure after " +
                                     std::to_string(g_state.oculusFailures) + " attempts.");
            } else {
                g_state.oculusStatus = BackendStatus::TransientFailure;
            }
        }
    }

    if (g_state.oculusStatus == BackendStatus::ReadyVerified) {
        if (!g_state.readySignaled && !g_state.failedSignaled) {
            if (SignalNamedProcessEventLocked(L"Local\\VRPacingHookReady_", g_hReadyEvent)) {
                g_state.readySignaled = true;
                g_state.oculusLateReadyLogged = true;
                vrpacing::LogMessage(vrpacing::LogLevel::Info,
                                     "HookLifecycle: Oculus LibOVR hooks verified READY.");
            }
        } else if (g_state.readySignaled && !g_state.oculusLateReadyLogged) {
            g_state.oculusLateReadyLogged = true;
            vrpacing::LogMessage(vrpacing::LogLevel::Info,
                                 "HookLifecycle: Oculus LibOVR hooks verified READY (late load).");
        }
    } else if (g_state.oculusStatus == BackendStatus::TerminalFailure && !hasOpenVrMod &&
               !g_state.readySignaled && !g_state.failedSignaled) {
        if (SignalNamedProcessEventLocked(L"Local\\VRPacingHookFailed_", g_hFailedEvent)) {
            g_state.failedSignaled = true;
        }
    }
}

DWORD WINAPI HookWatcherThread(LPVOID) {
    HANDLE dllEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (dllEvent) {
        g_hDllNotifyEvent.store(dllEvent, std::memory_order_release);
    }
    if (stopEvent) {
        g_hStopEvent.store(stopEvent, std::memory_order_release);
    }

    PVOID dllNotifyCookie = nullptr;
    PFN_LdrUnregisterDllNotification pUnregisterDllNotify = nullptr;
    if (dllEvent) {
        if (HMODULE hNtdll = GetModuleHandleW(L"ntdll.dll")) {
            auto pRegister = reinterpret_cast<PFN_LdrRegisterDllNotification>(
                GetProcAddress(hNtdll, "LdrRegisterDllNotification"));
            pUnregisterDllNotify = reinterpret_cast<PFN_LdrUnregisterDllNotification>(
                GetProcAddress(hNtdll, "LdrUnregisterDllNotification"));
            if (pRegister) {
                if (pRegister(0, &LdrDllLoadNotifyCallback, nullptr, &dllNotifyCookie) != 0) {
                    dllNotifyCookie = nullptr;
                }
            }
        }
    }
    const bool ldrRegistered = (dllNotifyCookie != nullptr);

    int postSettleSignalRetries = 0;
    bool settledAllBackends = false;
    while (!g_stopWatcher.load(std::memory_order_relaxed)) {
        bool shouldExitLoop = false;
        bool hasRetryableState = false;
        {
            std::lock_guard<std::mutex> lock(g_lifecycleMutex);
            AdvanceHookLifecycleLocked();

            const bool openvrSettled =
                (g_state.openvrStatus == BackendStatus::ReadyVerified && g_state.readySignaled) ||
                (g_state.openvrStatus == BackendStatus::TerminalFailure && g_state.failedSignaled);
            const bool oculusSettled =
                (g_state.oculusStatus == BackendStatus::ReadyVerified && g_state.readySignaled) ||
                (g_state.oculusStatus == BackendStatus::TerminalFailure && g_state.failedSignaled);
            const bool anyReady =
                ((g_state.openvrStatus == BackendStatus::ReadyVerified ||
                  g_state.oculusStatus == BackendStatus::ReadyVerified) &&
                 g_state.readySignaled);
            const bool anyTerminalFailed =
                ((g_state.openvrStatus == BackendStatus::TerminalFailure ||
                  g_state.oculusStatus == BackendStatus::TerminalFailure) &&
                 g_state.failedSignaled);
            const bool pinFailSettled = (g_state.pinFailedTerminal && g_state.failedSignaled);

            hasRetryableState =
                (g_state.openvrStatus == BackendStatus::TransientFailure ||
                 g_state.oculusStatus == BackendStatus::TransientFailure ||
                 !g_state.loadedSignaled ||
                 (g_state.openvrStatus == BackendStatus::ReadyVerified && !g_state.readySignaled) ||
                 (g_state.oculusStatus == BackendStatus::ReadyVerified && !g_state.readySignaled));

            if (g_state.loadedSignaled &&
                (pinFailSettled || anyTerminalFailed || (openvrSettled && oculusSettled))) {
                shouldExitLoop = true;
                settledAllBackends = true;
            } else if (!ldrRegistered &&
                       (g_state.pinFailedTerminal ||
                        anyReady ||
                        g_state.openvrStatus == BackendStatus::TerminalFailure ||
                        g_state.oculusStatus == BackendStatus::TerminalFailure) &&
                       ++postSettleSignalRetries >= 20) {
                shouldExitLoop = true;
            }
        }

        if (shouldExitLoop || g_stopWatcher.load(std::memory_order_relaxed)) {
            break;
        }

        const DWORD waitMs = (ldrRegistered && !hasRetryableState) ? INFINITE : 100;
        if (stopEvent && dllEvent) {
            HANDLE waits[2] = { stopEvent, dllEvent };
            const DWORD res = WaitForMultipleObjects(2, waits, FALSE, waitMs);
            if (res == WAIT_OBJECT_0) {
                break;
            }
        } else if (stopEvent) {
            if (WaitForSingleObject(stopEvent, waitMs) == WAIT_OBJECT_0) {
                break;
            }
        } else {
            Sleep(100);
        }
    }

    // Only unregister outside process teardown so DLL_PROCESS_DETACH never contends on Loader Lock.
    const bool unregistered = (settledAllBackends && dllNotifyCookie && pUnregisterDllNotify &&
                               !g_stopWatcher.load(std::memory_order_relaxed) &&
                               pUnregisterDllNotify(dllNotifyCookie) == 0);

    g_hDllNotifyEvent.store(nullptr, std::memory_order_release);
    g_hStopEvent.store(nullptr, std::memory_order_release);
    if (unregistered || !ldrRegistered) {
        if (dllEvent) CloseHandle(dllEvent);
        if (stopEvent) CloseHandle(stopEvent);
    }
    return 0;
}

} // namespace

extern "C" __declspec(dllexport) void __cdecl VRPacingHook_RefreshHooks() {
    std::lock_guard<std::mutex> lock(g_lifecycleMutex);
    AdvanceHookLifecycleLocked();
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    switch (reason) {
        case DLL_PROCESS_ATTACH: {
            DisableThreadLibraryCalls(module);
            HANDLE hThread = CreateThread(nullptr, 0, HookWatcherThread, nullptr, 0, nullptr);
            if (hThread) {
                CloseHandle(hThread);
            }
            break;
        }
        case DLL_PROCESS_DETACH: {
            // Module stays pinned (GET_MODULE_HANDLE_EX_FLAG_PIN); never acquire g_lifecycleMutex,
            // wait on worker threads, or close shared event handles under the Windows Loader Lock.
            g_stopWatcher.store(true, std::memory_order_relaxed);
            HANDLE stopEv = g_hStopEvent.load(std::memory_order_acquire);
            if (stopEv) {
                SetEvent(stopEv);
            }
            break;
        }
        default:
            break;
    }
    return TRUE;
}

#endif