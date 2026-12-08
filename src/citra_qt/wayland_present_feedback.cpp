// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <cstdint>
#include <cstring>
#include <ctime>
#include <type_traits>
#include <vector>
#include <dlfcn.h>
#include "citra_qt/wayland_present_feedback.h"
#include "common/logging/log.h"

namespace {

// libwayland-client's ABI (wayland-util.h, wayland-client-core.h), unchanged since 1.0.
struct WlInterface;
struct WlMessage {
    const char* name;
    const char* signature;
    const WlInterface* const* types;
};
struct WlInterface {
    const char* name;
    int version;
    int method_count;
    const WlMessage* methods;
    int event_count;
    const WlMessage* events;
};
struct WlProxy;
struct WlDisplay;
struct WlEventQueue;

// presentation-time protocol (wayland-protocols, stable), version 1.
const WlInterface* const null_types[7]{};
const WlMessage feedback_events[]{
    {"sync_output", "o", null_types},
    {"presented", "uuuuuuu", null_types},
    {"discarded", "", null_types},
};
const WlInterface feedback_interface{"wp_presentation_feedback", 1, 0, nullptr, 3, feedback_events};
const WlInterface* const feedback_request_types[]{nullptr, &feedback_interface};
const WlMessage presentation_requests[]{
    {"destroy", "", null_types},
    {"feedback", "on", feedback_request_types},
};
const WlMessage presentation_events[]{{"clock_id", "u", null_types}};
const WlInterface presentation_interface{"wp_presentation",     1, 2,
                                         presentation_requests, 1, presentation_events};

constexpr u32 DisplayGetRegistry = 1;
constexpr u32 RegistryBind = 0;
constexpr u32 PresentationDestroy = 0;
constexpr u32 PresentationFeedback = 1;

struct Library {
    bool Load() {
        // Only the copy Qt's Wayland platform already loaded can talk to its wl_display.
        handle = dlopen("libwayland-client.so.0", RTLD_NOW | RTLD_NOLOAD);
        if (!handle) {
            return false;
        }
        bool ok = true;
        const auto get = [&](auto& fn, const char* name) {
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(dlsym(handle, name));
            ok = ok && fn != nullptr;
        };
        get(display_create_queue, "wl_display_create_queue");
        get(event_queue_destroy, "wl_event_queue_destroy");
        get(proxy_create_wrapper, "wl_proxy_create_wrapper");
        get(proxy_wrapper_destroy, "wl_proxy_wrapper_destroy");
        get(proxy_set_queue, "wl_proxy_set_queue");
        get(proxy_marshal_constructor, "wl_proxy_marshal_constructor");
        get(proxy_marshal_constructor_versioned, "wl_proxy_marshal_constructor_versioned");
        get(proxy_marshal, "wl_proxy_marshal");
        get(proxy_add_listener, "wl_proxy_add_listener");
        get(proxy_destroy, "wl_proxy_destroy");
        get(display_roundtrip_queue, "wl_display_roundtrip_queue");
        get(display_dispatch_queue_pending, "wl_display_dispatch_queue_pending");
        get(registry_interface, "wl_registry_interface");
        return ok;
    }

    ~Library() {
        if (handle) {
            dlclose(handle);
        }
    }

    void* handle = nullptr;
    WlEventQueue* (*display_create_queue)(WlDisplay*) = nullptr;
    void (*event_queue_destroy)(WlEventQueue*) = nullptr;
    void* (*proxy_create_wrapper)(void*) = nullptr;
    void (*proxy_wrapper_destroy)(void*) = nullptr;
    void (*proxy_set_queue)(WlProxy*, WlEventQueue*) = nullptr;
    WlProxy* (*proxy_marshal_constructor)(WlProxy*, u32, const WlInterface*, ...) = nullptr;
    WlProxy* (*proxy_marshal_constructor_versioned)(WlProxy*, u32, const WlInterface*, u32,
                                                    ...) = nullptr;
    void (*proxy_marshal)(WlProxy*, u32, ...) = nullptr;
    int (*proxy_add_listener)(WlProxy*, void (**)(void), void*) = nullptr;
    void (*proxy_destroy)(WlProxy*) = nullptr;
    int (*display_roundtrip_queue)(WlDisplay*, WlEventQueue*) = nullptr;
    int (*display_dispatch_queue_pending)(WlDisplay*, WlEventQueue*) = nullptr;
    const WlInterface* registry_interface = nullptr;
};

} // Anonymous namespace

struct WaylandPresentFeedback::Impl {
    struct Pending {
        Impl* impl;
        WlProxy* proxy;
        s64 queued;
    };

    struct RegistryListener {
        void (*global)(void*, WlProxy*, u32, const char*, u32);
        void (*global_remove)(void*, WlProxy*, u32);
    };
    struct PresentationListener {
        void (*clock_id)(void*, WlProxy*, u32);
    };
    struct FeedbackListener {
        void (*sync_output)(void*, WlProxy*, WlProxy*);
        void (*presented)(void*, WlProxy*, u32, u32, u32, u32, u32, u32, u32);
        void (*discarded)(void*, WlProxy*);
    };

    static const RegistryListener registry_listener;
    static const PresentationListener presentation_listener;
    static const FeedbackListener feedback_listener;

    template <typename T>
    static void (**Listener(const T* listener))(void) {
        return reinterpret_cast<void (**)(void)>(const_cast<T*>(listener));
    }

