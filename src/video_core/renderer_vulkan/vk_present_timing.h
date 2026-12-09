// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <array>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>
#include "common/common_types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {

class Instance;

/**
 * Finds out when presented images reached the screen (VK_EXT_present_timing). Times are
 * std::chrono::steady_clock nanoseconds. Setup, PreparePresent and Presented are called from the
 * thread that presents.
 */
class PresentTiming {
public:
    /// queued: when the present was queued. shown: when its first pixel went out, 0 if it never
    /// reached the screen (replaced by a newer one in mailbox mode). refresh: the display's refresh
    /// period, 0 if unknown.
    using Callback = std::function<void(s64 queued, s64 shown, s64 refresh)>;

    explicit PresentTiming(const Instance& instance);
    ~PresentTiming();

    /// Sets the function that receives the timings. Safe to call from any thread.
    void SetCallback(Callback callback);

    /// Flags for creating a swapchain whose presents can be timed.
    vk::SwapchainCreateFlagsKHR SwapchainFlags() const;

    /// Prepares a swapchain created with SwapchainFlags().
    void Setup(vk::SwapchainKHR swapchain);

    /// Adds the timing request for the next present. present_info must be used before the next
    /// call.
    void PreparePresent(vk::PresentInfoKHR& present_info);

    /// Called once the present was queued. Reports the presents whose timing is complete.
    void Presented();

private:
    struct Functions;
    struct Requests;

    void Collect();

    const Instance& instance;
    std::unique_ptr<Functions> functions;
    std::unique_ptr<Requests> requests;
    vk::SwapchainKHR swapchain{};
    bool active = false;
    u32 time_domain = 0;
    u64 time_domain_id = 0;
    s64 to_steady_ns = 0; ///< Added to reported times to get steady_clock time
    s64 refresh_ns = 0;
    u64 next_id = 0;
    u64 pending_id = 0;
    /// Present id -> when it was queued. 64: about a second of presents, far more than are ever
    /// waiting for their timing.
    std::array<std::pair<u64, s64>, 64> queued{};

    std::mutex callback_mutex;
    Callback callback;
};

} // namespace Vulkan
