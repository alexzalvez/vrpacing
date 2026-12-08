#pragma once

#include <atomic>
#include <cstdint>

namespace vrpacing {

struct OpenXrVulkanSync {
    std::atomic<bool> openXrSessionActive{ false };
    std::atomic<bool> openXrOwnsDxPipeline{ false };
    std::atomic<bool> vulkanPresentActive{ false };
    std::atomic<bool> vulkanTornDown{ false };
    std::atomic<double> resolvedHz{ 90.0 };
    std::atomic<double> resolvedDivisor{ 1.0 };
    std::atomic<double> rawPanelHz{ 90.0 };
    std::atomic<uint32_t> sswActive{ 0 };
};

OpenXrVulkanSync& GetOpenXrVulkanSync();
void ShutdownVulkanPacingStats();

} // namespace vrpacing