    static void Global(void* data, WlProxy* registry, u32 name, const char* interface, u32) {
        auto* self = static_cast<Impl*>(data);
        if (self->presentation || std::strcmp(interface, presentation_interface.name) != 0) {
            return;
        }
        self->presentation = self->wl.proxy_marshal_constructor_versioned(
            registry, RegistryBind, &presentation_interface, 1, name, presentation_interface.name,
            1, nullptr);
        if (self->presentation) {
            self->wl.proxy_add_listener(self->presentation, Listener(&presentation_listener), self);
        }
    }

    static void GlobalRemove(void*, WlProxy*, u32) {}

    static void ClockId(void* data, WlProxy*, u32 clock) {
        static_cast<Impl*>(data)->clock_id = clock;
    }

    static void SyncOutput(void*, WlProxy*, WlProxy*) {}

    static void Presented(void* data, WlProxy*, u32 tv_sec_hi, u32 tv_sec_lo, u32 tv_nsec,
                          u32 refresh, u32, u32, u32) {
        const s64 seconds = static_cast<s64>((u64{tv_sec_hi} << 32) | tv_sec_lo);
        Finish(static_cast<Pending*>(data), seconds * 1'000'000'000 + tv_nsec, refresh);
    }

    static void Discarded(void* data, WlProxy*) {
        Finish(static_cast<Pending*>(data), 0, 0);
    }

    static void Finish(Pending* pending, s64 shown, s64 refresh) {
        Impl* self = pending->impl;
        self->callback(pending->queued, shown, refresh);
        self->wl.proxy_destroy(pending->proxy);
        std::erase(self->outstanding, pending);
        delete pending;
    }

    bool Init(void* display_, void* surface_) {
        if (!display_ || !surface_ || !wl.Load()) {
            return false;
        }
        display = static_cast<WlDisplay*>(display_);
        surface = static_cast<WlProxy*>(surface_);
        queue = wl.display_create_queue(display);
        if (!queue) {
            return false;
        }
        // Make the registry (and so every object made from it) send its events to our queue.
        auto* wrapper = static_cast<WlProxy*>(wl.proxy_create_wrapper(display));
        if (!wrapper) {
            return false;
        }
        wl.proxy_set_queue(wrapper, queue);
        registry = wl.proxy_marshal_constructor(wrapper, DisplayGetRegistry, wl.registry_interface,
                                                nullptr);
        wl.proxy_wrapper_destroy(wrapper);
        if (!registry) {
            return false;
        }
        wl.proxy_add_listener(registry, Listener(&registry_listener), this);
        wl.display_roundtrip_queue(display, queue); // Globals: binds wp_presentation
        if (!presentation) {
            return false;
        }
        wl.display_roundtrip_queue(display, queue); // Its clock_id
        // The frame limiter works in steady_clock, which is CLOCK_MONOTONIC here.
        return clock_id == CLOCK_MONOTONIC;
    }

    ~Impl() {
        for (Pending* pending : outstanding) {
            wl.proxy_destroy(pending->proxy);
            delete pending;
        }
        if (presentation) {
            wl.proxy_marshal(presentation, PresentationDestroy);
            wl.proxy_destroy(presentation);
        }
        if (registry) {
            wl.proxy_destroy(registry);
        }
        if (queue) {
            wl.event_queue_destroy(queue);
        }
    }

    Library wl;
    Callback callback;
    WlDisplay* display = nullptr;
    WlProxy* surface = nullptr;
    WlEventQueue* queue = nullptr;
    WlProxy* registry = nullptr;
    WlProxy* presentation = nullptr;
    u32 clock_id = ~u32{0};
    bool available = false;
    Pending* requested = nullptr; ///< Waiting for its swap to return
    std::vector<Pending*> outstanding;
};

const WaylandPresentFeedback::Impl::RegistryListener
    WaylandPresentFeedback::Impl::registry_listener{&Global, &GlobalRemove};
const WaylandPresentFeedback::Impl::PresentationListener
    WaylandPresentFeedback::Impl::presentation_listener{&ClockId};
const WaylandPresentFeedback::Impl::FeedbackListener
    WaylandPresentFeedback::Impl::feedback_listener{&SyncOutput, &Presented, &Discarded};

WaylandPresentFeedback::WaylandPresentFeedback(void* display, void* surface, Callback callback)
    : impl{std::make_unique<Impl>()} {
    impl->callback = std::move(callback);
    impl->available = impl->Init(display, surface);
    LOG_INFO(Frontend, "Wayland present feedback {}", impl->available ? "on" : "unavailable");
}

WaylandPresentFeedback::~WaylandPresentFeedback() = default;

void WaylandPresentFeedback::Request() {
    if (!impl->available || impl->requested) {
        return;
    }
    WlProxy* proxy = impl->wl.proxy_marshal_constructor(
        impl->presentation, PresentationFeedback, &feedback_interface, impl->surface, nullptr);
    if (!proxy) {
        return;
    }
    auto* pending = new Impl::Pending{impl.get(), proxy, 0};
    impl->wl.proxy_add_listener(proxy, Impl::Listener(&Impl::feedback_listener), pending);
    impl->outstanding.push_back(pending);
    impl->requested = pending;
}

void WaylandPresentFeedback::Swapped(s64 queued) {
    if (!impl->available) {
        return;
    }
    if (impl->requested) {
        impl->requested->queued = queued;
        impl->requested = nullptr;
    }
    impl->wl.display_dispatch_queue_pending(impl->display, impl->queue);
}
