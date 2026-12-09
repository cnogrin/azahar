// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <chrono>
#include "common/logging/log.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_present_timing.h"

namespace Vulkan {

namespace {

// VK_EXT_present_timing and VK_KHR_present_id2, from the Vulkan 1.4.363 headers (the bundled ones
// predate them).
constexpr auto STYPE_SWAPCHAIN_TIMING_PROPERTIES = static_cast<VkStructureType>(1000208001);
constexpr auto STYPE_SWAPCHAIN_TIME_DOMAIN_PROPERTIES = static_cast<VkStructureType>(1000208002);
constexpr auto STYPE_PRESENT_TIMINGS_INFO = static_cast<VkStructureType>(1000208003);
constexpr auto STYPE_PRESENT_TIMING_INFO = static_cast<VkStructureType>(1000208004);
constexpr auto STYPE_PAST_PRESENTATION_TIMING_INFO = static_cast<VkStructureType>(1000208005);
constexpr auto STYPE_PAST_PRESENTATION_TIMING_PROPERTIES = static_cast<VkStructureType>(1000208006);
constexpr auto STYPE_PAST_PRESENTATION_TIMING = static_cast<VkStructureType>(1000208007);
constexpr auto STYPE_SWAPCHAIN_CALIBRATED_TIMESTAMP_INFO = static_cast<VkStructureType>(1000208009);
constexpr auto STYPE_PRESENT_ID_2 = static_cast<VkStructureType>(1000479001);
constexpr VkFlags SWAPCHAIN_CREATE_PRESENT_ID_2 = 0x40;
constexpr VkFlags SWAPCHAIN_CREATE_PRESENT_TIMING = 0x200;
constexpr VkFlags STAGE_IMAGE_FIRST_PIXEL_OUT = 0x4;
constexpr u32 TIME_DOMAIN_CLOCK_MONOTONIC = 1;
constexpr u32 TIME_DOMAIN_PRESENT_STAGE_LOCAL = 1000208000;
constexpr u32 TIME_DOMAIN_SWAPCHAIN_LOCAL = 1000208001;

struct PresentId2 {
    VkStructureType sType;
    const void* pNext;
    u32 swapchainCount;
    const u64* pPresentIds;
};
struct PresentTimingInfo {
    VkStructureType sType;
    const void* pNext;
    VkFlags flags;
    u64 targetTime;
    u64 timeDomainId;
    VkFlags presentStageQueries;
    VkFlags targetTimeDomainPresentStage;
};
struct PresentTimingsInfo {
    VkStructureType sType;
    const void* pNext;
    u32 swapchainCount;
    const PresentTimingInfo* pTimingInfos;
};
struct PresentStageTime {
    VkFlags stage;
    u64 time;
};
struct PastPresentationTimingInfo {
    VkStructureType sType;
    const void* pNext;
    VkFlags flags;
    VkSwapchainKHR swapchain;
};
struct PastPresentationTiming {
    VkStructureType sType;
    void* pNext;
    u64 presentId;
    u64 targetTime;
    u32 presentStageCount;
    PresentStageTime* pPresentStages;
    u32 timeDomain;
    u64 timeDomainId;
    VkBool32 reportComplete;
};
struct PastPresentationTimingProperties {
    VkStructureType sType;
    void* pNext;
    u64 timingPropertiesCounter;
    u64 timeDomainsCounter;
    u32 presentationTimingCount;
    PastPresentationTiming* pPresentationTimings;
};
struct SwapchainCalibratedTimestampInfo {
    VkStructureType sType;
    const void* pNext;
    VkSwapchainKHR swapchain;
    VkFlags presentStage;
    u64 timeDomainId;
};
struct SwapchainTimeDomainProperties {
    VkStructureType sType;
    void* pNext;
    u32 timeDomainCount;
    u32* pTimeDomains;
    u64* pTimeDomainIds;
};
struct SwapchainTimingProperties {
    VkStructureType sType;
    void* pNext;
    u64 refreshDuration;
    u64 refreshInterval;
};
using PFN_SetQueueSize = VkResult(VKAPI_PTR*)(VkDevice, VkSwapchainKHR, u32);
using PFN_GetTimeDomains = VkResult(VKAPI_PTR*)(VkDevice, VkSwapchainKHR,
                                                SwapchainTimeDomainProperties*, u64*);
using PFN_GetPastTiming = VkResult(VKAPI_PTR*)(VkDevice, const PastPresentationTimingInfo*,
                                               PastPresentationTimingProperties*);
using PFN_GetTimingProperties = VkResult(VKAPI_PTR*)(VkDevice, VkSwapchainKHR,
                                                     SwapchainTimingProperties*, u64*);

s64 SteadyNowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

} // Anonymous namespace

struct PresentTiming::Functions {
    PFN_SetQueueSize set_queue_size = nullptr;
    PFN_GetTimeDomains get_time_domains = nullptr;
    PFN_GetPastTiming get_past = nullptr;
    PFN_GetTimingProperties get_properties = nullptr;
    PFN_vkGetCalibratedTimestampsKHR get_calibrated = nullptr;
};

struct PresentTiming::Requests {
    PresentId2 id_info{};
    PresentTimingsInfo timings_info{};
    PresentTimingInfo timing_info{};
    u64 present_id = 0;
};

PresentTiming::PresentTiming(const Instance& instance_)
    : instance{instance_}, functions{std::make_unique<Functions>()},
      requests{std::make_unique<Requests>()} {
    if (!instance.IsPresentTimingSupported()) {
        return;
    }
    const VkDevice device = static_cast<VkDevice>(instance.GetDevice());
    const auto get_proc = [&](const char* name) {
        return VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr(device, name);
    };
    functions->set_queue_size =
        reinterpret_cast<PFN_SetQueueSize>(get_proc("vkSetSwapchainPresentTimingQueueSizeEXT"));
    functions->get_time_domains =
        reinterpret_cast<PFN_GetTimeDomains>(get_proc("vkGetSwapchainTimeDomainPropertiesEXT"));
    functions->get_past =
        reinterpret_cast<PFN_GetPastTiming>(get_proc("vkGetPastPresentationTimingEXT"));
    functions->get_properties =
        reinterpret_cast<PFN_GetTimingProperties>(get_proc("vkGetSwapchainTimingPropertiesEXT"));
    functions->get_calibrated = reinterpret_cast<PFN_vkGetCalibratedTimestampsKHR>(
        get_proc("vkGetCalibratedTimestampsKHR"));
    if (!functions->set_queue_size || !functions->get_time_domains || !functions->get_past) {
        LOG_WARNING(Render_Vulkan, "Present timing functions are missing");
        functions->get_past = nullptr;
    }
}

PresentTiming::~PresentTiming() = default;

void PresentTiming::SetCallback(Callback callback_) {
    std::scoped_lock lock{callback_mutex};
    callback = std::move(callback_);
}

vk::SwapchainCreateFlagsKHR PresentTiming::SwapchainFlags() const {
    if (!functions->get_past) {
        return {};
    }
    return vk::SwapchainCreateFlagsKHR(SWAPCHAIN_CREATE_PRESENT_ID_2 |
                                       SWAPCHAIN_CREATE_PRESENT_TIMING);
}

void PresentTiming::Setup(vk::SwapchainKHR swapchain_) {
    swapchain = swapchain_;
    active = false;
    queued = {};
    refresh_ns = 0;
    if (!functions->get_past) {
        return;
    }
    const VkDevice device = static_cast<VkDevice>(instance.GetDevice());
    const VkSwapchainKHR handle = static_cast<VkSwapchainKHR>(swapchain);
    if (functions->set_queue_size(device, handle, static_cast<u32>(queued.size())) != VK_SUCCESS) {
        LOG_WARNING(Render_Vulkan, "Could not size the present timing queue");
        return;
    }
    // Drivers offer a few time domains (one to three); 8 leaves room.
    std::array<u32, 8> domains{};
    std::array<u64, 8> domain_ids{};
    SwapchainTimeDomainProperties properties{STYPE_SWAPCHAIN_TIME_DOMAIN_PROPERTIES, nullptr,
                                             static_cast<u32>(domains.size()), domains.data(),
                                             domain_ids.data()};
    u64 counter = 0;
    const VkResult result = functions->get_time_domains(device, handle, &properties, &counter);
    if (result != VK_SUCCESS && result != VK_INCOMPLETE) {
        LOG_WARNING(Render_Vulkan, "No present timing time domains");
        return;
    }
    // steady_clock is CLOCK_MONOTONIC with libstdc++ and libc++ on Linux. Times in another domain
    // are converted with one calibrated offset.
    for (u32 i = 0; i < properties.timeDomainCount && i < domains.size(); ++i) {
        s64 offset = 0;
        if (domains[i] == TIME_DOMAIN_PRESENT_STAGE_LOCAL ||
            domains[i] == TIME_DOMAIN_SWAPCHAIN_LOCAL) {
            if (!functions->get_calibrated) {
                continue;
            }
            const SwapchainCalibratedTimestampInfo swapchain_info{
                STYPE_SWAPCHAIN_CALIBRATED_TIMESTAMP_INFO, nullptr, handle,
                STAGE_IMAGE_FIRST_PIXEL_OUT, domain_ids[i]};
            const std::array<VkCalibratedTimestampInfoKHR, 2> infos{{
                {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, &swapchain_info,
                 static_cast<VkTimeDomainKHR>(domains[i])},
                {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, nullptr,
                 VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR},
            }};
            std::array<u64, 2> stamps{};
            u64 deviation = 0;
            if (functions->get_calibrated(device, 2, infos.data(), stamps.data(), &deviation) !=
                VK_SUCCESS) {
                continue;
            }
            offset = static_cast<s64>(stamps[1]) - static_cast<s64>(stamps[0]);
        } else if (domains[i] != TIME_DOMAIN_CLOCK_MONOTONIC) {
            continue;
        }
        time_domain = domains[i];
        time_domain_id = domain_ids[i];
        to_steady_ns = offset;
        active = true;
        LOG_INFO(Render_Vulkan, "Present timing in time domain {}", time_domain);
        return;
    }
    LOG_WARNING(Render_Vulkan, "No usable present timing time domain");
}

void PresentTiming::PreparePresent(vk::PresentInfoKHR& present_info) {
    pending_id = 0;
    if (!active) {
        return;
    }
    pending_id = ++next_id;
    requests->present_id = pending_id;
    requests->timing_info = {STYPE_PRESENT_TIMING_INFO,   nullptr, 0, 0, time_domain_id,
                             STAGE_IMAGE_FIRST_PIXEL_OUT, 0};
    requests->timings_info = {STYPE_PRESENT_TIMINGS_INFO, present_info.pNext, 1,
                              &requests->timing_info};
    requests->id_info = {STYPE_PRESENT_ID_2, &requests->timings_info, 1, &requests->present_id};
    present_info.pNext = &requests->id_info;
}

void PresentTiming::Presented() {
    if (pending_id == 0) {
        return;
    }
    queued[pending_id % queued.size()] = {pending_id, SteadyNowNs()};
    pending_id = 0;
    Collect();
}

void PresentTiming::Collect() {
    const VkDevice device = static_cast<VkDevice>(instance.GetDevice());
    const VkSwapchainKHR handle = static_cast<VkSwapchainKHR>(swapchain);
    if (functions->get_properties) {
        SwapchainTimingProperties properties{STYPE_SWAPCHAIN_TIMING_PROPERTIES, nullptr, 0, 0};
        u64 counter = 0;
        if (functions->get_properties(device, handle, &properties, &counter) == VK_SUCCESS) {
            refresh_ns = static_cast<s64>(properties.refreshDuration);
        }
    }

    // Collected after every present, so only a few results are ever waiting.
    std::array<PresentStageTime, 16> stages{};
    std::array<PastPresentationTiming, 16> timings{};
    for (std::size_t i = 0; i < timings.size(); ++i) {
        timings[i] = {STYPE_PAST_PRESENTATION_TIMING, nullptr, 0, 0, 1, &stages[i], 0, 0, VK_FALSE};
    }
    const PastPresentationTimingInfo info{STYPE_PAST_PRESENTATION_TIMING_INFO, nullptr, 0, handle};
    PastPresentationTimingProperties properties{
        STYPE_PAST_PRESENTATION_TIMING_PROPERTIES, nullptr,       0, 0,
        static_cast<u32>(timings.size()),          timings.data()};
    const VkResult result = functions->get_past(device, &info, &properties);
    if (result != VK_SUCCESS && result != VK_INCOMPLETE) {
        return;
    }
    std::scoped_lock lock{callback_mutex};
    for (u32 i = 0; i < properties.presentationTimingCount && i < timings.size(); ++i) {
        const PastPresentationTiming& timing = timings[i];
        if (!timing.reportComplete || timing.timeDomain != time_domain) {
            continue;
        }
        const auto& [id, queued_ns] = queued[timing.presentId % queued.size()];
        if (id != timing.presentId) {
            continue;
        }
        s64 shown_ns = 0;
        for (u32 s = 0; s < timing.presentStageCount; ++s) {
            if (timing.pPresentStages[s].stage == STAGE_IMAGE_FIRST_PIXEL_OUT &&
                timing.pPresentStages[s].time != 0) {
                shown_ns = static_cast<s64>(timing.pPresentStages[s].time) + to_steady_ns;
            }
        }
        if (callback) {
            callback(queued_ns, shown_ns, refresh_ns);
        }
    }
}

} // namespace Vulkan
