// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <functional>
#include <memory>
#include "common/common_types.h"

/**
 * Tells when each OpenGL present reached the screen on Wayland (presentation-time protocol), for
 * display sync. libwayland-client is the one Qt already loaded, found at runtime, so building needs
 * no Wayland headers. Use from one thread (the present thread): the events go to a queue of their
 * own, dispatched in Swapped(), so Qt's queues are untouched.
 */
class WaylandPresentFeedback {
public:
    /// queued: when the swap returned, shown: when the frame reached the screen (0 if it never
    /// did), refresh: the display's refresh period (0 if unknown). Steady clock, nanoseconds.
    using Callback = std::function<void(s64 queued, s64 shown, s64 refresh)>;

    /// display, surface: the window's wl_display and wl_surface.
    WaylandPresentFeedback(void* display, void* surface, Callback callback);
    ~WaylandPresentFeedback();

    /// Asks for feedback on the surface's next commit: call right before swapping buffers.
    void Request();

    /// The swap returned at queued (steady clock ns). Reports the feedback that has arrived.
    void Swapped(s64 queued);

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};
